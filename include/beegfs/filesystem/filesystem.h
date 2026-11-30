#pragma once

#include "beegfs/client/client.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace beegfs::filesystem {

// Thread-agnostic shared/exclusive gate. The async write barrier and the append gate
// change threads between acquisition and release (the worker finishes the write), so
// std::shared_mutex/std::mutex, whose ownership rules are per thread, cannot be used.
class IoGate {
  public:
    void lock() {
        std::unique_lock<std::mutex> lock(mutex_);
        ++writers_waiting_;
        cv_.wait(lock, [this] { return !writer_active_ && readers_ == 0; });
        --writers_waiting_;
        writer_active_ = true;
    }
    bool try_lock() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (writer_active_ || readers_ != 0) return false;
        writer_active_ = true;
        return true;
    }
    void unlock() {
        std::lock_guard<std::mutex> lock(mutex_);
        writer_active_ = false;
        cv_.notify_all();
    }
    void lock_shared() {
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait(lock, [this] { return !writer_active_ && writers_waiting_ == 0; });
        ++readers_;
    }
    bool try_lock_shared() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (writer_active_ || writers_waiting_ != 0) return false;
        ++readers_;
        return true;
    }
    void unlock_shared() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (--readers_ == 0) cv_.notify_all();
    }

  private:
    std::mutex mutex_;
    std::condition_variable cv_;
    int readers_ = 0;
    int writers_waiting_ = 0;
    bool writer_active_ = false;
};

struct Node {
    protocol::EntryInfo entry;
    bool is_directory() const { return entry.entry_type == 1; }
};

struct OpenHandle {
    Node node;
    protocol::OpenFileResp open;  // regular files only; valid once data_opened
    protocol::StatData stat;      // cached at open, size updated by writes/truncate
    bool directory = false;
    // BeeGFS data sessions are opened on first read/write (like the Linux client),
    // so metadata-only Windows opens cost no storage-session round trip.
    bool data_opened = false;
    uint32_t access_flags = protocol::kAccessRead;
    // Opt-in BeeGFS entry lock taken while a write session is open.
    bool lock_held = false;
    int64_t lock_fd = 0;
    std::shared_ptr<std::mutex> data_mutex = std::make_shared<std::mutex>();
    // Guards `stat` mutations (write/truncate) against concurrent readers.
    std::shared_ptr<std::mutex> stat_mutex = std::make_shared<std::mutex>();
    // Write/flush barrier: writes hold it shared, flush/close exclusive (L2 -> L3 ordering).
    std::shared_ptr<IoGate> io_mutex = std::make_shared<IoGate>();
    // Session recovery excludes every other user of `open`; I/O takes it shared.
    std::shared_ptr<std::shared_mutex> recovery_mutex = std::make_shared<std::shared_mutex>();
    bool closed = false;  // Close ran; no further session may be opened
    int32_t max_used_node_index = -1;
    // This handle owns one Client tracking reference for `node.entry.entry_id`.
    // Recovery keeps the reference even when a failed reopen leaves the handle idle,
    // so another handle closing cannot clear the lost-write state.
    bool tracking_held = false;
};

struct DirEntry {
    std::string name;
    uint8_t type = 0;     // DirEntryType
    std::string entry_id;
};

struct CachedDirEntry {
    DirEntry entry;
    protocol::StatData stat;
    // For a symlink: whether Windows should present it as a directory link. BeeGFS does not
    // store this; it is learned when the link is created or by resolving the target once.
    bool directory_link = false;
};

// Splits a '/'-separated path; empty, "." and ".." components are rejected.
bool split_path(std::string_view path, std::vector<std::string>& out, std::string& error);

