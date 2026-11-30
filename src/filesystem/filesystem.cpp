#include "beegfs/filesystem/filesystem.h"

#include <cstdlib>
#include <thread>

#include <algorithm>
#include <limits>

namespace beegfs::filesystem {

thread_local Error Filesystem::last_error_{Error::Ok};
namespace {

bool fail(std::string& error, std::string message) {
    error = std::move(message);
    return false;
}

}  // namespace

bool split_path(std::string_view path, std::vector<std::string>& out, std::string& error) {
    out.clear();
    if (path.empty()) return true;
    if (path.front() == '/' || path.back() == '/') {
        return fail(error, "path must not start or end with '/'");
    }
    size_t start = 0;
    while (start <= path.size()) {
        const size_t slash = path.find('/', start);
        const size_t end = slash == std::string_view::npos ? path.size() : slash;
        const std::string_view component = path.substr(start, end - start);
        if (component.empty()) return fail(error, "empty path component");
        if (component == "." || component == "..") {
            return fail(error, "relative path components are not allowed");
        }
        if (component.find('\0') != std::string_view::npos) {
            return fail(error, "path contains NUL");
        }
        out.emplace_back(component);
        if (slash == std::string_view::npos) break;
        start = slash + 1;
    }
    return true;
}

bool Filesystem::client_failed(std::string& error, Error fallback) {
    (void)error;
    last_error_ = client_.last_error();
    if (last_error_ == Error::Ok) last_error_ = fallback;
    return false;
}

std::string Filesystem::cache_key(std::string_view path) const {
    const auto& identity = client_.current_identity();
    return std::string(path) + "|" + std::to_string(identity.user_id) + ":" +
           std::to_string(identity.group_id);
}

void Filesystem::cache_store(const std::string& path, const Node& node, uint64_t global_epoch) {
    const int32_t ttl_ms = cache_ttl_ms_.load();
    if (ttl_ms <= 0) return;
    std::lock_guard lock(cache_mutex_);
    // Do not resurrect an entry that was invalidated while the lookup was in flight.
    if (global_epoch_ != global_epoch) return;
    if (cache_.size() > 4096) cache_.clear();
    cache_[path] = CachedNode{node, std::chrono::steady_clock::now() +
                                        std::chrono::milliseconds(ttl_ms)};
}

uint64_t Filesystem::global_epoch() {
    std::lock_guard lock(cache_mutex_);
    return global_epoch_;
}

void Filesystem::clear_dir_snapshots_locked() {
    dir_snapshots_.clear();
    dir_snapshot_bytes_ = 0;
}

void Filesystem::invalidate_cache() {
    std::lock_guard lock(cache_mutex_);
    cache_.clear();
    stat_cache_.clear();
    clear_dir_snapshots_locked();
    ++global_epoch_;  // open handles re-stat on their next use
}

uint64_t Filesystem::cache_epoch() { return global_epoch(); }

bool Filesystem::load_dir_snapshot(
    std::string_view key, std::shared_ptr<const std::vector<CachedDirEntry>>& out) {
    const int32_t ttl = dir_cache_ttl_ms_.load();
    if (ttl <= 0 || key.empty()) return false;
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard lock(cache_mutex_);
    auto it = dir_snapshots_.find(std::string(key));
    if (it == dir_snapshots_.end()) return false;
    if (it->second.expires <= now) {
        dir_snapshot_bytes_ -= it->second.bytes;
        dir_snapshots_.erase(it);
        return false;
    }
    out = it->second.entries;
    return true;
}

void Filesystem::store_dir_snapshot(std::string_view key, std::vector<CachedDirEntry> entries,
                                    uint64_t epoch) {
    const int32_t ttl = dir_cache_ttl_ms_.load();
    if (ttl <= 0 || key.empty() || entries.empty()) return;
    size_t bytes = 0;
    for (const auto& entry : entries) {
        bytes += sizeof(CachedDirEntry) + entry.entry.name.size() + entry.entry.entry_id.size();
    }
    if (bytes > kDirSnapshotMaxBytes) return;
    auto snapshot = std::make_shared<const std::vector<CachedDirEntry>>(std::move(entries));
    std::lock_guard lock(cache_mutex_);
    // A namespace change while the enumeration was running makes the snapshot stale.
    if (global_epoch_ != epoch) return;
    const auto now = std::chrono::steady_clock::now();
    const std::string map_key(key);
    auto existing = dir_snapshots_.find(map_key);
    if (existing != dir_snapshots_.end()) {
        dir_snapshot_bytes_ -= existing->second.bytes;
        dir_snapshots_.erase(existing);
    }
    for (auto it = dir_snapshots_.begin(); it != dir_snapshots_.end();) {
        if (it->second.expires <= now) {
            dir_snapshot_bytes_ -= it->second.bytes;
            it = dir_snapshots_.erase(it);
        } else {
            ++it;
        }
    }
    while (!dir_snapshots_.empty() &&
           dir_snapshot_bytes_ + bytes > kDirSnapshotMaxBytes) {
        auto victim = dir_snapshots_.begin();
        for (auto it = dir_snapshots_.begin(); it != dir_snapshots_.end(); ++it) {
            if (it->second.expires < victim->second.expires) victim = it;
        }
        dir_snapshot_bytes_ -= victim->second.bytes;
        dir_snapshots_.erase(victim);
    }
    if (dir_snapshot_bytes_ + bytes > kDirSnapshotMaxBytes) return;
    dir_snapshots_[map_key] =
        DirSnapshot{std::move(snapshot), now + std::chrono::milliseconds(ttl), bytes};
    dir_snapshot_bytes_ += bytes;
}

bool Filesystem::read_symlink(const Node& node, std::string& target, std::string& error) {
    protocol::OpenFileResp open;
    if (!client_.open_file(node.entry, open, error, protocol::kAccessRead)) {
        return client_failed(error, Error::Io);
    }
    std::vector<uint8_t> data;
    const bool read_ok = client_.read_file(open, 0, 4096, data, error);
    std::string close_error;
    if (!client_.close_file(node.entry, open.file_handle, close_error)) {
        // close_file did not release its tracking reference on failure; the link session is
        // read-only, so dropping the reference cannot hide unflushed data.
        client_.release_tracking(node.entry.entry_id, /*keep_dirty=*/false);
    }
    if (!read_ok) return client_failed(error, Error::Io);
    target.assign(reinterpret_cast<const char*>(data.data()), data.size());
    const size_t nul = target.find('\0');
    if (nul != std::string::npos) target.resize(nul);
    return true;
}

namespace {

void append_target_parts(std::vector<std::string>& parts, std::string_view target) {
    size_t start = 0;
    while (start <= target.size()) {
        const size_t slash = target.find('/', start);
        const size_t end = slash == std::string_view::npos ? target.size() : slash;
        const std::string_view component = target.substr(start, end - start);
        if (component == "..") {
            if (!parts.empty()) parts.pop_back();
        } else if (!component.empty() && component != ".") {
            parts.emplace_back(component);
        }
        if (slash == std::string_view::npos) break;
        start = slash + 1;
    }
}

}  // namespace

bool Filesystem::resolve_parts(std::vector<std::string> parts, int depth, Node& out,
                               std::string& error) {
    if (depth > 16) {
        last_error_ = Error::InvalidArgument;
        return fail(error, "too many symbolic links");
    }

    Node node{client_.root()};
    std::string prefix;
    for (size_t i = 0; i < parts.size(); ++i) {
        const auto& part = parts[i];
        if (!prefix.empty()) prefix += '/';
        prefix += part;

        Node current;
        bool cached = false;
        const std::string key = cache_key(prefix);
        if (cache_ttl_ms_.load() > 0) {
            std::lock_guard lock(cache_mutex_);
            auto it = cache_.find(key);
            if (it != cache_.end() && it->second.expires > std::chrono::steady_clock::now()) {
                current = it->second.node;
                cached = true;
            }
        }
        if (!cached) {
            const uint64_t epoch = global_epoch();
            protocol::EntryInfo entry;
            if (!client_.lookup(node.entry, part, entry, error)) {
                return client_failed(error, Error::NotFound);
            }
            current.entry = std::move(entry);
            cache_store(key, current, epoch);
        }

        if (current.entry.entry_type == 3) {  // SYMLINK
            std::string target;
            if (!read_symlink(current, target, error)) return false;
            std::vector<std::string> next;
            const bool absolute = !target.empty() && target[0] == '/';
            if (!absolute) next.assign(parts.begin(), parts.begin() + i);
            append_target_parts(next, target);
            next.insert(next.end(), parts.begin() + i + 1, parts.end());
            return resolve_parts(std::move(next), depth + 1, out, error);
        }
        node = std::move(current);
    }
    out = std::move(node);
    return true;
}

bool Filesystem::resolve(std::string_view path, Node& out, std::string& error) {
    last_error_ = Error::Ok;
    std::vector<std::string> parts;
    if (!split_path(path, parts, error)) {
        last_error_ = Error::InvalidArgument;
        return false;
    }
    return resolve_parts(std::move(parts), 0, out, error);
}

bool Filesystem::resolve_nofollow(std::string_view path, Node& out, std::string& error) {
    last_error_ = Error::Ok;
    std::vector<std::string> parts;
    if (!split_path(path, parts, error)) {
        last_error_ = Error::InvalidArgument;
        return false;
    }
    if (parts.empty()) {
        out = Node{client_.root()};
        return true;
    }
    const std::string key = cache_key(path);
    if (cache_ttl_ms_.load() > 0) {
        std::lock_guard lock(cache_mutex_);
        auto it = cache_.find(key);
        if (it != cache_.end() && it->second.expires > std::chrono::steady_clock::now()) {
            out = it->second.node;
            return true;
        }
    }
    const std::string name = parts.back();
    parts.pop_back();
    Node parent;
    if (parts.empty()) {
        parent = Node{client_.root()};
    } else if (!resolve_parts(std::move(parts), 0, parent, error)) {
        return false;
    }
    const uint64_t epoch = global_epoch();
    if (!client_.lookup(parent.entry, name, out.entry, error)) {
        return client_failed(error, Error::NotFound);
    }
    cache_store(key, out, epoch);
    return true;
}

bool Filesystem::symlink_target(const Node& node, std::string& target, std::string& error) {
    last_error_ = Error::Ok;
    return read_symlink(node, target, error);
}

namespace {

int64_t next_lock_fd() {
    static std::atomic<int64_t> counter{0};
    return counter.fetch_add(1) + 1;
}

// Server-side hiccups report INTERNAL/AGAIN; after they clear, the old session
// may be invalid, so the engine reopens once before giving the operation back.
bool transient_storage_error(Error error) {
    return error == Error::Internal || error == Error::Again ||
           error == Error::Communication || error == Error::StorageServerCrashed ||
           error == Error::ConnectionFailed;
}

}  // namespace

bool Filesystem::recover_session(OpenHandle& handle, std::string_view failed_handle,
                                 std::string& error) {
    std::lock_guard recovery(*handle.recovery_mutex);
    {
        std::unique_lock data(*handle.data_mutex);
        if (!handle.data_opened || handle.closed) return false;
        if (handle.open.file_handle != failed_handle) return true;  // already recovered
        std::string ignored;
        if (handle.lock_held) {
            client_.flock_entry(handle.node.entry, handle.open.file_handle, handle.lock_fd,
                                protocol::kEntryLockUnlock, ignored);
            handle.lock_held = false;
        }
        // Reopening discards the storage session. Any acknowledged writes that were not
        // fsynced can no longer be flushed, so mark them lost: flush keeps failing until the
        // file is closed and reopened instead of claiming a fresh session made them durable.
        if (client_.has_unflushed_writes(handle.open)) {
            client_.mark_unflushed_lost(handle.open);
        }
        // Take a temporary reference before closing so a concurrent close of another
        // handle can never drop the count to zero while this handle still needs its
        // dirty/lost markers.
        client_.retain_tracking(handle.node.entry.entry_id);
        const bool closed =
            client_.close_file(handle.node.entry, handle.open.file_handle, ignored, -1, true);
        if (!closed) {
            // close_file did not release; drop the temporary reference.
            client_.release_tracking(handle.node.entry.entry_id, /*keep_dirty=*/true);
        }
        handle.open = protocol::OpenFileResp{};
        handle.data_opened = false;
        handle.max_used_node_index = -1;
    }
    // A short pause lets a storage/meta hiccup clear before the fresh session.
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    return ensure_open(handle, error);
}

bool Filesystem::parent_of(std::string_view path, Node& parent, std::string& name,
                           std::string& error) {
    last_error_ = Error::Ok;
    std::vector<std::string> parts;
    if (!split_path(path, parts, error)) {
        last_error_ = Error::InvalidArgument;
        return false;
    }
    if (parts.empty()) {
        last_error_ = Error::InvalidArgument;
        return fail(error, "cannot operate on the root directory");
    }
    name = parts.back();
    parts.pop_back();
    // Follow directory symlinks in the parent path, exactly like resolve().
    return resolve_parts(std::move(parts), 0, parent, error);
}

void Filesystem::invalidate_stat(const std::string& entry_id) {
    std::lock_guard lock(cache_mutex_);
    stat_cache_.erase(entry_id);
    if (entry_epochs_.size() > 4096) entry_epochs_.clear();
    ++entry_epochs_[entry_id];  // other handles on this entry refresh their stat/readahead
}

Filesystem::ValidationStamp Filesystem::validation_stamp(const std::string& entry_id) const {
    std::lock_guard lock(cache_mutex_);
    auto it = entry_epochs_.find(entry_id);
    return ValidationStamp{global_epoch_, it == entry_epochs_.end() ? 0 : it->second};
}

bool Filesystem::stat(const Node& node, protocol::StatData& out, std::string& error,
                      bool bypass_cache) {
    last_error_ = Error::Ok;
    const int32_t ttl_ms = cache_ttl_ms_.load();
    const std::string& entry_id = node.entry.entry_id;
    if (!bypass_cache && ttl_ms > 0 && !entry_id.empty()) {
        std::lock_guard lock(cache_mutex_);
        auto it = stat_cache_.find(entry_id);
        if (it != stat_cache_.end() && it->second.expires > std::chrono::steady_clock::now()) {
            out = it->second.stat;
            return true;
        }
    }
    const ValidationStamp before = validation_stamp(entry_id);
    if (!client_.stat(node.entry, out, error)) return client_failed(error, Error::Io);
    if (ttl_ms > 0 && !entry_id.empty()) {
        std::lock_guard lock(cache_mutex_);
        auto it = entry_epochs_.find(entry_id);
        const uint64_t entry_now = it == entry_epochs_.end() ? 0 : it->second;
        if (global_epoch_ == before.global && entry_now == before.entry) {
            if (stat_cache_.size() > 4096) stat_cache_.clear();
            stat_cache_[entry_id] = CachedStat{
                out, std::chrono::steady_clock::now() + std::chrono::milliseconds(ttl_ms)};
        }
        // else: an invalidation raced the RPC; do not resurrect the stale result.
    }
    return true;
}

bool Filesystem::open(std::string_view path, uint32_t access_flags, OpenHandle& out,
                      std::string& error) {
    last_error_ = Error::Ok;
    Node node;
    if (!resolve(path, node, error)) return false;
    return open_node(node, access_flags, out, error);
}

bool Filesystem::open_node(const Node& node, uint32_t access_flags, OpenHandle& out,
                           std::string& error) {
    last_error_ = Error::Ok;
    OpenHandle handle;
    handle.node = node;
    handle.directory = handle.node.is_directory();
    handle.access_flags = access_flags;
    handle.open.access_flags = access_flags;
    if (!stat(handle.node, handle.stat, error)) return false;
    out = std::move(handle);
    return true;
}

bool Filesystem::ensure_open(OpenHandle& handle, std::string& error) {
    if (handle.directory) {
        last_error_ = Error::NotDirectory;
        return fail(error, "directories have no data session");
    }
    std::lock_guard lock(*handle.data_mutex);
    if (handle.closed) {
        last_error_ = Error::Io;
        return fail(error, "handle is closed");
    }
    if (handle.data_opened) return true;
    // open_file takes one tracking reference per successful session. A handle that already
    // owns one (it is retrying after a failed recovery) must not end up with two, or Close
    // releases only one and the markers for this file are never forgotten.
    const bool already_owned = handle.tracking_held;
    last_error_ = Error::Ok;
    if (!client_.open_file(handle.node.entry, handle.open, error, handle.access_flags)) {
        return client_failed(error, Error::Io);
    }
    if (write_locks_ && handle.access_flags == protocol::kAccessReadWrite) {
        handle.lock_fd = next_lock_fd();
        if (!client_.flock_entry(handle.node.entry, handle.open.file_handle, handle.lock_fd,
                                 protocol::kEntryLockExclusive | protocol::kEntryLockNowait,
                                 error)) {
            std::string ignored;
            client_.close_file(handle.node.entry, handle.open.file_handle, ignored, -1);
            handle.open = protocol::OpenFileResp{};
            last_error_ = Error::Locked;
            return false;
        }
        handle.lock_held = true;
    }
    handle.data_opened = true;
    if (already_owned) {
        // Drop the session reference open_file just took; the handle keeps the one it has
        // owned since before the failed recovery.
        client_.release_tracking(handle.node.entry.entry_id, /*keep_dirty=*/true);
    } else {
        handle.tracking_held = true;
    }
    // Another client's write bumps the file version; refresh cached metadata then.
    bool version_changed = false;
    {
        std::lock_guard version(version_mutex_);
        if (versions_.size() > 4096) versions_.clear();  // bounded, like the caches
        auto [it, inserted] =
            versions_.try_emplace(handle.node.entry.entry_id, handle.open.file_version);
        if (!inserted && it->second != handle.open.file_version) version_changed = true;
        it->second = handle.open.file_version;
    }
    if (version_changed) invalidate_cache();
    return true;
}

bool Filesystem::close(OpenHandle& handle, std::string& error) {
    last_error_ = Error::Ok;
    std::unique_lock io_barrier(*handle.io_mutex);  // no write may still be in flight
    // The invalidation/coherence poll reads this handle's node and updates its stat under a
    // shared recovery lock; exclude it while the session and the node are torn down. Lock
    // order stays io -> recovery -> data, as in write/flush/recover_session.
    std::unique_lock recovery(*handle.recovery_mutex);
    std::unique_lock data(*handle.data_mutex);
    // A handle that owns a tracking reference must drop it when it dies, including one
    // whose session recovery failed (data_opened=false) so the lost markers live exactly
    // as long as the handle that saw them.
    auto release_tracking = [&] {
        if (!handle.tracking_held) return;
        client_.release_tracking(handle.node.entry.entry_id, false);
        handle.tracking_held = false;
    };
    if (handle.closed) return true;
    if (handle.directory || !handle.data_opened) {
        handle.closed = true;  // a lazy handle that closes before any I/O
        release_tracking();
        return true;
    }
    if (handle.lock_held) {
        std::string ignored;
        client_.flock_entry(handle.node.entry, handle.open.file_handle, handle.lock_fd,
                            protocol::kEntryLockUnlock, ignored);
        handle.lock_held = false;
    }
    if (!client_.close_file(handle.node.entry, handle.open.file_handle, error,
                            handle.max_used_node_index)) {
        // close_file did not release the reference on failure; the handle is still dying.
        release_tracking();
        return client_failed(error, Error::Io);
    }
    handle.tracking_held = false;  // close_file released the reference
    const uint32_t file_version = handle.open.file_version;
    const int32_t max_index = handle.max_used_node_index;
    handle.open = protocol::OpenFileResp{};
    handle.data_opened = false;
    handle.closed = true;
    data.unlock();
    if (max_index >= 0) {
        // Best effort, like the kernel client's close-time bump.
        std::string ignored;
        if (client_.bump_file_version(handle.node.entry, ignored)) {
            std::lock_guard lock(version_mutex_);
            if (versions_.size() > 4096) versions_.clear();
            versions_[handle.node.entry.entry_id] = file_version + 1;
        }
    }
    return true;
}

bool Filesystem::create(std::string_view path, bool directory, int32_t mode, Node& out,
                        std::string& error) {
    last_error_ = Error::Ok;
    Node parent;
    std::string name;
    if (!parent_of(path, parent, name, error)) return false;

    protocol::EntryInfo entry;
    bool ok = false;
    const uint32_t chunk = create_chunk_.load();
    if (directory) {
        ok = client_.mkdir(parent.entry, name, mode, entry, error);
    } else if (chunk != 0) {
        // Larger chunks reduce protocol overhead for bandwidth-heavy files. Let the meta
        // choose healthy targets from the default pool; an explicit Raid0 target list would
        // bypass the pool and drop mirroring on a cluster with buddy groups.
        std::string group_error;
        const bool has_groups = client_.has_storage_buddy_groups(group_error);
        if (has_groups || !group_error.empty()) {
            ok = client_.create_file(parent.entry, name, mode, entry, error);
        } else {
            ok = client_.create_file_with_pattern(parent.entry, name, mode, chunk, {}, entry,
                                                  error, /*storage_pool_id=*/1);
        }
    } else {
        ok = client_.create_file(parent.entry, name, mode, entry, error);
    }
    if (!ok) return client_failed(error, Error::Io);
    invalidate_cache();
    out.entry = std::move(entry);
    return true;
}

bool Filesystem::create_symlink(std::string_view path, std::string_view target, Node& out,
                                std::string& error) {
    last_error_ = Error::Ok;
    Node parent;
    std::string name;
    if (!parent_of(path, parent, name, error)) return false;
    if (!client_.create_symlink(parent.entry, name, target, out.entry, error)) {
        return client_failed(error, Error::Io);
    }
    invalidate_cache();
    return true;
}

bool Filesystem::remove(std::string_view path, bool directory, std::string& error) {
    last_error_ = Error::Ok;
    Node parent;
    std::string name;
    if (!parent_of(path, parent, name, error)) return false;
    const bool ok = directory ? client_.rmdir(parent.entry, name, error)
                              : client_.unlink(parent.entry, name, error);
    if (!ok) return client_failed(error, Error::Io);
    invalidate_cache();
    return true;
}

bool Filesystem::rename(std::string_view from, std::string_view to, std::string& error) {
    last_error_ = Error::Ok;
    Node source;
    // The final component must not be followed: a dangling symlink still exists as a
    // link, and the server needs the entry's own type (SYMLINK), not its target's.
    if (!resolve_nofollow(from, source, error)) return false;

    Node from_parent;
    Node to_parent;
    std::string old_name;
    std::string new_name;
    if (!parent_of(from, from_parent, old_name, error)) return false;
    if (!parent_of(to, to_parent, new_name, error)) return false;
    if (!client_.rename(from_parent.entry, old_name, to_parent.entry, new_name,
                        source.entry.entry_type, error)) {
        return client_failed(error, Error::Io);
    }
    invalidate_cache();
    return true;
}

bool Filesystem::truncate(OpenHandle& handle, int64_t size, std::string& error) {
    last_error_ = Error::Ok;
    if (handle.directory) {
        last_error_ = Error::InvalidArgument;
        return fail(error, "cannot truncate a directory");
    }
    std::unique_lock io_barrier(*handle.io_mutex);  // wait for in-flight writes
    if (!client_.truncate(handle.node.entry, size, error)) {
        return client_failed(error, Error::Io);
    }
    {
        std::lock_guard lock(*handle.stat_mutex);
        handle.stat.file_size = size;
    }
    invalidate_stat(handle.node.entry.entry_id);
    // The server does not bump the file version for TruncFile; do it so other
    // clients opening the file see a changed version and refresh their caches.
    std::string ignored;
    client_.bump_file_version(handle.node.entry, ignored);  // best effort, like close
    return true;
}

bool Filesystem::set_attribs(OpenHandle& handle, const client::SetAttribs& attribs,
                             std::string& error) {
    last_error_ = Error::Ok;
    // Mirror the type-bit guard in Client::set_attribs so the cached stat keeps the mode
    // the server now stores.
    client::SetAttribs effective = attribs;
    if (effective.valid & protocol::kSetAttrMode) {
        effective.mode =
            protocol::posix_mode_with_type(attribs.mode, handle.node.entry.entry_type);
    }
    if (!client_.set_attribs(handle.node.entry, effective, error)) {
        return client_failed(error, Error::Io);
    }
    invalidate_stat(handle.node.entry.entry_id);
    {
        std::lock_guard lock(*handle.stat_mutex);
        if (effective.valid & protocol::kSetAttrMode) handle.stat.mode = effective.mode;
        if (attribs.valid & protocol::kSetAttrModificationTime) {
            handle.stat.modification_time = attribs.modification_time;
        }
        if (attribs.valid & protocol::kSetAttrLastAccessTime) {
            handle.stat.last_access_time = attribs.last_access_time;
        }
    }
    return true;
}

bool Filesystem::enable_invalidation() {
    return client_.enable_invalidation(
        [this](const std::string& entry_id) { invalidate_entry(entry_id); });
}

void Filesystem::set_invalidation_hook(InvalidationHook hook) {
    std::lock_guard lock(hook_mutex_);
    invalidation_hook_ = std::move(hook);
}

void Filesystem::invalidate_entry(const std::string& entry_id) {
    if (entry_id.empty()) {  // watcher lost sync: be conservative, like the Linux client
        invalidate_all();
        return;
    }
    {
        std::lock_guard lock(cache_mutex_);
        stat_cache_.erase(entry_id);
        for (auto it = cache_.begin(); it != cache_.end();) {
            if (it->second.node.entry.entry_id == entry_id) {
                it = cache_.erase(it);
            } else {
                ++it;
            }
        }
        if (entry_epochs_.size() > 4096) entry_epochs_.clear();
        ++entry_epochs_[entry_id];  // open handles drop readahead and re-stat
        // Coarse but safe: a namespace change invalidates every cached directory
        // snapshot, since a parent listing may include the changed entry.
        clear_dir_snapshots_locked();
        // The path cache only guards with the global epoch; bump it so an in-flight lookup
        // of this entry cannot resurrect the pre-change node.
        ++global_epoch_;
    }
    {
        std::lock_guard version(version_mutex_);
        versions_.erase(entry_id);
    }
    InvalidationHook hook;
    {
        std::lock_guard lock(hook_mutex_);
        hook = invalidation_hook_;
    }
    if (hook) hook(entry_id);
}

void Filesystem::invalidate_all() {
    invalidate_cache();
    {
        std::lock_guard version(version_mutex_);
        versions_.clear();
    }
    InvalidationHook hook;
    {
        std::lock_guard lock(hook_mutex_);
        hook = invalidation_hook_;
    }
    if (hook) hook(std::string());
}

bool Filesystem::statfs(int64_t& total_bytes, int64_t& free_bytes, std::string& error) {
    last_error_ = Error::Ok;
    {
        std::lock_guard lock(statfs_mutex_);
        if (std::chrono::steady_clock::now() < statfs_expiry_) {
            total_bytes = statfs_total_;
            free_bytes = statfs_free_;
            return true;
        }
    }
    if (!client_.statfs(total_bytes, free_bytes, error)) {
        return client_failed(error, Error::Io);
    }
    std::lock_guard lock(statfs_mutex_);
    statfs_total_ = total_bytes;
    statfs_free_ = free_bytes;
    statfs_expiry_ = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    return true;
}

bool Filesystem::get_xattr(const Node& node, std::string_view name,
                           std::vector<uint8_t>& value, std::string& error) {
    last_error_ = Error::Ok;
    if (!client_.get_xattr(node.entry, name, value, error)) {
        return client_failed(error, Error::Io);
    }
    return true;
}

bool Filesystem::set_xattr(const Node& node, std::string_view name,
                           std::span<const uint8_t> value, std::string& error) {
    last_error_ = Error::Ok;
    if (!client_.set_xattr(node.entry, name, value, /*flags=*/0, error)) {
        return client_failed(error, Error::Io);
    }
    return true;
}

bool Filesystem::read(OpenHandle& handle, int64_t offset, size_t length,
                      std::vector<uint8_t>& out, std::string& error) {
    last_error_ = Error::Ok;
    if (handle.directory) {
        last_error_ = Error::InvalidArgument;
        return fail(error, "cannot read a directory");
    }
    if (length > static_cast<size_t>(std::numeric_limits<int64_t>::max())) {
        last_error_ = Error::InvalidArgument;
        return fail(error, "read length overflows int64");
    }
    std::shared_lock recovery(*handle.recovery_mutex);
    if (!ensure_open(handle, error)) return false;
    for (int attempt = 0;; ++attempt) {
        protocol::OpenFileResp open;
        {
            std::lock_guard data(*handle.data_mutex);
            if (!handle.data_opened || handle.closed) {
                last_error_ = Error::Io;
                return fail(error, "session is closed");
            }
            open = handle.open;
        }
        if (client_.read_file(open, offset, static_cast<int64_t>(length), out, error)) {
            last_error_ = Error::Ok;
            return true;
        }
        if (attempt >= 2 || !transient_storage_error(client_.last_error())) {
            return client_failed(error, Error::Io);
        }
        recovery.unlock();  // recovery takes the mutex exclusively
        const bool recovered = recover_session(handle, open.file_handle, error);
        recovery.lock();
        if (!recovered) return client_failed(error, Error::Io);
        std::this_thread::sleep_for(std::chrono::milliseconds(200 << attempt));
    }
}

bool Filesystem::write(OpenHandle& handle, int64_t offset, std::span<const uint8_t> data,
                       size_t& written, std::string& error) {
    std::shared_lock io_barrier(*handle.io_mutex);  // flush/close wait for this write
    return write_impl(handle, offset, data, written, error);
}

bool Filesystem::write_locked(OpenHandle& handle, int64_t offset, std::span<const uint8_t> data,
                              size_t& written, std::string& error) {
    // Caller holds the shared io_mutex (the async worker keeps it from queueing onward).
    return write_impl(handle, offset, data, written, error);
}

bool Filesystem::write_impl(OpenHandle& handle, int64_t offset, std::span<const uint8_t> data,
                            size_t& written, std::string& error) {
    last_error_ = Error::Ok;
    written = 0;
    if (handle.directory) {
        last_error_ = Error::InvalidArgument;
        return fail(error, "cannot write a directory");
    }
    std::shared_lock recovery(*handle.recovery_mutex);
    if (!ensure_open(handle, error)) return false;
    // A storage target may acknowledge fewer bytes than asked (short write). Paging/
    // constrained writes are completed by Windows as if all bytes landed, so loop
    // until the whole span is written, and never report success for a short tail.
    size_t total = 0;
    protocol::OpenFileResp open;
    while (total < data.size()) {
        {
            std::lock_guard data_lock(*handle.data_mutex);
            if (!handle.data_opened || handle.closed) {
                last_error_ = Error::Io;
                return fail(error, "session is closed");
            }
            open = handle.open;
        }
        int64_t count = 0;
        for (int attempt = 0;; ++attempt) {
            if (client_.write_file(open, offset + static_cast<int64_t>(total),
                                   data.subspan(total), count, error)) {
                break;
            }
            // A failed multi-target write can still have committed a prefix. Record it
            // before retrying the remainder or returning: the server has those bytes and
            // the handle's size/max-target must not pretend they never landed.
            if (count > 0) {
                const int64_t landed_end = offset + static_cast<int64_t>(total) + count;
                {
                    std::lock_guard lock(*handle.stat_mutex);
                    if (landed_end > handle.stat.file_size) handle.stat.file_size = landed_end;
                    // max_used_node_index is also guarded by stat_mutex (see the success
                    // path); two concurrent writes must not drop the higher slot.
                    note_write(handle, open, offset + static_cast<int64_t>(total), count);
                }
                invalidate_stat(handle.node.entry.entry_id);
                total += static_cast<size_t>(count);
                count = 0;
            }
            if (attempt >= 2 || !transient_storage_error(client_.last_error())) {
                return client_failed(error, Error::Io);
            }
            recovery.unlock();
            const bool recovered = recover_session(handle, open.file_handle, error);
            recovery.lock();
            if (!recovered) return client_failed(error, Error::Io);
            std::this_thread::sleep_for(std::chrono::milliseconds(200 << attempt));
            count = 0;
            {
                std::lock_guard data_lock(*handle.data_mutex);
                if (!handle.data_opened || handle.closed) {
                    last_error_ = Error::Io;
                    return fail(error, "session is closed");
                }
                open = handle.open;
            }
        }
        if (count <= 0) {
            last_error_ = Error::Io;
            return fail(error, "storage acknowledged no bytes (short write)");
        }
        total += static_cast<size_t>(count);
    }
    last_error_ = Error::Ok;
    written = total;
    {
        std::lock_guard lock(*handle.stat_mutex);
        const int64_t end = offset + static_cast<int64_t>(total);
        if (end > handle.stat.file_size) handle.stat.file_size = end;
        note_write(handle, open, offset, static_cast<int64_t>(total));
    }
    invalidate_stat(handle.node.entry.entry_id);
    return true;
}

int32_t Filesystem::max_used_target_index(int64_t offset, int64_t length, int64_t chunk_size,
                                          int64_t target_count) {
    if (length <= 0 || chunk_size <= 0 || target_count <= 0) return -1;
    const int64_t first_chunk = offset / chunk_size;
    const int64_t last_chunk = (offset + length - 1) / chunk_size;
    // A range covering a full stripe set, or one that wraps past the last slot, touches
    // the highest slot; taking last % targets alone under-reports a wrap (chunks 3->4 of
    // 4 targets is slot 3, not 0) and CloseFile then skips the higher targets.
    if (last_chunk - first_chunk + 1 >= target_count ||
        first_chunk % target_count > last_chunk % target_count) {
        return static_cast<int32_t>(target_count - 1);
    }
    return static_cast<int32_t>(last_chunk % target_count);
}

void Filesystem::note_write(OpenHandle& handle, const protocol::OpenFileResp& open,
                            int64_t offset, int64_t length) const {
    if (length <= 0 || open.pattern.target_ids.empty() || open.pattern.chunk_size == 0) {
        return;
    }
    const int32_t index =
        max_used_target_index(offset, length, open.pattern.chunk_size,
                              static_cast<int64_t>(open.pattern.target_ids.size()));
    if (index > handle.max_used_node_index) {
        handle.max_used_node_index = index;
    }
}

bool Filesystem::flush(OpenHandle& handle, std::string& error) {
    last_error_ = Error::Ok;
    std::unique_lock io_barrier(*handle.io_mutex);  // barrier: all earlier writes resolved
    if (handle.directory) return true;
    std::shared_lock recovery(*handle.recovery_mutex);
    // A second handle to the same file may have no data session yet; Flush must still
    // reach L4 for data written through another handle, so open the session here.
    if (!ensure_open(handle, error)) return false;
    for (int attempt = 0;; ++attempt) {
        protocol::OpenFileResp open;
        {
            std::lock_guard data(*handle.data_mutex);
            if (!handle.data_opened || handle.closed) {
                last_error_ = Error::Io;
                return fail(error, "session is closed");
            }
            open = handle.open;
        }
        if (client_.has_lost_writes(open)) {
            // The storage session was lost with unflushed writes. That data cannot be
            // made durable; keep failing until the caller closes and reopens the file.
            last_error_ = Error::StorageServerCrashed;
            return false;
        }
        if (client_.flush(open, error)) {
            int32_t max_index = -1;
            {
                std::lock_guard stat(*handle.stat_mutex);
                max_index = handle.max_used_node_index;
            }
            if (max_index >= 0) {
                std::string ignored;
                if (client_.bump_file_version(handle.node.entry, ignored)) {
                    std::lock_guard lock(version_mutex_);
                    if (versions_.size() > 4096) versions_.clear();
                    versions_[handle.node.entry.entry_id] = open.file_version + 1;
                }
            }
            last_error_ = Error::Ok;
            return true;
        }
        if (client_.has_lost_writes(open)) {
            // Fail immediately: FSync can never restore a session that storage already
            // dropped. Closing and reopening the file starts a clean tracking state.
            last_error_ = Error::StorageServerCrashed;
            return false;
        }
        if (attempt >= 2 || !transient_storage_error(client_.last_error())) {
            return client_failed(error, Error::Io);
        }
        if (client_.has_unflushed_writes(open)) {
            // Reopening would drop the storage session that owns the dirty data. Retry the
            // same session while it may still exist; a lost one is marked lost above.
            std::this_thread::sleep_for(std::chrono::milliseconds(200 << attempt));
            continue;
        }
        recovery.unlock();
        const bool recovered = recover_session(handle, open.file_handle, error);
        recovery.lock();
        if (!recovered) return client_failed(error, Error::Io);
        std::this_thread::sleep_for(std::chrono::milliseconds(200 << attempt));
    }
}

bool Filesystem::list_page(const protocol::EntryInfo& dir, int64_t server_offset, uint32_t limit,
                           std::vector<DirEntry>& out, int64_t& new_offset, std::string& error) {
    last_error_ = Error::Ok;
    out.clear();
    protocol::ListDirResp response;
    if (!client_.list_dir_page(dir, server_offset, limit, response, error)) {
        return client_failed(error, Error::Io);
    }
    for (size_t i = 0; i < response.names.size(); ++i) {
        out.push_back(DirEntry{std::move(response.names[i]), response.types[i],
                               std::move(response.ids[i])});
    }
    new_offset = response.new_offset;
    return true;
}

}  // namespace beegfs::filesystem