// Filesystem engine over Client: one object per mount. Paths use '/' and are UTF-8.
class Filesystem {
  public:
    explicit Filesystem(client::Client& client) : client_(client) {
        if (const char* env = std::getenv("BEEGFS_DIR_CACHE_MS")) {
            const int parsed = std::atoi(env);
            if (parsed >= 0) dir_cache_ttl_ms_ = parsed;
        }
    }
    ~Filesystem() { client_.disable_invalidation(); }
    // Per-thread so a concurrent RPC cannot overwrite the error of a failed call.
    Error last_error() const { return last_error_; }
    // Path -> entry cache; 0 disables it. Mutations flush the cache.
    void set_metadata_cache_ttl_ms(int32_t ttl_ms) { cache_ttl_ms_ = ttl_ms; }
    // Stripe chunk size requested for newly created files (0 = server default).
    void set_create_chunk_size(uint32_t bytes) { create_chunk_ = bytes; }
    // Opt-in BeeGFS exclusive write locks (defaults to BEEGFS_WRITE_LOCKS being set).
    void set_write_locks(bool enabled) { write_locks_ = enabled; }
    // Starts the meta invalidation watcher if the server supports it.
    bool enable_invalidation();
    // Drops cached metadata learned for one entry (called by the watcher).
    // An empty entry ID means "lost sync": drop every cache and invalidate open handles.
    void invalidate_entry(const std::string& entry_id);
    // Called after an invalidation clears the caches; the adapter uses it to purge the
    // Windows cache/mapped sections of open files (FspFileSystemNotify). Empty = all entries.
    using InvalidationHook = std::function<void(const std::string& entry_id)>;
    void set_invalidation_hook(InvalidationHook hook);

    // Monotonic validation counters; open handles re-stat when either changes.
    struct ValidationStamp {
        uint64_t global = 0;
        uint64_t entry = 0;
        bool operator==(const ValidationStamp& other) const {
            return global == other.global && entry == other.entry;
        }
    };
    ValidationStamp validation_stamp(const std::string& entry_id) const;
    void invalidate_all();
    // Drops the path/stat caches; callers that must not trust a cached resolution use this.
    void invalidate_cache();

    bool resolve(std::string_view path, Node& out, std::string& error);
    // Resolves a path without following a symlink in the final component.
    bool resolve_nofollow(std::string_view path, Node& out, std::string& error);
    // Reads the stored target path of a symlink node.
    bool symlink_target(const Node& node, std::string& target, std::string& error);
    bool stat(const Node& node, protocol::StatData& out, std::string& error,
              bool bypass_cache = false);

    bool open(std::string_view path, uint32_t access_flags, OpenHandle& out, std::string& error);
    // Opens an entry that is already known (used right after create, so a concurrent
    // rename/replace of the name cannot attach the handle to another file).
    bool open_node(const Node& node, uint32_t access_flags, OpenHandle& out, std::string& error);
    bool close(OpenHandle& handle, std::string& error);
    // Highest target slot touched by a write to [offset, offset+length).
    static int32_t max_used_target_index(int64_t offset, int64_t length, int64_t chunk_size,
                                         int64_t target_count);

    bool create(std::string_view path, bool directory, int32_t mode, Node& out,
                std::string& error);
    // Creates a BeeGFS symlink whose stored data is `target`.
    bool create_symlink(std::string_view path, std::string_view target, Node& out,
                        std::string& error);
    bool remove(std::string_view path, bool directory, std::string& error);
    bool rename(std::string_view from, std::string_view to, std::string& error);
    bool truncate(OpenHandle& handle, int64_t size, std::string& error);
    bool set_attribs(OpenHandle& handle, const client::SetAttribs& attribs,
                     std::string& error);
    bool statfs(int64_t& total_bytes, int64_t& free_bytes, std::string& error);
    // Extended-attribute passthrough (names keep their Linux prefix). Not cached.
    bool get_xattr(const Node& node, std::string_view name, std::vector<uint8_t>& value,
                   std::string& error);
    bool set_xattr(const Node& node, std::string_view name, std::span<const uint8_t> value,
                   std::string& error);

    // Starts the BeeGFS data session if the handle is still lazy. Delete paths
    // call this for other open handles before unlinking the name.
    bool ensure_open(OpenHandle& handle, std::string& error);
    // Closes and reopens a data session after a transient server-side failure.
    // `failed_handle` is the session the caller saw fail; if another thread already
    // recovered it, this returns true without closing the fresh session again.
    bool recover_session(OpenHandle& handle, std::string_view failed_handle,
                         std::string& error);

    bool read(OpenHandle& handle, int64_t offset, size_t length, std::vector<uint8_t>& out,
              std::string& error);
    bool write(OpenHandle& handle, int64_t offset, std::span<const uint8_t> data,
               size_t& written, std::string& error);
    // Same, for a caller that already holds a shared lock on handle.io_mutex (async worker).
    bool write_locked(OpenHandle& handle, int64_t offset, std::span<const uint8_t> data,
                      size_t& written, std::string& error);
    bool flush(OpenHandle& handle, std::string& error);

    // One server page in server order. The adapter resumes from new_offset so a large
    // directory is not re-listed for every ReadDirectory call.
    bool list_page(const protocol::EntryInfo& dir, int64_t server_offset, uint32_t limit,
                   std::vector<DirEntry>& out, int64_t& new_offset, std::string& error);
    // Bounded directory snapshot cache: a hit answers ReadDirectory without list/stat
    // RPCs. Entries are dropped on any invalidation and expire after BEEGFS_DIR_CACHE_MS.
    // The key includes the directory entry ID and the caller identity, so a snapshot
    // built with one user's permissions is never served to another user.
    bool load_dir_snapshot(std::string_view key,
                           std::shared_ptr<const std::vector<CachedDirEntry>>& out);
    void store_dir_snapshot(std::string_view key, std::vector<CachedDirEntry> entries,
                            uint64_t epoch);
    uint64_t cache_epoch();
    void set_dir_cache_ttl_ms(int32_t ttl_ms) { dir_cache_ttl_ms_ = ttl_ms; }

  private:
    bool parent_of(std::string_view path, Node& parent, std::string& name, std::string& error);
    bool resolve_parts(std::vector<std::string> parts, int depth, Node& out,
                       std::string& error);
    bool read_symlink(const Node& node, std::string& target, std::string& error);
    bool client_failed(std::string& error, Error fallback);
    // Lookups are permission-checked by the server, so a resolved path is only valid for
    // the identity that resolved it (the directory snapshot already uses this rule).
    std::string cache_key(std::string_view path) const;
    void cache_store(const std::string& path, const Node& node, uint64_t global_epoch);
    uint64_t global_epoch();
    void note_write(OpenHandle& handle, const protocol::OpenFileResp& open, int64_t offset,
                    int64_t length) const;
    bool write_impl(OpenHandle& handle, int64_t offset, std::span<const uint8_t> data,
                    size_t& written, std::string& error);

    client::Client& client_;
    static thread_local Error last_error_;

    struct CachedNode {
        Node node;
        std::chrono::steady_clock::time_point expires;
    };
    struct CachedStat {
        protocol::StatData stat;
        std::chrono::steady_clock::time_point expires;
    };
    void invalidate_stat(const std::string& entry_id);
    struct DirSnapshot {
        std::shared_ptr<const std::vector<CachedDirEntry>> entries;
        std::chrono::steady_clock::time_point expires;
        size_t bytes = 0;
    };
    void clear_dir_snapshots_locked();
    mutable std::mutex cache_mutex_;
    std::unordered_map<std::string, CachedNode> cache_;
    std::unordered_map<std::string, CachedStat> stat_cache_;
    std::unordered_map<std::string, DirSnapshot> dir_snapshots_;
    size_t dir_snapshot_bytes_ = 0;
    std::atomic<int32_t> dir_cache_ttl_ms_{1000};
    static constexpr size_t kDirSnapshotMaxBytes = 64u << 20;
    uint64_t global_epoch_ = 0;
    std::unordered_map<std::string, uint64_t> entry_epochs_;
    std::atomic<int32_t> cache_ttl_ms_{1000};
    std::atomic<uint32_t> create_chunk_{0};
    bool write_locks_ = std::getenv("BEEGFS_WRITE_LOCKS") != nullptr;
    std::mutex version_mutex_;
    std::unordered_map<std::string, uint32_t> versions_;
    std::mutex hook_mutex_;
    InvalidationHook invalidation_hook_;
    std::mutex statfs_mutex_;
    int64_t statfs_total_ = 0;
    int64_t statfs_free_ = 0;
    std::chrono::steady_clock::time_point statfs_expiry_{};
};

}  // namespace beegfs::filesystem
