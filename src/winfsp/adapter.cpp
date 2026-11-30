// WinFsp Native API adapter. Translates WinFsp callbacks into filesystem engine
// operations; contains no BeeGFS protocol logic (mission §3).
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define WIN32_NO_STATUS
#include <windows.h>
#undef WIN32_NO_STATUS
typedef LONG NTSTATUS;  // winternl.h does not supply these under WIN32_NO_STATUS
typedef NTSTATUS* PNTSTATUS;
#include <winfsp/winfsp.h>
#include <sddl.h>

#include "beegfs/common/identity_map.h"
#include "beegfs/filesystem/error_mapping.h"
#include "beegfs/filesystem/filesystem.h"
#include "beegfs/winfsp/async_guard.h"
#include "beegfs/winfsp/coherence.h"
#include "beegfs/winfsp/config.h"
#include "beegfs/winfsp/enumeration.h"
#include "beegfs/winfsp/mount.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <exception>
#include <functional>
#include <limits>
#include <thread>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace beegfs::winfsp {
namespace {

using filesystem::DirEntry;
using filesystem::Node;
using filesystem::OpenHandle;

struct Handle;
struct State;
void stop_coherence(State& state);

// Fixed-size worker pool for directory stat prefetch. Creating eight threads inside
// every ReadDirectory callback can fail under load and throw through the callback; this
// pool has a fixed count and callers fall back to inline work when it is unavailable.
class StatPool {
  public:
    explicit StatPool(int threads) {
        for (int i = 0; i < threads; ++i) {
            try {
                workers_.emplace_back([this] { worker(); });
            } catch (const std::exception&) {
                break;  // run with fewer workers, or inline
            }
        }
    }
    ~StatPool() {
        {
            std::lock_guard lock(mutex_);
            stopping_ = true;
        }
        cv_.notify_all();
        for (auto& worker_thread : workers_) worker_thread.join();
    }
    StatPool(const StatPool&) = delete;
    StatPool& operator=(const StatPool&) = delete;

    // Runs the tasks and waits. False means nothing was queued; the caller runs them.
    bool run(const std::vector<std::function<void()>>& tasks) {
        if (tasks.empty()) return true;
        auto remaining = std::make_shared<std::atomic<size_t>>(tasks.size());
        size_t queued = 0;
        {
            std::lock_guard lock(mutex_);
            if (stopping_ || workers_.empty()) return false;
            for (const auto& task : tasks) {
                try {
                    queue_.push_back([task, remaining] {
                        try {
                            task();
                        } catch (...) {
                            // The task records its own failure; never kill the worker.
                        }
                        if (remaining->fetch_sub(1, std::memory_order_acq_rel) == 1) {
                            remaining->notify_all();
                        }
                    });
                    ++queued;
                } catch (const std::exception&) {
                    break;  // run the rest inline
                }
            }
        }
        cv_.notify_all();
        for (size_t i = queued; i < tasks.size(); ++i) {
            tasks[i]();
            if (remaining->fetch_sub(1, std::memory_order_acq_rel) == 1) {
                remaining->notify_all();
            }
        }
        // wait(old) waits only while the value equals old; wait until the count is 0.
        for (;;) {
            const size_t pending = remaining->load(std::memory_order_acquire);
            if (pending == 0) break;
            remaining->wait(pending, std::memory_order_acquire);
        }
        return true;
    }

  private:
    void worker() {
        for (;;) {
            std::function<void()> task;
            {
                std::unique_lock lock(mutex_);
                cv_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
                if (queue_.empty()) return;
                task = std::move(queue_.front());
                queue_.pop_front();
            }
            task();
        }
    }

    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<std::function<void()>> queue_;
    std::vector<std::thread> workers_;
    bool stopping_ = false;
};

struct State {
    client::Client client;
    filesystem::Filesystem fs{client};
    FSP_FILE_SYSTEM* file_system = nullptr;
    PSECURITY_DESCRIPTOR default_sd = nullptr;
    std::mutex acl_mutex;
    std::unordered_map<std::string, PSECURITY_DESCRIPTOR> acls;  // per-entry, in-memory
    std::mutex ea_mutex;
    std::unordered_map<std::string, std::vector<uint8_t>> eas;  // per-entry, in-memory
    // Windows-only attribute bits (HIDDEN/SYSTEM) are mount-local, like ACL/EA caches;
    // the server has no field for them. WinFsp's create_fileattr_test and Explorer read
    // them back through GetFileAttributes.
    std::mutex attributes_mutex;
    std::unordered_map<std::string, uint32_t> attribute_bits;
    // BeeGFS has no separate allocation size; remember the Windows-requested allocation
    // (CreateFile/SetAllocationInformation) for reporting until the file grows past it.
    std::unordered_map<std::string, int64_t> allocation_bytes;
    // ACLs and EAs are persisted as BeeGFS xattrs so they survive remounts. Servers
    // with storeClientXAttrs=false answer NotSupported; fall back to memory-only then.
    std::atomic<bool> xattr_ok{true};
    std::mutex loaded_mutex;
    std::unordered_set<std::string> acl_loaded;
    std::unordered_set<std::string> ea_loaded;
    std::wstring mountpoint;  // drive letter used for absolute symlink targets
    // Per-Windows-user identity map (identity.conf). With no file configured the mount
    // keeps the legacy uid/gid 0, read-write behavior.
    common::IdentityMap identities;
    bool identity_enforced = false;
    common::IdentityRule default_identity{0, 0, false};

    // Open handles per entry: a delete must start data sessions on the others
    // before unlinking, or their lazy sessions could no longer open the entry.
    std::mutex handles_mutex;
    std::unordered_map<std::string, std::vector<Handle*>> open_handles;

    // Windows needs to know whether a symlink is a folder link (FILE_ATTRIBUTE_DIRECTORY).
    // BeeGFS stores only "symlink", so the form is recorded when the link is created or
    // replaced through this mount, and learned by resolving the target for foreign links.
    std::mutex link_mutex;
    std::unordered_map<std::string, bool> link_directory;

    // Per-entry striped append serializer. The async worker may release the gate after
    // the FSD thread acquired it, so it is an IoGate, not a std::mutex.
    static constexpr size_t kAppendStripes = 64;
    std::array<filesystem::IoGate, kAppendStripes> append_gates;

    // EOF learned from a server stat. Our own append writes move `size` without another
    // RPC; a validation-stamp change (local truncate, remote invalidation) forces a
    // refresh. Remote appends are seen within kAppendStatRefreshMs, like the metadata TTL.
    struct AppendTail {
        int64_t size = 0;
        filesystem::Filesystem::ValidationStamp stamp;
        int64_t stat_ms = 0;
    };
    static constexpr int64_t kAppendStatRefreshMs = 1000;
    std::mutex append_tail_mutex;
    std::unordered_map<std::string, AppendTail> append_tails;

    // Directory stat prefetch is bounded to eight workers per mount.
    StatPool stat_pool{8};

    // Bounded worker pool used for asynchronous reads (WinFsp STATUS_PENDING).
    std::mutex task_mutex;
    std::condition_variable task_cv;
    std::deque<std::function<void()>> tasks;
    std::vector<std::thread> workers;
    bool stopping = false;

    // Opt-in periodic coherence poll (BEEGFS_MMAP_COHERENCE_MS): compares each open file's
    // server size/mtime and purges its cached/mapped pages when another client changed it.
    std::thread coherence_thread;
    std::mutex coherence_mutex;
    std::condition_variable coherence_cv;
    bool coherence_stop = false;
    int coherence_interval_ms = 0;

    ~State() { stop_coherence(*this); }

    // Returns the number of workers created; thread creation can fail under resource
    // pressure and the mount is refused when none could start.
    int start_workers(int count) {
        for (int i = 0; i < count; ++i) {
            try {
                workers.emplace_back([this] {
                    for (;;) {
                        std::function<void()> task;
                        {
                            std::unique_lock lock(task_mutex);
                            task_cv.wait(lock, [this] { return stopping || !tasks.empty(); });
                            if (tasks.empty()) return;  // stopping and drained
                            task = std::move(tasks.front());
                            tasks.pop_front();
                        }
                        task();
                    }
                });
            } catch (const std::exception&) {
                break;
            }
        }
        return static_cast<int>(workers.size());
    }

    bool submit(std::function<void()> task) {
        std::lock_guard lock(task_mutex);
        if (stopping || tasks.size() >= 64) return false;
        try {
            tasks.push_back(std::move(task));
        } catch (...) {
            return false;  // the caller runs the operation synchronously
        }
        task_cv.notify_one();
        return true;
    }

    void stop_workers() {
        {
            std::lock_guard lock(task_mutex);
            stopping = true;
        }
        task_cv.notify_all();
        for (auto& worker : workers) worker.join();
        workers.clear();
    }
};

// Process-wide readahead budget (4 MiB per read handle would otherwise grow without bound).
constexpr size_t kMaxReadaheadBytes = 64u * 1024u * 1024u;

std::mutex& readahead_account_mutex() {
    static std::mutex mutex;
    return mutex;
}

size_t& readahead_account_bytes() {
    static size_t bytes = 0;
    return bytes;
}

bool reserve_readahead_cache(size_t bytes) {
    std::lock_guard lock(readahead_account_mutex());
    auto& used = readahead_account_bytes();
    if (used + bytes > kMaxReadaheadBytes) return false;
    used += bytes;
    return true;
}

void release_readahead_cache(size_t bytes) {
    std::lock_guard lock(readahead_account_mutex());
    auto& used = readahead_account_bytes();
    used = bytes > used ? 0 : used - bytes;
}

struct Handle {
    OpenHandle open;
    mutable std::mutex path_mutex;
    std::string path;
    common::IdentityRule identity{0, 0, false};
    uint32_t owner_pid = 0;  // originating process, for the same-process writer rule
    std::atomic<int32_t> refs{1};
    std::atomic<uint32_t> ea_size{0};
    // An invalidation dropped the EA cache; the next file-info answer reloads the size.
    std::atomic<bool> ea_size_unknown{false};

    // Read-only handles prefetch up to 4 MiB per request and serve repeats from here.
    std::mutex cache_mutex;
    std::vector<uint8_t> cache_data;
    int64_t cache_offset = -1;

    // The coherence poll only needs handles that have data in the Windows cache; it skips
    // a handle until its first data I/O (an unused handle has no pages to purge, and stale
    // file info is refreshed on demand by GetFileInfo).
    std::atomic<bool> io_seen{false};

    // Cache validation stamps: when either counter moves, re-stat and drop readahead.
    std::atomic<uint64_t> stamp_global{0};
    std::atomic<uint64_t> stamp_entry{0};
    // Periodic revalidation bounds staleness when another client only changed data
    // (no meta watcher push): compare size/mtime like the Linux statRefresh path.
    std::atomic<int64_t> last_validation_ms{0};
    std::atomic<int64_t> coherence_size{-1};
    std::atomic<int64_t> coherence_mtime{0};

    // WinFsp fills a directory query with many ReadDirectory calls, each holding a small
    // buffer and a marker. Keep the current server page and the last emitted name so a
    // large directory advances instead of being re-listed from the start on every call.
    struct EnumState {
        std::mutex mutex;
        bool active = false;
        std::string last_marker;
        // The current server page of names; `pending` is a stat'ed lookahead window
        // from page[page_index - window .. page_index).
        std::vector<DirEntry> page;
        size_t page_index = 0;
        std::vector<filesystem::CachedDirEntry> pending;
        size_t pending_index = 0;
        int64_t next_offset = 0;
        bool more = true;
        int dots_emitted = 0;
        // Snapshot mode: a cached listing plus stats, no RPCs while emitting.
        std::shared_ptr<const std::vector<filesystem::CachedDirEntry>> snapshot;
        size_t snapshot_index = 0;
        // Builder: entries and stats gathered while paging, stored when the walk ends.
        std::vector<filesystem::CachedDirEntry> builder;
        size_t builder_bytes = 0;
        bool builder_too_big = false;
        bool from_start = false;
        uint64_t builder_epoch = 0;
    };
    EnumState enumerator;

    ~Handle() { release_readahead_cache(cache_data.size()); }

    void retain() { refs.fetch_add(1); }
    void release() {
        if (refs.fetch_sub(1) == 1) delete this;
    }
};

size_t cached_read(Handle& handle, int64_t offset, size_t wanted, void* out) {
    std::lock_guard lock(handle.cache_mutex);
    if (handle.cache_offset < 0) return 0;
    const int64_t cache_end =
        handle.cache_offset + static_cast<int64_t>(handle.cache_data.size());
    if (offset < handle.cache_offset || offset + static_cast<int64_t>(wanted) > cache_end) {
        return 0;
    }
    std::memcpy(out, handle.cache_data.data() + (offset - handle.cache_offset), wanted);
    return wanted;
}

// Test-only: delay a queued async write so a flush can race it deterministically.
int async_write_test_delay_ms() {
    static const int value = [] {
        const char* env = std::getenv("BEEGFS_ASYNC_WRITE_DELAY_MS");
        const int parsed = env ? std::atoi(env) : 0;
        return (parsed > 0 && parsed <= 10000) ? parsed : 0;
    }();
    return value;
}

void store_readahead(Handle& handle, int64_t offset, std::vector<uint8_t>& data) {
    std::lock_guard lock(handle.cache_mutex);
    const size_t old_size = handle.cache_data.size();
    if (data.size() > old_size) {
        if (!reserve_readahead_cache(data.size() - old_size)) {
            release_readahead_cache(old_size);
            handle.cache_offset = -1;
            // clear() keeps the capacity, which would leave bytes resident outside the
            // process-wide cap after the counter was already refunded.
            std::vector<uint8_t>().swap(handle.cache_data);
            return;
        }
    } else {
        release_readahead_cache(old_size - data.size());
    }
    handle.cache_offset = offset;
    handle.cache_data = std::move(data);
}

std::string handle_path(const Handle& handle) {
    std::lock_guard lock(handle.path_mutex);
    return handle.path;
}

void set_handle_path(Handle& handle, std::string path) {
    std::lock_guard lock(handle.path_mutex);
    handle.path = std::move(path);
}

void drop_readahead(Handle& handle) {
    std::lock_guard lock(handle.cache_mutex);
    release_readahead_cache(handle.cache_data.size());
    handle.cache_offset = -1;
    handle.cache_data.clear();
    handle.cache_data.shrink_to_fit();
}

int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

void mount_log(const char* format, ...);

// Reads a small environment value; an absent, empty or oversized value yields "".
std::string read_env(const char* name) {
    char value[64] = {};
    const DWORD length = GetEnvironmentVariableA(name, value, sizeof value);
    if (length == 0 || length >= sizeof value) return {};
    return std::string(value, length);
}

// BEEGFS_PAGE_CACHE_MS bounds how long an open handle may serve data it read before
// another client changed the file without a meta invalidation (data-only writes).
int64_t page_cache_validity_ms() {
    static const int64_t value = [] {
        const std::string text = read_env("BEEGFS_PAGE_CACHE_MS");
        if (text.empty()) return int64_t{1000};
        uint32_t parsed = 0;
        if (!config::parse_u32(text, parsed)) {
            mount_log("ignoring invalid BEEGFS_PAGE_CACHE_MS=%s", text.c_str());
            return int64_t{1000};
        }
        return static_cast<int64_t>(parsed);
    }();
    return value;
}

// Remote (or local, via another handle) changes bump the entry/global stamp. Refresh the
// handle's stat and drop prefetched bytes before serving it stale data or a stale EOF.
bool refresh_after_invalidation(State& state, Handle& handle) {
    const auto stamp =
        state.fs.validation_stamp(handle.open.node.entry.entry_id);
    const bool stamp_moved = stamp.global != handle.stamp_global.load() ||
                             stamp.entry != handle.stamp_entry.load();
    const int64_t validity = page_cache_validity_ms();
    const int64_t now = now_ms();
    const int64_t last = handle.last_validation_ms.load();
    const bool due = validity > 0 && last != 0 && now - last >= validity;
    if (!stamp_moved && !due) return true;

    // Never serve prefetched bytes after an invalidation, even if the re-stat fails.
    if (stamp_moved) drop_readahead(handle);
    protocol::StatData fresh;
    std::string error;
    if (!state.fs.stat(handle.open.node, fresh, error, true)) return false;
    bool changed = true;
    {
        std::lock_guard lock(*handle.open.stat_mutex);
        changed = fresh.file_size != handle.open.stat.file_size ||
                  fresh.modification_time != handle.open.stat.modification_time;
        handle.open.stat = fresh;
    }
    // A push invalidation always drops prefetched bytes: same-size overwrites within one
    // second keep size and mtime identical. Only the periodic size/mtime check may keep
    // the prefetch when nothing moved.
    if (stamp_moved || changed) drop_readahead(handle);
    handle.stamp_global.store(stamp.global);
    handle.stamp_entry.store(stamp.entry);
    handle.last_validation_ms.store(now);
    return true;
}

// The caller just updated this handle's stat itself; accept the current stamp so the
// next read does not refetch what it already knows. Our own write moved the server stat,
// so make the coherence poll re-seed rather than purge the view we just wrote.
void adopt_validation_stamp(State& state, Handle& handle) {
    if (handle.open.directory) return;
    const auto stamp =
        state.fs.validation_stamp(handle.open.node.entry.entry_id);
    handle.stamp_global.store(stamp.global);
    handle.stamp_entry.store(stamp.entry);
    handle.last_validation_ms.store(now_ms());
    handle.coherence_size.store(-1);
    handle.coherence_mtime.store(0);
}

// Seed the coherence poll from the stat observed at open, so a remote change made after
// the open but before the first poll is not mistaken for the baseline.
void seed_coherence(Handle& handle) {
    if (handle.open.directory) return;
    int64_t size = 0;
    int64_t mtime = 0;
    {
        std::lock_guard lock(*handle.open.stat_mutex);
        size = handle.open.stat.file_size;
        mtime = handle.open.stat.modification_time;
    }
    handle.coherence_size.store(size);
    handle.coherence_mtime.store(mtime);
    // Arm the BEEGFS_PAGE_CACHE_MS fallback; otherwise it never runs for a handle that has
    // not seen a push invalidation yet.
    handle.last_validation_ms.store(now_ms());
}


bool token_account(UINT64 access_token, std::string& sid, std::string& name) {
    HANDLE token = FSP_FSCTL_TRANSACT_REQ_TOKEN_HANDLE(access_token);
    if (!token || token == INVALID_HANDLE_VALUE) return false;
    DWORD needed = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
    if (needed == 0) return false;
    std::vector<uint8_t> buffer(needed);
    if (!GetTokenInformation(token, TokenUser, buffer.data(), needed, &needed)) return false;
    PSID psid = reinterpret_cast<TOKEN_USER*>(buffer.data())->User.Sid;
    LPWSTR sid_text = nullptr;
    if (ConvertSidToStringSidW(psid, &sid_text)) {
        const int need = WideCharToMultiByte(CP_UTF8, 0, sid_text, -1, nullptr, 0, nullptr,
                                             nullptr);
        sid.assign(static_cast<size_t>(need > 0 ? need - 1 : 0), '\0');
        if (need > 1) {
            WideCharToMultiByte(CP_UTF8, 0, sid_text, -1, sid.data(), need, nullptr, nullptr);
        }
        LocalFree(sid_text);
    }
    wchar_t account[256] = {};
    wchar_t domain[256] = {};
    DWORD account_len = 256;
    DWORD domain_len = 256;
    SID_NAME_USE use;
    if (LookupAccountSidW(nullptr, psid, account, &account_len, domain, &domain_len, &use)) {
        std::wstring full(domain);
        if (!full.empty()) full += L"\\";
        full += account;
        const int need = WideCharToMultiByte(CP_UTF8, 0, full.c_str(), -1, nullptr, 0, nullptr,
                                             nullptr);
        name.assign(static_cast<size_t>(need > 0 ? need - 1 : 0), '\0');
        if (need > 1) {
            WideCharToMultiByte(CP_UTF8, 0, full.c_str(), -1, name.data(), need, nullptr,
                                nullptr);
        }
    }
    return !sid.empty() || !name.empty();
}

// Access token of the current Create/Open or Rename request; 0 when the request carries none.
UINT64 request_access_token() {
    auto* context = FspFileSystemGetOperationContext();
    if (!context) return 0;
    if (context->Request->Kind == FspFsctlTransactCreateKind) {
        return context->Request->Req.Create.AccessToken;
    }
    if (context->Request->Kind == FspFsctlTransactSetInformationKind) {
        return context->Request->Req.SetInformation.Info.Rename.AccessToken;
    }
    return 0;
}

// Identity for the current Create/Rename caller; false = no rule matched (deny).
bool caller_rule(State& state, common::IdentityRule& out) {
    if (!state.identity_enforced) {
        out = state.default_identity;
        return true;
    }
    std::string sid;
    std::string name;
    token_account(request_access_token(), sid, name);
    const auto rule = state.identities.lookup(sid, name);
    if (!rule) return false;
    out = *rule;
    return true;
}

struct IdentityScope {
    client::Client& client;
    bool had_previous = false;
    client::ClientIdentity previous{};
    explicit IdentityScope(client::Client& target, const common::IdentityRule& rule)
        : client(target) {
        // Save/restore rather than clear: pool workers and inline fallbacks can nest a
        // scope inside the dispatcher's own scope, which must survive the inner one.
        had_previous = client.has_thread_identity();
        previous = client.current_identity();
        client::ClientIdentity identity;
        identity.user_id = rule.uid;
        identity.group_id = rule.gid;
        client.set_thread_identity(identity);
    }
    ~IdentityScope() {
        if (had_previous) {
            client.set_thread_identity(previous);
        } else {
            client.clear_thread_identity();
        }
    }
};

constexpr UINT32 kWriteIntentMask =
    FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_WRITE_EA | FILE_WRITE_ATTRIBUTES | DELETE |
    WRITE_DAC | WRITE_OWNER;
// Data writes only: opening a FILE_ATTRIBUTE_READONLY file for write must be refused, but
// DELETE/attribute access is governed by WinFsp's access check.
constexpr UINT32 kDataWriteMask =
    GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA | FILE_APPEND_DATA;

bool file_is_readonly(const Handle& handle) {
    std::lock_guard lock(*handle.open.stat_mutex);
    return (handle.open.stat.mode & 0222) == 0;
}

// A symlink node is only reachable through an OPEN_REPARSE_POINT handle (ordinary opens
// follow it). BeeGFS stores the target in the entry's data, so a data write or truncate
// would destroy the link; Windows only ever manipulates the target through the reparse
// FSCTL. NTFS allows the same write harmlessly because its target is in the reparse record.
bool is_symlink_handle(const Handle& handle) {
    std::lock_guard lock(*handle.open.data_mutex);
    return handle.open.node.entry.entry_type == 3;
}

State* state_of(FSP_FILE_SYSTEM* fs) { return static_cast<State*>(fs->UserContext); }


void mount_log(const char* format, ...) {
    static std::mutex log_mutex;
    static constexpr wchar_t kLogPath[] = L"C:\\ProgramData\\beegfs-win-mount.log";
    static constexpr wchar_t kOldPath[] = L"C:\\ProgramData\\beegfs-win-mount.log.1";
    // Bound the file with one old generation. A listing that skips many invalid-UTF-8
    // names must not grow it without limit.
    static constexpr long long kMaxLogBytes = 16ll * 1024 * 1024;
    std::lock_guard log_lock(log_mutex);
    // Open per line and share everything: an operator must be able to read (or back up,
    // rename, delete) the log while the mount runs, and a second mount process must be
    // able to append to it. A persistent CRT handle denied both.
    auto open_log = [] {
        return CreateFileW(kLogPath, FILE_APPEND_DATA,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    };
    HANDLE file = open_log();
    if (file == INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file, &size)) {
        CloseHandle(file);
        return;
    }
    if (size.QuadPart >= kMaxLogBytes) {
        CloseHandle(file);
        // Rotate one generation, then log into the fresh file. All mounts open with delete
        // sharing, so the rename works while they run and readers see the new file.
        if (!MoveFileExW(kLogPath, kOldPath, MOVEFILE_REPLACE_EXISTING)) return;
        file = open_log();
        if (file == INVALID_HANDLE_VALUE) return;
    }
    char line[4096];
    va_list args;
    va_start(args, format);
    const int length = std::vsnprintf(line, sizeof line, format, args);
    va_end(args);
    if (length < 0) {
        CloseHandle(file);
        return;
    }
    size_t used = std::min(static_cast<size_t>(length), sizeof line - 2);
    line[used++] = '\n';
    DWORD written = 0;
    WriteFile(file, line, static_cast<DWORD>(used), &written, nullptr);
    CloseHandle(file);
}

NTSTATUS status_of(Error error) {
    return static_cast<NTSTATUS>(filesystem::ntstatus_from_error(error));
}

bool utf8_to_wide(const std::string& text, std::wstring& out) {
    out.clear();
    if (text.empty()) return true;
    // Reject invalid server names instead of replacing bytes with U+FFFD, which would
    // rename the entry and can make two Linux names look identical on Windows.
    const int need = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                                         static_cast<int>(text.size()), nullptr, 0);
    if (need <= 0) return false;
    out.resize(static_cast<size_t>(need));
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                               static_cast<int>(text.size()), out.data(), need) > 0;
}

bool wide_to_utf8(PCWSTR text, std::string& out) {
    if (!text) return false;
    out.clear();
    // Unpaired surrogates cannot be sent to BeeGFS without silently changing the name.
    const int need =
        WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text, -1, nullptr, 0, nullptr, nullptr);
    // 0 is a conversion failure (for example an unpaired surrogate); 1 is an empty string.
    if (need == 0) return false;
    if (need == 1) return true;
    out.resize(static_cast<size_t>(need));
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text, -1, out.data(), need, nullptr,
                            nullptr) == 0) {
        return false;
    }
    out.resize(static_cast<size_t>(need - 1));
    return true;
}

void forget_security(State& state, const std::string& entry_id);
void forget_ea(State& state, const std::string& entry_id);
void forget_link_directory(State& state, const std::string& entry_id);
void apply_link_form(State& state, const std::string& entry_id, uint32_t entry_type,
                     FSP_FSCTL_FILE_INFO* info);
uint32_t loaded_ea_size(State& state, const Node& node);

// A meta invalidation means another client changed the file. FspFileSystemNotify makes the
// WinFsp driver flush and purge the open file's cached and memory-mapped pages
// (FspFileNodeInvalidateCachesAndNotifyChangeByName -> CcCoherencyFlushAndPurgeCache), so
// subsequent mapped reads re-fill through this filesystem instead of serving stale pages.
// Cached Windows ACL/EA copies for the entry are dropped too: they are xattrs the other
// client may have changed.
void purge_cached_pages(State& state, const std::string& entry_id) {
    // Do not drop the symlink file/directory form: Windows fixes it at creation, and an
    // invalidation (for example the one a rename produces) must not make a file-form link
    // to a directory start looking like a folder link. The form dies with the entry.
    if (!entry_id.empty()) {
        forget_security(state, entry_id);
        forget_ea(state, entry_id);
        std::lock_guard lock(state.loaded_mutex);
        state.ea_loaded.erase(entry_id);
    } else {
        std::vector<std::string> loaded_ids;
        {
            std::lock_guard lock(state.acl_mutex);
            for (const auto& [id, sd] : state.acls) {
                (void)sd;
                loaded_ids.push_back(id);
            }
        }
        {
            std::lock_guard lock(state.ea_mutex);
            for (const auto& [id, value] : state.eas) {
                (void)value;
                loaded_ids.push_back(id);
            }
        }
        for (const std::string& id : loaded_ids) {
            forget_security(state, id);
            forget_ea(state, id);
        }
        std::lock_guard lock(state.loaded_mutex);
        state.acl_loaded.clear();
        state.ea_loaded.clear();
    }
    if (!state.file_system) return;
    std::vector<std::string> paths;
    {
        std::lock_guard lock(state.handles_mutex);
        auto add = [&paths](const std::vector<Handle*>& handles) {
            for (Handle* handle : handles) {
                // The EA cache was just dropped; reload EaSize on the next file info.
                handle->ea_size_unknown.store(true);
                paths.push_back(handle_path(*handle));
            }
        };
        if (entry_id.empty()) {
            for (const auto& [id, handles] : state.open_handles) {
                (void)id;
                add(handles);
            }
        } else {
            const auto it = state.open_handles.find(entry_id);
            if (it != state.open_handles.end()) add(it->second);
        }
    }
    if (std::getenv("BEEGFS_MMAP_DEBUG")) {
        mount_log("purge %zu open path(s) for entry %s", paths.size(),
                  entry_id.empty() ? "<all>" : entry_id.c_str());
    }
    for (const std::string& path : paths) {
        if (path.empty()) continue;
        std::wstring wide;
        if (!utf8_to_wide(path, wide)) continue;
        for (WCHAR& c : wide) {
            if (c == L'/') c = L'\\';
        }
        if (wide.empty() || wide.front() != L'\\') wide.insert(wide.begin(), L'\\');
        // The name is counted without a terminating NUL: the driver validates every character
        // of the declared length and rejects a NUL (see winfsp-tests hooks.c MaybeNotify).
        const SIZE_T name_bytes = wide.size() * sizeof(WCHAR);
        const size_t total = sizeof(FSP_FSCTL_NOTIFY_INFO) + name_bytes;
        if (total > 0xFFFF) continue;
        std::vector<uint64_t> storage((total + 7) / 8);
        auto* info = reinterpret_cast<FSP_FSCTL_NOTIFY_INFO*>(storage.data());
        info->Size = static_cast<UINT16>(total);
        info->Filter = FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE;
        info->Action = FILE_ACTION_MODIFIED;
        std::memcpy(info->FileNameBuf, wide.data(), name_bytes);
        std::vector<uint64_t> batch((total + 15) / 8);
        ULONG bytes = 0;
        if (!FspFileSystemAddNotifyInfo(info, batch.data(), static_cast<ULONG>(batch.size() * 8),
                                        &bytes)) {
            continue;
        }
        FspFileSystemNotify(state.file_system,
                            reinterpret_cast<FSP_FSCTL_NOTIFY_INFO*>(batch.data()), bytes);
    }
}

void coherence_loop(State& state) {
    // Bound one cycle's metadata cost on mounts with many open files: each cycle checks a
    // window of handles and the window advances, so every handle is still checked every
    // ceil(handles / kHandlesPerCycle) cycles. Push invalidations do not wait for the poll.
    constexpr size_t kHandlesPerCycle = 256;
    size_t cursor = 0;
    for (;;) {
        {
            std::unique_lock lock(state.coherence_mutex);
            if (state.coherence_cv.wait_for(
                    lock, std::chrono::milliseconds(state.coherence_interval_ms),
                    [&] { return state.coherence_stop; })) {
                return;
            }
        }
        std::vector<Handle*> handles;
        {
            std::lock_guard lock(state.handles_mutex);
            for (const auto& [id, list] : state.open_handles) {
                (void)id;
                for (Handle* handle : list) {
                    handle->retain();
                    handles.push_back(handle);
                }
            }
        }
        // Many handles can name the same entry; stat each entry at most once per cycle.
        // The identity is part of the key because the stat runs as the caller's BeeGFS user.
        struct CycleStat {
            bool tried = false;
            bool ok = false;
            protocol::StatData stat;
        };
        std::unordered_map<std::string, CycleStat> cycle_stats;
        const PollBatch batch = plan_poll_batch(handles.size(), cursor, kHandlesPerCycle);
        cursor = batch.next;
        for (size_t step = 0; step < batch.count; ++step) {
            Handle* handle = handles[(batch.begin + step) % handles.size()];
            // The lock guard must die before the retained references are released: one of
            // them can be the last, and destroying the handle destroys its recovery mutex
            // while the guard still holds it (G21: 0xC0000264 in RtlReleaseSRWLockShared).
            auto poll = [&] {
            if (!handle->io_seen.load()) return;  // no cached pages yet
            std::shared_lock recovery(*handle->open.recovery_mutex);
            bool directory = false;
            std::string entry_id;
            Node node;
            {
                std::lock_guard data(*handle->open.data_mutex);
                directory = handle->open.directory;
                entry_id = handle->open.node.entry.entry_id;
                if (!directory && !entry_id.empty()) node = handle->open.node;
            }
            if (directory || entry_id.empty()) return;
            const std::string key = entry_id + "|" + std::to_string(handle->identity.uid) +
                                    ":" + std::to_string(handle->identity.gid);
            CycleStat& cycle = cycle_stats[key];
            if (!cycle.tried) {
                cycle.tried = true;
                std::string error;
                IdentityScope scope(state.client, handle->identity);
                // Use the copy: close may tear the handle's node down once the recovery
                // lock is released, and the RPC must not reference it.
                cycle.ok = state.fs.stat(node, cycle.stat, error, /*bypass_cache=*/true);
            }
            if (!cycle.ok) return;
            const protocol::StatData& stat = cycle.stat;
            const int64_t size = stat.file_size;
            const int64_t mtime = stat.modification_time;
            const int64_t seen_size = handle->coherence_size.load();
            const int64_t seen_mtime = handle->coherence_mtime.load();
            const auto decision = classify_coherence(seen_size, seen_mtime, size, mtime);
            if (decision == CoherenceDecision::Unchanged) return;
            handle->coherence_size.store(size);
            handle->coherence_mtime.store(mtime);
            if (decision != CoherenceDecision::Changed) return;
            // The adapter's own prefetch and cached EOF are stale too, not only the
            // Windows cache pages.
            drop_readahead(*handle);
            {
                std::lock_guard stat_lock(*handle->open.stat_mutex);
                handle->open.stat = stat;
            }
            handle->last_validation_ms.store(now_ms());
            purge_cached_pages(state, entry_id);
            };
            poll();
        }
        // Release every retained handle, including the ones outside this cycle's window.
        for (Handle* handle : handles) handle->release();
    }
}

// Default-on safety net: 1 s when the meta does not push invalidations, 5 s otherwise so a
// lost or disabled watcher cannot leave a pure mapped reader stale for the mount lifetime.
// BEEGFS_MMAP_COHERENCE_MS overrides the interval; 0 disables the poll.
void start_coherence(State& state, bool push_available) {
    const std::string text = read_env("BEEGFS_MMAP_COHERENCE_MS");
    bool configured = !text.empty();
    uint32_t parsed = 0;
    if (configured && !config::parse_u32(text, parsed)) {
        mount_log("ignoring invalid BEEGFS_MMAP_COHERENCE_MS=%s", text.c_str());
        configured = false;  // a typo must not disable the poll; use the default interval
    }
    const int configured_ms =
        configured ? static_cast<int>(std::min<uint32_t>(
                         parsed, static_cast<uint32_t>(std::numeric_limits<int>::max())))
                   : 0;
    const int interval_ms = coherence_interval_ms(configured, configured_ms, push_available);
    if (interval_ms == 0) {
        mount_log("coherence poll disabled");
        return;
    }
    if (interval_ms < 250) {  // guard against a busy poll
        mount_log("coherence poll interval %d ms is below the 250 ms minimum; disabled",
                  interval_ms);
        return;
    }
    state.coherence_interval_ms = interval_ms;
    mount_log("coherence poll every %d ms (%s)", interval_ms,
              configured ? "configured"
                         : (push_available ? "default safety net" : "default: no push"));
    try {
        state.coherence_thread = std::thread(coherence_loop, std::ref(state));
    } catch (const std::exception& e) {
        mount_log("coherence poll thread did not start (%s); running without the poll",
                  e.what());
    }
}

void stop_coherence(State& state) {
    {
        std::lock_guard lock(state.coherence_mutex);
        state.coherence_stop = true;
    }
    state.coherence_cv.notify_all();
    if (state.coherence_thread.joinable()) state.coherence_thread.join();
}

// WinFsp passes NT paths ("\dir\file"); the engine uses "dir/file".
bool convert_path(PCWSTR name, std::string& out) {
    if (!name) return false;
    while (*name == L'\\') ++name;
    std::string utf8;
    if (!wide_to_utf8(name, utf8)) return false;
    std::replace(utf8.begin(), utf8.end(), '\\', '/');
    if (utf8.find(':') != std::string::npos) return false;
    out = std::move(utf8);
    return true;
}

uint64_t filetime_from_seconds(int64_t seconds) {
    if (seconds <= 0) return 0;
    return (static_cast<uint64_t>(seconds) + 11644473600ull) * 10000000ull;
}

int64_t seconds_from_filetime(uint64_t filetime) {
    if (filetime == 0) return 0;
    return static_cast<int64_t>(filetime / 10000000ull) - 11644473600ll;
}

void remember_attributes(State& state, const std::string& entry_id, uint32_t attributes) {
    if (entry_id.empty()) return;
    const uint32_t bits =
        attributes & (FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM);
    std::lock_guard lock(state.attributes_mutex);
    if (state.attribute_bits.size() > 4096) state.attribute_bits.clear();
    // Keep an entry even for 0: SetFileAttributes(NORMAL) clears the archive bit, while
    // a file with no entry reports the Windows default ARCHIVE.
    state.attribute_bits[entry_id] = bits;
}

bool remembered_attributes(State& state, const std::string& entry_id, uint32_t& bits) {
    if (entry_id.empty()) return false;
    std::lock_guard lock(state.attributes_mutex);
    const auto it = state.attribute_bits.find(entry_id);
    if (it == state.attribute_bits.end()) return false;
    bits = it->second;
    return true;
}

void apply_attributes(State& state, const std::string& entry_id,
                      FSP_FSCTL_FILE_INFO* info) {
    uint32_t bits = 0;
    if (!remembered_attributes(state, entry_id, bits)) return;
    info->FileAttributes &=
        ~(FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM);
    info->FileAttributes |= bits;
}

uint32_t attributes_with_overlay(State& state, const std::string& entry_id,
                                 uint32_t base) {
    uint32_t bits = 0;
    if (!remembered_attributes(state, entry_id, bits)) return base;
    base &= ~(FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM);
    return base | bits;
}

void remember_allocation(State& state, const std::string& entry_id, int64_t bytes) {
    if (entry_id.empty()) return;
    std::lock_guard lock(state.attributes_mutex);
    if (bytes > 0) {
        if (state.allocation_bytes.size() > 4096) state.allocation_bytes.clear();
        state.allocation_bytes[entry_id] = bytes;
    } else {
        state.allocation_bytes.erase(entry_id);
    }
}

void apply_allocation(State& state, const std::string& entry_id,
                      FSP_FSCTL_FILE_INFO* info) {
    if (entry_id.empty() || info->FileAttributes & FILE_ATTRIBUTE_DIRECTORY) return;
    std::lock_guard lock(state.attributes_mutex);
    const auto it = state.allocation_bytes.find(entry_id);
    if (it != state.allocation_bytes.end() &&
        static_cast<uint64_t>(it->second) > info->AllocationSize) {
        info->AllocationSize = static_cast<uint64_t>(it->second);
    }
}

uint64_t index_number(const std::string& entry_id) {
    uint64_t hash = 1469598103934665603ull;
    for (unsigned char c : entry_id) {
        hash ^= c;
        hash *= 1099511628211ull;
    }
    return hash;
}

void fill_file_info(const protocol::EntryInfo& entry, const protocol::StatData& stat,
                    bool directory, FSP_FSCTL_FILE_INFO* info) {
    std::memset(info, 0, sizeof(*info));
    // Windows reports the default archive bit for regular files; FILE_ATTRIBUTE_NORMAL
    // would make WinFsp's create_fileattr_test (and Explorer's dirty state) wrong.
    info->FileAttributes = directory ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_ARCHIVE;
    if ((stat.mode & 0222) == 0) info->FileAttributes |= FILE_ATTRIBUTE_READONLY;
    info->FileSize = directory ? 0 : static_cast<uint64_t>(std::max<int64_t>(0, stat.file_size));
    const uint64_t allocation = (info->FileSize + 4095) & ~4095ull;
    info->AllocationSize = directory ? 0 : allocation;
    info->CreationTime = filetime_from_seconds(stat.creation_time);
    // BeeGFS may leave atime at 0 (noatime/relatime). Windows callers expect an access
    // time between the create times, so fall back to the modification/creation time.
    const int64_t access_time =
        stat.last_access_time > 0
            ? stat.last_access_time
            : (stat.modification_time > 0 ? stat.modification_time : stat.creation_time);
    info->LastAccessTime = filetime_from_seconds(access_time);
    info->LastWriteTime = filetime_from_seconds(stat.modification_time);
    info->ChangeTime = filetime_from_seconds(stat.attrib_change_time);
    info->IndexNumber = index_number(entry.entry_id);
    if (entry.entry_type == 3) {  // SYMLINK
        info->FileAttributes |= FILE_ATTRIBUTE_REPARSE_POINT;
        // WinFsp copies ReparseTag into FileAttributeTagInformation and directory entries;
        // without it tag-based tools classify the link as unknown.
        info->ReparseTag = IO_REPARSE_TAG_SYMLINK;
        info->FileSize = 0;
        info->AllocationSize = 0;
    }
}

void fill_file_info(State& state, Handle& handle, FSP_FSCTL_FILE_INFO* info) {
    protocol::StatData stat;
    {
        std::lock_guard lock(*handle.open.stat_mutex);
        stat = handle.open.stat;
    }
    fill_file_info(handle.open.node.entry, stat, handle.open.directory, info);
    apply_attributes(state, handle.open.node.entry.entry_id, info);
    apply_allocation(state, handle.open.node.entry.entry_id, info);
    apply_link_form(state, handle.open.node.entry.entry_id,
                    handle.open.node.entry.entry_type, info);
    // An invalidation dropped the EA cache; reload once so EaSize is not the pre-change
    // value forever. A failed load reports 0 and does not retry on every fill.
    if (handle.ea_size_unknown.exchange(false)) {
        uint32_t ea_size = handle.ea_size.load();
        if (state.xattr_ok.load() && !handle.open.node.entry.entry_id.empty()) {
            ea_size = loaded_ea_size(state, handle.open.node);
        }
        handle.ea_size.store(ea_size);
    }
    info->EaSize = handle.ea_size.load();
}

uint32_t directory_attributes(const Node& node) {
    uint32_t attributes = node.is_directory() ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_ARCHIVE;
    if (node.entry.entry_type == 3) attributes |= FILE_ATTRIBUTE_REPARSE_POINT;
    return attributes;
}

bool remembered_link_directory(State& state, const std::string& entry_id, bool& is_dir) {
    if (entry_id.empty()) return false;
    std::lock_guard lock(state.link_mutex);
    const auto it = state.link_directory.find(entry_id);
    if (it == state.link_directory.end()) return false;
    is_dir = it->second;
    return true;
}

void remember_link_directory(State& state, const std::string& entry_id, bool is_dir) {
    if (entry_id.empty()) return;
    std::lock_guard lock(state.link_mutex);
    if (state.link_directory.find(entry_id) == state.link_directory.end() &&
        state.link_directory.size() >= 4096) {
        // Evict one entry instead of the whole map: a clear would make every remaining
        // file-form link to a directory fall back to the target and change type.
        state.link_directory.erase(state.link_directory.begin());
    }
    state.link_directory[entry_id] = is_dir;
}

void forget_link_directory(State& state, const std::string& entry_id) {
    if (entry_id.empty()) return;
    std::lock_guard lock(state.link_mutex);
    state.link_directory.erase(entry_id);
}

// The Directory bit of a symlink is a Windows presentation fact, not stored by BeeGFS.
// Use the remembered form (exact for links created here) or resolve the target once; a
// dangling or unresolvable link keeps the file form.
bool link_directory_form(State& state, const std::string& entry_id, const std::string& path,
                         bool& is_dir) {
    if (remembered_link_directory(state, entry_id, is_dir)) return true;
    if (entry_id.empty() || path.empty()) return false;
    Node target;
    std::string ignored;
    if (!state.fs.resolve(path, target, ignored)) return false;
    if (target.entry.entry_type == 3) return false;  // a chain that did not settle
    is_dir = target.is_directory();
    remember_link_directory(state, entry_id, is_dir);
    return true;
}

void apply_link_form(State& state, const std::string& entry_id, uint32_t entry_type,
                     FSP_FSCTL_FILE_INFO* info) {
    if (entry_type != 3) return;
    bool is_dir = false;
    if (!remembered_link_directory(state, entry_id, is_dir) || !is_dir) return;
    info->FileAttributes &= ~FILE_ATTRIBUTE_ARCHIVE;
    info->FileAttributes |= FILE_ATTRIBUTE_DIRECTORY;
}

NTSTATUS copy_security(PSECURITY_DESCRIPTOR sd, PSECURITY_DESCRIPTOR out, SIZE_T* size) {
    if (!sd) return STATUS_INVALID_DEVICE_REQUEST;
    const DWORD length = GetSecurityDescriptorLength(sd);
    if (!out || !size || *size < length) {
        if (size) *size = length;
        return STATUS_BUFFER_OVERFLOW;
    }
    std::memcpy(out, sd, length);
    *size = length;
    return STATUS_SUCCESS;
}


PSECURITY_DESCRIPTOR copy_security_descriptor(PSECURITY_DESCRIPTOR sd) {
    if (!sd) return nullptr;
    const DWORD length = GetSecurityDescriptorLength(sd);
    auto* copy = static_cast<PSECURITY_DESCRIPTOR>(LocalAlloc(LPTR, length));
    if (copy) std::memcpy(copy, sd, length);
    return copy;
}

NTSTATUS entry_security(State& state, const std::string& entry_id, PSECURITY_DESCRIPTOR out,
                        SIZE_T* size) {
    // Lock order is loaded_mutex -> acl_mutex everywhere the two are held together.
    std::lock_guard loaded_lock(state.loaded_mutex);
    const bool loaded = state.acl_loaded.count(entry_id) != 0;
    std::lock_guard acl_lock(state.acl_mutex);
    auto it = state.acls.find(entry_id);
    if (it != state.acls.end()) return copy_security(it->second, out, size);
    if (state.xattr_ok.load() && !loaded) {
        return STATUS_IO_DEVICE_ERROR;  // do not fall back to Everyone-full
    }
    return copy_security(state.default_sd, out, size);
}

void remember_security(State& state, const std::string& entry_id, PSECURITY_DESCRIPTOR sd) {
    if (!sd || entry_id.empty()) return;
    PSECURITY_DESCRIPTOR copy = copy_security_descriptor(sd);
    if (!copy) return;
    std::lock_guard loaded_lock(state.loaded_mutex);
    std::lock_guard acl_lock(state.acl_mutex);
    if (state.acls.find(entry_id) == state.acls.end() && state.acls.size() >= 4096) {
        for (auto& entry : state.acls) LocalFree(entry.second);
        state.acls.clear();
        state.acl_loaded.clear();
    }
    auto it = state.acls.find(entry_id);
    if (it != state.acls.end()) LocalFree(it->second);
    state.acls[entry_id] = copy;
}

void forget_security(State& state, const std::string& entry_id) {
    {
        std::lock_guard loaded(state.loaded_mutex);
        state.acl_loaded.erase(entry_id);
    }
    std::lock_guard lock(state.acl_mutex);
    auto it = state.acls.find(entry_id);
    if (it != state.acls.end()) {
        LocalFree(it->second);
        state.acls.erase(it);
    }
}

uint32_t entry_ea_size(State& state, const std::string& entry_id) {
    std::lock_guard lock(state.ea_mutex);
    auto it = state.eas.find(entry_id);
    return it == state.eas.end() ? 0 : static_cast<uint32_t>(it->second.size());
}

NTSTATUS entry_get_ea(State& state, const std::string& entry_id, PVOID buffer, ULONG length,
                      PULONG bytes_transferred) {
    std::lock_guard loaded_lock(state.loaded_mutex);
    const bool loaded = state.ea_loaded.count(entry_id) != 0;
    std::lock_guard lock(state.ea_mutex);
    // The invalidation watcher can drop the EA cache after the caller's load; fail closed
    // rather than report a persisted EA as absent.
    if (state.xattr_ok.load() && !loaded) return STATUS_IO_DEVICE_ERROR;
    auto it = state.eas.find(entry_id);
    const size_t size = it == state.eas.end() ? 0 : it->second.size();
    if (bytes_transferred) *bytes_transferred = static_cast<ULONG>(size);
    if (size == 0) return STATUS_SUCCESS;
    if (!buffer || length < size) return STATUS_BUFFER_TOO_SMALL;
    std::memcpy(buffer, it->second.data(), size);
    return STATUS_SUCCESS;
}

void remember_ea(State& state, const std::string& entry_id, const void* data, uint32_t length) {
    if (entry_id.empty()) return;
    {
        std::lock_guard loaded_lock(state.loaded_mutex);
        std::lock_guard ea_lock(state.ea_mutex);
        if (length == 0) {
            state.eas.erase(entry_id);
        } else {
            if (state.eas.find(entry_id) == state.eas.end() &&
                state.eas.size() >= 4096) {
                state.eas.clear();
                state.ea_loaded.clear();
            }
            auto& stored = state.eas[entry_id];
            stored.assign(static_cast<const uint8_t*>(data),
                          static_cast<const uint8_t*>(data) + length);
        }
    }
    // Every open handle on the entry should report the size that was just learned.
    std::lock_guard handles(state.handles_mutex);
    const auto it = state.open_handles.find(entry_id);
    if (it == state.open_handles.end()) return;
    for (Handle* handle : it->second) {
        handle->ea_size.store(length);
        handle->ea_size_unknown.store(false);
    }
}

void forget_ea(State& state, const std::string& entry_id) {
    std::lock_guard lock(state.ea_mutex);
    state.eas.erase(entry_id);
}

constexpr const char* kAclXattrName = "user.windows.acl";
constexpr const char* kEaXattrName = "user.windows.eas";

void note_xattr_failure(State& state) {
    if (state.fs.last_error() == Error::NotSupported) state.xattr_ok.store(false);
}

bool persist_acl(State& state, const Node& node, PSECURITY_DESCRIPTOR sd) {
    if (!state.xattr_ok.load() || !sd || node.entry.entry_id.empty()) return true;
    const DWORD length = GetSecurityDescriptorLength(sd);
    std::string error;
    const bool ok = state.fs.set_xattr(
        node, kAclXattrName,
        std::span<const uint8_t>(static_cast<const uint8_t*>(sd), length), error);
    note_xattr_failure(state);
    return ok || state.fs.last_error() == Error::NotSupported;
}

bool persist_ea(State& state, const Node& node, const void* data, uint32_t length) {
    if (!state.xattr_ok.load() || node.entry.entry_id.empty()) return true;
    std::string error;
    const bool ok = state.fs.set_xattr(
        node, kEaXattrName,
        std::span<const uint8_t>(static_cast<const uint8_t*>(data), length), error);
    note_xattr_failure(state);
    return ok || state.fs.last_error() == Error::NotSupported;
}

// First open of an entry fetches persisted ACL/EA blobs; later opens use the memory maps.
// GetSecurityByName also calls this: Windows asks for the security descriptor before the open
// callback and caches the answer on the new handle, so loading later would return the default SD.
// Returns false on a transient error or a corrupt ACL: the caller must fail closed rather than
// answer with the broad default descriptor.
// One marker per entry is kept for every file touched (the normal case has no xattr), so
// the two sets need their own bound; a cleared marker only costs a reload RPC.
constexpr size_t kMaxLoadedNames = 65536;

bool load_xattr_metadata(State& state, const Node& node) {
    if (!state.xattr_ok.load() || node.entry.entry_id.empty()) return true;
    const std::string id = node.entry.entry_id;
    bool need_acl = false;
    bool need_ea = false;
    {
        std::lock_guard lock(state.loaded_mutex);
        need_acl = state.acl_loaded.count(id) == 0;
        need_ea = state.ea_loaded.count(id) == 0;
    }
    std::string error;
    if (need_acl) {
        std::vector<uint8_t> value;
        bool missing = false;
        if (!state.fs.get_xattr(node, kAclXattrName, value, error)) {
            missing = state.fs.last_error() == Error::NoData;
            if (!missing && state.fs.last_error() != Error::NotSupported) return false;
            note_xattr_failure(state);
        }
        if (!value.empty() &&
            !IsValidSecurityDescriptor(reinterpret_cast<PSECURITY_DESCRIPTOR>(value.data()))) {
            return false;  // do not silently fall back to Everyone-full
        }
        if (missing || !value.empty()) {
            if (!value.empty()) {
                remember_security(state, id, reinterpret_cast<PSECURITY_DESCRIPTOR>(value.data()));
            }
            std::lock_guard lock(state.loaded_mutex);
            if (state.acl_loaded.size() >= kMaxLoadedNames) state.acl_loaded.clear();
            state.acl_loaded.insert(id);
        }
    }
    if (need_ea) {
        std::vector<uint8_t> value;
        bool missing = false;
        if (!state.fs.get_xattr(node, kEaXattrName, value, error)) {
            missing = state.fs.last_error() == Error::NoData;
            if (!missing && state.fs.last_error() != Error::NotSupported) return false;
            note_xattr_failure(state);
        }
        // Mark loaded even for an empty value: OverwriteEx stores a zero-length EA blob and
        // a successful get of it must not keep failing GetEa or re-fetch it forever.
        if (!value.empty()) {
            remember_ea(state, id, value.data(), static_cast<uint32_t>(value.size()));
        }
        {
            std::lock_guard lock(state.loaded_mutex);
            if (state.ea_loaded.size() >= kMaxLoadedNames) state.ea_loaded.clear();
            state.ea_loaded.insert(id);
        }
    }
    return true;
}

// A push invalidation (often triggered by our own write) can drop the entry's ACL cache
// between load_xattr_metadata and entry_security; entry_security fails closed in that window.
// Reload rather than fail the caller's open.
NTSTATUS loaded_security(State& state, const Node& node, PSECURITY_DESCRIPTOR out,
                         SIZE_T* size) {
    for (int attempt = 0; attempt < 5; ++attempt) {
        if (!load_xattr_metadata(state, node)) return STATUS_IO_DEVICE_ERROR;
        const NTSTATUS status = entry_security(state, node.entry.entry_id, out, size);
        if (status != STATUS_IO_DEVICE_ERROR) return status;
    }
    mount_log("security for %s: ACL reload kept being invalidated",
              node.entry.entry_id.c_str());
    return STATUS_IO_DEVICE_ERROR;
}

// Same invalidation window as loaded_security, for the EA size reported in FileInfo.
uint32_t loaded_ea_size(State& state, const Node& node) {
    for (int attempt = 0; attempt < 5; ++attempt) {
        if (!load_xattr_metadata(state, node)) return 0;
        std::lock_guard loaded_lock(state.loaded_mutex);
        const bool loaded = state.ea_loaded.count(node.entry.entry_id) != 0;
        std::lock_guard ea_lock(state.ea_mutex);
        if (loaded || !state.xattr_ok.load()) {
            auto it = state.eas.find(node.entry.entry_id);
            return it == state.eas.end() ? 0 : static_cast<uint32_t>(it->second.size());
        }
    }
    return 0;
}

void register_handle(State& state, Handle* handle) {
    const std::string& id = handle->open.node.entry.entry_id;
    if (id.empty()) return;
    std::lock_guard lock(state.handles_mutex);
    state.open_handles[id].push_back(handle);
}

// Conservative multi-client policy (mission 9.4): one writer per file per mount.
// Readers stay concurrent; cross-mount writers are caught by file-version checks.
bool try_register_writer_exclusive(State& state, Handle* handle) {
    const std::string& id = handle->open.node.entry.entry_id;
    if (id.empty()) return true;
    const bool writer = handle->open.access_flags == protocol::kAccessReadWrite;
    std::lock_guard lock(state.handles_mutex);
    auto it = state.open_handles.find(id);
    if (writer && it != state.open_handles.end()) {
        for (Handle* other : it->second) {
            if (other->open.access_flags != protocol::kAccessReadWrite) continue;
            // The same process may legitimately hold several write handles (LMDB, parquet
            // writers); Windows allows it and FILE_SHARE_* is enforced by WinFsp. Keep the
            // cross-process single-writer rule.
            if (other->owner_pid == 0 || handle->owner_pid == 0 ||
                other->owner_pid != handle->owner_pid) {
                return false;
            }
        }
    }
    seed_coherence(*handle);
    state.open_handles[id].push_back(handle);
    return true;
}

bool unregister_handle(State& state, Handle* handle) {
    const std::string& id = handle->open.node.entry.entry_id;
    std::lock_guard lock(state.handles_mutex);
    auto it = state.open_handles.find(id);
    if (it == state.open_handles.end()) return true;
    auto& handles = it->second;
    handles.erase(std::remove(handles.begin(), handles.end(), handle), handles.end());
    if (handles.empty()) {
        state.open_handles.erase(it);
        return true;
    }
    return false;
}

uint32_t open_access_flags(UINT32 granted_access) {
    // Attribute/EA-only access does not need (or allow) a BeeGFS data session.
    const uint32_t write_mask = GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA | FILE_APPEND_DATA;
    return (granted_access & write_mask) ? protocol::kAccessReadWrite : protocol::kAccessRead;
}

std::string join_path(const std::string& dir, const std::string& name) {
    if (dir.empty()) return name;
    return dir + "/" + name;
}

// Fills FileInfo from an entry whose stat is already known (prefetched page or snapshot).
bool fill_cached_child_info(State& state, const Handle& handle,
                            const filesystem::CachedDirEntry& cached,
                            FSP_FSCTL_FILE_INFO* info) {
    protocol::EntryInfo entry;
    entry.file_name = cached.entry.name;
    entry.entry_type = cached.entry.type;
    entry.entry_id = cached.entry.entry_id;
    entry.parent_id = handle.open.node.entry.entry_id;
    entry.owner_node = handle.open.node.entry.owner_node;
    fill_file_info(entry, cached.stat, cached.entry.type == 1, info);
    apply_attributes(state, cached.entry.entry_id, info);
    apply_allocation(state, cached.entry.entry_id, info);
    info->EaSize = entry_ea_size(state, cached.entry.entry_id);
    if (cached.entry.type == 3 && cached.directory_link) {
        info->FileAttributes &= ~FILE_ATTRIBUTE_ARCHIVE;
        info->FileAttributes |= FILE_ATTRIBUTE_DIRECTORY;
    }
    return true;
}

void fill_dir_info(FSP_FSCTL_DIR_INFO* dir_info, const std::wstring& name,
                   const FSP_FSCTL_FILE_INFO& file_info) {
    dir_info->Size = static_cast<UINT16>(sizeof(FSP_FSCTL_DIR_INFO) +
                                        name.size() * sizeof(WCHAR));
    dir_info->FileInfo = file_info;
    std::memset(&dir_info->Padding, 0, sizeof(dir_info->Padding));
    std::memcpy(dir_info->FileNameBuf, name.data(), name.size() * sizeof(WCHAR));
}

// ---------------------------------------------------------------------------
// Callbacks
// ---------------------------------------------------------------------------

NTSTATUS GetVolumeInfo(FSP_FILE_SYSTEM* fs, FSP_FSCTL_VOLUME_INFO* info) {
    static constexpr WCHAR kLabel[] = L"BeeGFS";
    State& state = *state_of(fs);

    int64_t total = -1;
    int64_t free_bytes = -1;
    std::string error;
    if (!state.fs.statfs(total, free_bytes, error)) return status_of(state.fs.last_error());

    std::memset(info, 0, sizeof(*info));
    // BeeGFS volumes can exceed 4 GiB; the WinFsp fields are 64-bit.
    info->TotalSize = total < 0 ? 0 : static_cast<UINT64>(total);
    info->FreeSize = free_bytes < 0 ? 0 : static_cast<UINT64>(free_bytes);
    info->VolumeLabelLength = static_cast<UINT16>(sizeof(kLabel) - sizeof(WCHAR));
    std::memcpy(info->VolumeLabel, kLabel, sizeof(kLabel));
    return STATUS_SUCCESS;
}

// BeeGFS symlinks are exposed as NT symlink reparse points. SetReparsePoint replaces an
// entry with a BeeGFS symlink and DeleteReparsePoint replaces a link with a plain file;
// deletion of the link entry itself goes through Cleanup's unlink. Data targets are Linux
// paths; absolute targets become volume-relative ("\a\b").
const size_t kReparsePathOffset =
    FIELD_OFFSET(REPARSE_DATA_BUFFER, SymbolicLinkReparseBuffer.PathBuffer);

NTSTATUS fill_symlink_reparse(State& state, const std::string& path, PVOID buffer, PSIZE_T size) {
    Node node;
    std::string error;
    if (!state.fs.resolve_nofollow(path, node, error)) {
        return state.fs.last_error() == Error::NotFound ? STATUS_OBJECT_NAME_NOT_FOUND
                                                        : status_of(state.fs.last_error());
    }
    if (node.entry.entry_type != 3) return STATUS_NOT_A_REPARSE_POINT;

    std::string target;
    if (!state.fs.symlink_target(node, target, error)) return status_of(state.fs.last_error());
    const bool relative = target.empty() || target[0] != '/';
    std::wstring wide;
    if (!utf8_to_wide(target, wide)) return STATUS_OBJECT_NAME_INVALID;
    for (auto& c : wide) {
        if (c == L'/') c = L'\\';
    }
    if (!relative && state.mountpoint.size() >= 2 && state.mountpoint[1] == L':') {
        // Absolute BeeGFS target: address it through the mount's drive letter.
        wide = L"\\??\\" + state.mountpoint.substr(0, 2) + wide;
    }
    // NTFS stores the display form (PrintName) without the "\??\" prefix.
    std::wstring print = wide;
    if (!relative && print.rfind(L"\\??\\", 0) == 0) print.erase(0, 4);
    const SIZE_T name_bytes = wide.size() * sizeof(WCHAR);
    const SIZE_T print_bytes = print.size() * sizeof(WCHAR);
    const SIZE_T need =
        kReparsePathOffset + name_bytes + sizeof(WCHAR) + print_bytes + sizeof(WCHAR);
    if (!buffer || !size || *size < need) {
        if (size) *size = need;
        return STATUS_BUFFER_TOO_SMALL;
    }

    auto* data = static_cast<REPARSE_DATA_BUFFER*>(buffer);
    std::memset(data, 0, kReparsePathOffset);
    data->ReparseTag = IO_REPARSE_TAG_SYMLINK;
    data->ReparseDataLength = static_cast<USHORT>(need - FIELD_OFFSET(REPARSE_DATA_BUFFER,
                                                                     GenericReparseBuffer));
    data->SymbolicLinkReparseBuffer.SubstituteNameOffset = 0;
    data->SymbolicLinkReparseBuffer.SubstituteNameLength = static_cast<USHORT>(name_bytes);
    data->SymbolicLinkReparseBuffer.PrintNameOffset =
        static_cast<USHORT>(name_bytes + sizeof(WCHAR));
    data->SymbolicLinkReparseBuffer.PrintNameLength = static_cast<USHORT>(print_bytes);
    data->SymbolicLinkReparseBuffer.Flags = relative ? SYMLINK_FLAG_RELATIVE : 0;
    WCHAR* names = data->SymbolicLinkReparseBuffer.PathBuffer;
    std::memset(names, 0, name_bytes + sizeof(WCHAR) + print_bytes + sizeof(WCHAR));
    std::memcpy(names, wide.data(), name_bytes);
    std::memcpy(names + wide.size() + 1, print.data(), print_bytes);
    *size = need;
    return STATUS_SUCCESS;
}

NTSTATUS GetReparsePointByName(FSP_FILE_SYSTEM* fs, PVOID, PWSTR file_name, BOOLEAN,
                               PVOID buffer, PSIZE_T size) {
    State& state = *state_of(fs);
    IdentityScope identity_scope(state.client, state.default_identity);
    std::string path;
    if (!convert_path(file_name, path)) return STATUS_OBJECT_NAME_INVALID;
    if (!buffer) {
        Node node;
        std::string error;
        if (!state.fs.resolve_nofollow(path, node, error)) {
            if (state.fs.last_error() == Error::NotFound) return STATUS_OBJECT_NAME_NOT_FOUND;
            return status_of(state.fs.last_error());
        }
        return node.entry.entry_type == 3 ? STATUS_SUCCESS : STATUS_NOT_A_REPARSE_POINT;
    }
    return fill_symlink_reparse(state, path, buffer, size);
}

NTSTATUS GetReparsePoint(FSP_FILE_SYSTEM* fs, PVOID context, PWSTR file_name, PVOID buffer,
                         PSIZE_T size) {
    State& state = *state_of(fs);
    auto* handle = static_cast<Handle*>(context);
    if (handle && buffer) {
        IdentityScope identity_scope(state.client, handle->identity);
        return fill_symlink_reparse(state, handle_path(*handle), buffer, size);
    }
    return GetReparsePointByName(fs, nullptr, file_name, FALSE, buffer, size);
}

NTSTATUS ResolveReparsePoints(FSP_FILE_SYSTEM* fs, PWSTR file_name, UINT32 index,
                              BOOLEAN resolve_last, PIO_STATUS_BLOCK io_status, PVOID buffer,
                              PSIZE_T size) {
    return FspFileSystemResolveReparsePoints(fs, GetReparsePointByName, nullptr, file_name, index,
                                             resolve_last, io_status, buffer, size);
}

// Opens an existing entry without following a symlink in the final component.
bool open_nofollow(State& state, const std::string& path, uint32_t access, OpenHandle& out,
                   std::string& error) {
    Node node;
    if (!state.fs.resolve_nofollow(path, node, error)) return false;
    OpenHandle handle;
    handle.node = std::move(node);
    handle.directory = handle.node.is_directory();
    handle.access_flags = access;
    handle.open.access_flags = access;
    if (!state.fs.stat(handle.node, handle.stat, error)) return false;
    out = std::move(handle);
    return true;
}

NTSTATUS GetSecurityByName(FSP_FILE_SYSTEM* fs, PWSTR file_name, PUINT32 attributes,
                           PSECURITY_DESCRIPTOR sd, SIZE_T* sd_size) {
    State& state = *state_of(fs);
    // Use the caller's BeeGFS identity when Windows supplies a create token; otherwise the
    // legacy default identity (security queries carry no caller identity of their own).
    common::IdentityRule identity = state.default_identity;
    if (state.identity_enforced) {
        // WinFsp checks rename access through GetSecurityByName before the Rename callback;
        // the real request is SetInformation, not a synthetic Create.
        const UINT64 access_token = request_access_token();
        if (access_token) {
            std::string sid;
            std::string name;
            token_account(access_token, sid, name);
            const auto rule = state.identities.lookup(sid, name);
            if (!rule) return STATUS_ACCESS_DENIED;
            identity = *rule;
        }
    }
    IdentityScope identity_scope(state.client, identity);
    std::string path;
    if (!convert_path(file_name, path)) return STATUS_OBJECT_NAME_INVALID;

    // Follow the final symlink here: when GetSecurityByName reports a reparse point,
    // Windows resolves the name before a delete, which would delete the target
    // instead of the link. OPEN_REPARSE_POINT opens still see the link itself
    // through CreateImpl/open_nofollow, and ReadDirectory still marks it.
    Node node;
    std::string error;
    if (!state.fs.resolve(path, node, error)) {
        const Error resolve_error = state.fs.last_error();
        // A dangling symlink still exists as an entry. Answer for the link itself so
        // DeleteFile can remove it instead of failing on the missing target.
        Node link;
        std::string link_error;
        if (resolve_error != Error::NotFound ||
            !state.fs.resolve_nofollow(path, link, link_error) ||
            link.entry.entry_type != 3) {
            return status_of(resolve_error);
        }
        node = std::move(link);
    }
    if (attributes) {
        // GetFileAttributes reads the archive/read-only bits and the mount-local
        // hidden/system overlay; the stat is cached by the preceding resolve/open.
        protocol::StatData stat;
        if (state.fs.stat(node, stat, error)) {
            FSP_FSCTL_FILE_INFO info;
            fill_file_info(node.entry, stat, node.is_directory(), &info);
            apply_link_form(state, node.entry.entry_id, node.entry.entry_type, &info);
            *attributes =
                attributes_with_overlay(state, node.entry.entry_id, info.FileAttributes);
        } else {
            *attributes = attributes_with_overlay(state, node.entry.entry_id,
                                                  directory_attributes(node));
        }
    }
    return loaded_security(state, node, sd, sd_size);
}

NTSTATUS GetSecurity(FSP_FILE_SYSTEM* fs, PVOID context, PSECURITY_DESCRIPTOR sd,
                     SIZE_T* sd_size) {
    State& state = *state_of(fs);
    auto* handle = static_cast<Handle*>(context);
    if (!handle) return STATUS_INVALID_PARAMETER;
    IdentityScope identity_scope(state.client, handle->identity);
    std::shared_lock recovery(*handle->open.recovery_mutex);
    return loaded_security(state, handle->open.node, sd, sd_size);
}

NTSTATUS SetSecurity(FSP_FILE_SYSTEM* fs, PVOID context, SECURITY_INFORMATION info,
                     PSECURITY_DESCRIPTOR modification) {
    State& state = *state_of(fs);
    auto* handle = static_cast<Handle*>(context);
    if (!handle || !modification) return STATUS_INVALID_PARAMETER;
    IdentityScope identity_scope(state.client, handle->identity);
    if (handle->identity.read_only) return STATUS_ACCESS_DENIED;
    std::shared_lock recovery(*handle->open.recovery_mutex);

    // Copy the current descriptor under the cache lock: a push invalidation can free a
    // cached pointer right after the lock is dropped.
    const std::string& entry_id = handle->open.node.entry.entry_id;
    PSECURITY_DESCRIPTOR current = nullptr;
    PSECURITY_DESCRIPTOR current_copy = nullptr;
    for (int attempt = 0; attempt < 5 && !current; ++attempt) {
        if (!load_xattr_metadata(state, handle->open.node)) return STATUS_IO_DEVICE_ERROR;
        std::lock_guard loaded_lock(state.loaded_mutex);
        const bool loaded = state.acl_loaded.count(entry_id) != 0;
        std::lock_guard acl_lock(state.acl_mutex);
        auto it = state.acls.find(entry_id);
        if (it != state.acls.end()) {
            current_copy = copy_security_descriptor(it->second);
            if (!current_copy) return STATUS_INSUFFICIENT_RESOURCES;
            current = current_copy;
        } else if (loaded || !state.xattr_ok.load()) {
            current = state.default_sd;  // no persisted ACL
        }
        // else: the invalidation dropped the cache after the load; reload and retry.
    }
    if (!current) {
        mount_log("SetSecurity %s: ACL reload kept being invalidated", entry_id.c_str());
        return STATUS_IO_DEVICE_ERROR;
    }
    DWORD abs_size = 0;
    DWORD dacl_size = 0;
    DWORD sacl_size = 0;
    DWORD owner_size = 0;
    DWORD group_size = 0;
    MakeAbsoluteSD(current, nullptr, &abs_size, nullptr, &dacl_size, nullptr, &sacl_size,
                   nullptr, &owner_size, nullptr, &group_size);
    auto* absolute = static_cast<PSECURITY_DESCRIPTOR>(LocalAlloc(LPTR, abs_size));
    auto* abs_dacl = dacl_size ? static_cast<PACL>(LocalAlloc(LPTR, dacl_size)) : nullptr;
    auto* abs_sacl = sacl_size ? static_cast<PACL>(LocalAlloc(LPTR, sacl_size)) : nullptr;
    auto* abs_owner = owner_size ? static_cast<PSID>(LocalAlloc(LPTR, owner_size)) : nullptr;
    auto* abs_group = group_size ? static_cast<PSID>(LocalAlloc(LPTR, group_size)) : nullptr;
    NTSTATUS status = STATUS_SUCCESS;
    if (!absolute ||
        !MakeAbsoluteSD(current, absolute, &abs_size, abs_dacl, &dacl_size, abs_sacl,
                        &sacl_size, abs_owner, &owner_size, abs_group, &group_size)) {
        status = STATUS_INVALID_SECURITY_DESCR;
    } else {
        BOOL present = FALSE;
        BOOL defaulted = FALSE;
        PSID owner = nullptr;
        PSID group = nullptr;
        PACL acl = nullptr;
        if (info & OWNER_SECURITY_INFORMATION) {
            GetSecurityDescriptorOwner(modification, &owner, &defaulted);
            if (owner) SetSecurityDescriptorOwner(absolute, owner, defaulted);
        }
        if (info & GROUP_SECURITY_INFORMATION) {
            GetSecurityDescriptorGroup(modification, &group, &defaulted);
            if (group) SetSecurityDescriptorGroup(absolute, group, defaulted);
        }
        if (info & DACL_SECURITY_INFORMATION) {
            GetSecurityDescriptorDacl(modification, &present, &acl, &defaulted);
            if (present) SetSecurityDescriptorDacl(absolute, present, acl, defaulted);
        }
        if (info & SACL_SECURITY_INFORMATION) {
            GetSecurityDescriptorSacl(modification, &present, &acl, &defaulted);
            if (present) SetSecurityDescriptorSacl(absolute, present, acl, defaulted);
        }

        DWORD needed = 0;
        MakeSelfRelativeSD(absolute, nullptr, &needed);
        auto* relative = static_cast<PSECURITY_DESCRIPTOR>(LocalAlloc(LPTR, needed));
        if (!relative || !MakeSelfRelativeSD(absolute, relative, &needed)) {
            status = STATUS_INVALID_SECURITY_DESCR;
        } else if (!persist_acl(state, handle->open.node, relative)) {
            status = status_of(state.fs.last_error());
        } else {
            remember_security(state, handle->open.node.entry.entry_id, relative);
            std::lock_guard loaded(state.loaded_mutex);
            state.acl_loaded.insert(handle->open.node.entry.entry_id);
        }
        if (relative) LocalFree(relative);
    }
    if (abs_group) LocalFree(abs_group);
    if (abs_owner) LocalFree(abs_owner);
    if (abs_sacl) LocalFree(abs_sacl);
    if (abs_dacl) LocalFree(abs_dacl);
    if (absolute) LocalFree(absolute);
    if (current_copy) LocalFree(current_copy);
    return status;
}

NTSTATUS CreateImpl(FSP_FILE_SYSTEM* fs, PWSTR file_name, UINT32 create_options,
                    UINT32 granted_access, UINT32 file_attributes, UINT64 allocation_size,
                    PSECURITY_DESCRIPTOR security, PVOID extra, ULONG extra_length,
                    PVOID* file_context, FSP_FSCTL_FILE_INFO* file_info) {
    State& state = *state_of(fs);
    const bool want_directory = (create_options & FILE_DIRECTORY_FILE) != 0;
    const bool want_file = (create_options & FILE_NON_DIRECTORY_FILE) != 0;
    if (want_directory && want_file) return STATUS_INVALID_PARAMETER;

    std::string path;
    if (!convert_path(file_name, path)) return STATUS_OBJECT_NAME_INVALID;

    common::IdentityRule rule;
    if (!caller_rule(state, rule)) return STATUS_ACCESS_DENIED;
    IdentityScope identity_scope(state.client, rule);
    const uint32_t disposition = (create_options >> 24) & 0xff;
    const bool write_intent =
        (granted_access & kWriteIntentMask) != 0 || disposition != FILE_OPEN;
    if (rule.read_only && write_intent) return STATUS_ACCESS_DENIED;
    const uint32_t access = (want_directory || rule.read_only) ? protocol::kAccessRead
                                                               : open_access_flags(granted_access);
    std::string error;

    auto handle = std::make_unique<Handle>();
    handle->identity = rule;
    handle->owner_pid = FSP_FSCTL_TRANSACT_REQ_TOKEN_PID(request_access_token());
    const bool open_reparse = (create_options & FILE_OPEN_REPARSE_POINT) != 0;
    const bool opened = open_reparse
                            ? open_nofollow(state, path, access, handle->open, error)
                            : state.fs.open(path, access, handle->open, error);
    if (opened) {
        if (disposition == FILE_CREATE) {
            state.fs.close(handle->open, error);
            return STATUS_OBJECT_NAME_COLLISION;
        }
        // See Open: a directory symlink opened through the reparse point is a directory
        // object for Windows even though BeeGFS stores only "symlink".
        if (open_reparse && want_directory && handle->open.node.entry.entry_type == 3) {
            handle->open.directory = true;
        }
        if (want_directory && !handle->open.directory) {
            state.fs.close(handle->open, error);
            return STATUS_NOT_A_DIRECTORY;
        }
        if (want_file && handle->open.directory) return STATUS_FILE_IS_A_DIRECTORY;
        if (!handle->open.directory && (granted_access & kDataWriteMask) != 0 &&
            file_is_readonly(*handle)) {
            state.fs.close(handle->open, error);
            return STATUS_ACCESS_DENIED;
        }
        if (handle->open.node.entry.entry_type == 3) {
            bool ignored_dir = false;
            link_directory_form(state, handle->open.node.entry.entry_id, path, ignored_dir);
        }
        set_handle_path(*handle, std::move(path));
        if (!load_xattr_metadata(state, handle->open.node)) {
            state.fs.close(handle->open, error);
            return STATUS_IO_DEVICE_ERROR;
        }
        handle->ea_size = loaded_ea_size(state, handle->open.node);
        if (extra && extra_length > 0) {
            if (!persist_ea(state, handle->open.node, extra, extra_length)) {
                state.fs.close(handle->open, error);
                return status_of(state.fs.last_error());
            }
            remember_ea(state, handle->open.node.entry.entry_id, extra, extra_length);
            handle->ea_size = extra_length;
            std::lock_guard loaded(state.loaded_mutex);
            state.ea_loaded.insert(handle->open.node.entry.entry_id);
        }
        if (!try_register_writer_exclusive(state, handle.get())) {
            state.fs.close(handle->open, error);
            return STATUS_SHARING_VIOLATION;
        }
        // CREATE_ALWAYS on an existing file carries the requested attributes; apply
        // READONLY to the server mode so the read-only bit (and later write opens) match
        // Windows. An ordinary open passes NORMAL/0 and must not clear the local bits.
        if (file_attributes & FILE_ATTRIBUTE_READONLY) {
            client::SetAttribs attribs;
            int32_t mode = 0;
            {
                std::lock_guard lock(*handle->open.stat_mutex);
                mode = handle->open.stat.mode;
            }
            attribs.valid = protocol::kSetAttrMode;
            attribs.mode = mode & ~0222;
            if (!state.fs.set_attribs(handle->open, attribs, error)) {
                // The handle is already in open_handles; unregister before the unique_ptr
                // destroys it, or the coherence poll/flush would use freed memory.
                unregister_handle(state, handle.get());
                state.fs.close(handle->open, error);
                return status_of(state.fs.last_error());
            }
        }
        if (file_attributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) {
            // NTFS does not set ARCHIVE on directories; keep the overlay faithful.
            remember_attributes(state, handle->open.node.entry.entry_id,
                                file_attributes |
                                    (handle->open.directory ? 0u : FILE_ATTRIBUTE_ARCHIVE));
        }
        if (allocation_size > 0) {
            remember_allocation(state, handle->open.node.entry.entry_id,
                                static_cast<int64_t>(allocation_size));
        }
        fill_file_info(state, *handle, file_info);
        *file_context = handle.release();
        return STATUS_SUCCESS;
    }
    if (state.fs.last_error() != Error::NotFound) {
        mount_log("create %s: open failed (%s, error=%d)", path.c_str(), error.c_str(),
                  static_cast<int>(state.fs.last_error()));
        return status_of(state.fs.last_error());
    }
    if (disposition == FILE_OPEN || disposition == FILE_OVERWRITE) {
        return STATUS_OBJECT_NAME_NOT_FOUND;
    }

    Node created;
    const int32_t mode =
        want_directory
            ? ((file_attributes & FILE_ATTRIBUTE_READONLY) ? 0555 : 0755)
            : ((file_attributes & FILE_ATTRIBUTE_READONLY) ? 0444 : 0644);
    if (!state.fs.create(path, want_directory, mode, created, error)) {
        return status_of(state.fs.last_error());
    }

    const std::string created_path = path;
    auto keep_created = [&](const char* step) {
        // POSIX open() leaves the entry behind when a later step fails. A rollback unlink
        // would carry only parent+name and could destroy a concurrent client's replacement
        // (BeeGFS 8.4 UnlinkFile has no expected-entry-ID field), so keep the entry and log.
        mount_log("create %s: %s failed; entry %s remains", created_path.c_str(), step,
                  created.entry.entry_id.c_str());
    };

    handle = std::make_unique<Handle>();
    handle->identity = rule;
    handle->owner_pid = FSP_FSCTL_TRANSACT_REQ_TOKEN_PID(request_access_token());
    // Open the entry MkFile returned, not the name: another client may have replaced the
    // name between the create and the open, and an open-by-path would attach this handle
    // to that other file.
    if (!state.fs.open_node(created, access, handle->open, error)) {
        const NTSTATUS status = status_of(state.fs.last_error());
        mount_log("create %s: open after create failed (%s, error=%d)", path.c_str(),
                  error.c_str(), static_cast<int>(state.fs.last_error()));
        keep_created("open");
        return status;
    }
    set_handle_path(*handle, std::move(path));
    if (security) {
        if (!persist_acl(state, handle->open.node, security)) {
            const NTSTATUS status = status_of(state.fs.last_error());
            state.fs.close(handle->open, error);
            keep_created("ACL persist");
            return status;
        }
        remember_security(state, handle->open.node.entry.entry_id, security);
        std::lock_guard loaded(state.loaded_mutex);
        state.acl_loaded.insert(handle->open.node.entry.entry_id);
    }
    if (extra && extra_length > 0) {
        if (!persist_ea(state, handle->open.node, extra, extra_length)) {
            const NTSTATUS status = status_of(state.fs.last_error());
            state.fs.close(handle->open, error);
            keep_created("EA persist");
            return status;
        }
        remember_ea(state, handle->open.node.entry.entry_id, extra, extra_length);
        handle->ea_size = extra_length;
        std::lock_guard loaded(state.loaded_mutex);
        state.ea_loaded.insert(handle->open.node.entry.entry_id);
    }
    if (!try_register_writer_exclusive(state, handle.get())) {
        state.fs.close(handle->open, error);
        keep_created("exclusive-writer registration");
        return STATUS_SHARING_VIOLATION;
    }
    remember_attributes(state, handle->open.node.entry.entry_id,
                        file_attributes |
                            (want_directory ? 0u : FILE_ATTRIBUTE_ARCHIVE));
    if (allocation_size > 0) {
        remember_allocation(state, handle->open.node.entry.entry_id,
                            static_cast<int64_t>(allocation_size));
    }
    fill_file_info(state, *handle, file_info);
    *file_context = handle.release();
    return STATUS_SUCCESS;
}

NTSTATUS Create(FSP_FILE_SYSTEM* fs, PWSTR file_name, UINT32 create_options,
                UINT32 granted_access, UINT32 file_attributes, PSECURITY_DESCRIPTOR security,
                UINT64 allocation_size, PVOID* file_context, FSP_FSCTL_FILE_INFO* file_info) {
    return CreateImpl(fs, file_name, create_options, granted_access, file_attributes,
                      allocation_size, security, nullptr, 0, file_context, file_info);
}

NTSTATUS CreateEx(FSP_FILE_SYSTEM* fs, PWSTR file_name, UINT32 create_options,
                  UINT32 granted_access, UINT32 file_attributes,
                  PSECURITY_DESCRIPTOR security, UINT64 allocation_size, PVOID extra_buffer,
                  ULONG extra_length, BOOLEAN reparse_point, PVOID* file_context,
                  FSP_FSCTL_FILE_INFO* file_info) {
    if (reparse_point) return STATUS_NOT_SUPPORTED;
    return CreateImpl(fs, file_name, create_options, granted_access, file_attributes,
                      allocation_size, security, extra_buffer, extra_length, file_context,
                      file_info);
}

NTSTATUS Open(FSP_FILE_SYSTEM* fs, PWSTR file_name, UINT32 create_options,
              UINT32 granted_access, PVOID* file_context, FSP_FSCTL_FILE_INFO* file_info) {
    State& state = *state_of(fs);
    common::IdentityRule rule;
    if (!caller_rule(state, rule)) return STATUS_ACCESS_DENIED;
    IdentityScope identity_scope(state.client, rule);
    if (rule.read_only && (granted_access & kWriteIntentMask) != 0) {
        return STATUS_ACCESS_DENIED;
    }
    std::string path;
    if (!convert_path(file_name, path)) return STATUS_OBJECT_NAME_INVALID;

    auto handle = std::make_unique<Handle>();
    handle->identity = rule;
    handle->owner_pid = FSP_FSCTL_TRANSACT_REQ_TOKEN_PID(request_access_token());
    std::string error;
    const bool opened =
        (create_options & FILE_OPEN_REPARSE_POINT) != 0
            ? open_nofollow(state, path,
                            rule.read_only ? protocol::kAccessRead
                                           : open_access_flags(granted_access),
                            handle->open, error)
            : state.fs.open(path,
                            rule.read_only ? protocol::kAccessRead
                                           : open_access_flags(granted_access),
                            handle->open, error);
    if (!opened) {
        return status_of(state.fs.last_error());
    }
    // BeeGFS symlinks do not record whether the target is a file or a directory. Windows
    // opens a directory symlink with OPEN_REPARSE_POINT|FILE_DIRECTORY_FILE to delete or
    // query it; present that handle as a directory (the node stays SYMLINK, so Cleanup
    // and rename still act on the link, not the target).
    if ((create_options & FILE_OPEN_REPARSE_POINT) && (create_options & FILE_DIRECTORY_FILE) &&
        handle->open.node.entry.entry_type == 3) {
        handle->open.directory = true;
    }
    if ((create_options & FILE_DIRECTORY_FILE) && !handle->open.directory) {
        state.fs.close(handle->open, error);
        return STATUS_NOT_A_DIRECTORY;
    }
    if ((create_options & FILE_NON_DIRECTORY_FILE) && handle->open.directory) {
        return STATUS_FILE_IS_A_DIRECTORY;
    }
    if (!handle->open.directory && (granted_access & kDataWriteMask) != 0 &&
        file_is_readonly(*handle)) {
        state.fs.close(handle->open, error);
        return STATUS_ACCESS_DENIED;
    }
    // CREATE_ALWAYS / FILE_OVERWRITE / FILE_SUPERSEDE on an existing file must truncate;
    // the Open callback owns it (WinFsp routes these dispositions here, not to Overwrite).
    // The truncate is destructive, so every check that can still refuse the open and every
    // per-handle registration runs first: a failed open must not have changed the file.
    const uint32_t disposition = (create_options >> 24) & 0xff;
    const bool truncating =
        !handle->open.directory && (disposition == FILE_SUPERSEDE ||
                                    disposition == FILE_OVERWRITE ||
                                    disposition == FILE_OVERWRITE_IF);
    if (truncating && handle->open.node.entry.entry_type == 3) {
        // The node's data is the link target (see is_symlink_handle).
        state.fs.close(handle->open, error);
        return STATUS_ACCESS_DENIED;
    }
    if (handle->open.node.entry.entry_type == 3) {
        bool ignored_dir = false;
        link_directory_form(state, handle->open.node.entry.entry_id, path, ignored_dir);
    }
    set_handle_path(*handle, std::move(path));
    if (!load_xattr_metadata(state, handle->open.node)) {
        state.fs.close(handle->open, error);
        return STATUS_IO_DEVICE_ERROR;
    }
    handle->ea_size = loaded_ea_size(state, handle->open.node);
    if (!try_register_writer_exclusive(state, handle.get())) {
        state.fs.close(handle->open, error);
        return STATUS_SHARING_VIOLATION;
    }
    if (truncating) {
        if (!state.fs.truncate(handle->open, 0, error)) {
            const NTSTATUS status = status_of(state.fs.last_error());
            unregister_handle(state, handle.get());
            state.fs.close(handle->open, error);
            return status;
        }
        adopt_validation_stamp(state, *handle);
    }
    fill_file_info(state, *handle, file_info);
    *file_context = handle.release();
    return STATUS_SUCCESS;
}

NTSTATUS Overwrite(FSP_FILE_SYSTEM* fs, PVOID context, UINT32 attributes,
                   BOOLEAN replace_attributes, UINT64 allocation,
                   FSP_FSCTL_FILE_INFO* file_info) {
    State& state = *state_of(fs);
    auto* handle = static_cast<Handle*>(context);
    if (!handle) return STATUS_INVALID_PARAMETER;
    if (is_symlink_handle(*handle)) return STATUS_ACCESS_DENIED;
    IdentityScope identity_scope(state.client, handle->identity);
    if (handle->identity.read_only) return STATUS_ACCESS_DENIED;
    drop_readahead(*handle);
    std::string error;
    // Do not hold the recovery lock across truncate: truncate takes io_mutex exclusively
    // while session recovery takes it shared, so recovery-then-io would deadlock against
    // the io-then-recovery order in write/recover_session and retarget_handle.
    if (!state.fs.truncate(handle->open, 0, error)) return status_of(state.fs.last_error());
    std::shared_lock recovery(*handle->open.recovery_mutex);
    // CREATE_ALWAYS on an existing file arrives here with the requested attributes;
    // WinFsp's create_fileattr test reads them back immediately.
    if (attributes != INVALID_FILE_ATTRIBUTES) {
        int32_t current_mode = 0;
        {
            std::lock_guard lock(*handle->open.stat_mutex);
            current_mode = handle->open.stat.mode;
        }
        int32_t mode = current_mode;
        if (attributes & FILE_ATTRIBUTE_READONLY) {
            mode &= ~0222;
        } else if (replace_attributes) {
            mode |= 0200;
        }
        if (mode != current_mode) {
            client::SetAttribs attribs;
            attribs.valid = protocol::kSetAttrMode;
            attribs.mode = mode;
            if (!state.fs.set_attribs(handle->open, attribs, error)) {
                return status_of(state.fs.last_error());
            }
        }
        if (replace_attributes ||
            (attributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM))) {
            remember_attributes(state, handle->open.node.entry.entry_id,
                                attributes | FILE_ATTRIBUTE_ARCHIVE);
        }
    }
    if (allocation > 0) {
        remember_allocation(state, handle->open.node.entry.entry_id,
                            static_cast<int64_t>(allocation));
    }
    adopt_validation_stamp(state, *handle);
    fill_file_info(state, *handle, file_info);
    return STATUS_SUCCESS;
}

NTSTATUS OverwriteEx(FSP_FILE_SYSTEM* fs, PVOID context, UINT32 attributes,
                     BOOLEAN replace_attributes, UINT64 allocation,
                     PFILE_FULL_EA_INFORMATION ea, ULONG ea_length,
                     FSP_FSCTL_FILE_INFO* file_info) {
    State& state = *state_of(fs);
    auto* handle = static_cast<Handle*>(context);
    if (!handle) return STATUS_INVALID_PARAMETER;
    if (handle->identity.read_only) return STATUS_ACCESS_DENIED;
    NTSTATUS status = Overwrite(fs, context, attributes, replace_attributes, allocation, file_info);
    if (!NT_SUCCESS(status)) return status;
    std::shared_lock recovery(*handle->open.recovery_mutex);
    if (!persist_ea(state, handle->open.node, ea, ea_length)) {
        return status_of(state.fs.last_error());
    }
    remember_ea(state, handle->open.node.entry.entry_id, ea, ea_length);
    {
        std::lock_guard loaded(state.loaded_mutex);
        state.ea_loaded.insert(handle->open.node.entry.entry_id);
    }
    handle->ea_size = ea_length;
    fill_file_info(state, *handle, file_info);
    return STATUS_SUCCESS;
}

NTSTATUS GetEa(FSP_FILE_SYSTEM* fs, PVOID context, PFILE_FULL_EA_INFORMATION ea, ULONG ea_length,
               PULONG bytes_transferred) {
    State& state = *state_of(fs);
    auto* handle = static_cast<Handle*>(context);
    if (!handle) return STATUS_INVALID_PARAMETER;
    IdentityScope identity_scope(state.client, handle->identity);
    std::shared_lock recovery(*handle->open.recovery_mutex);
    if (!load_xattr_metadata(state, handle->open.node)) return STATUS_IO_DEVICE_ERROR;
    return entry_get_ea(state, handle->open.node.entry.entry_id, ea, ea_length,
                        bytes_transferred);
}

NTSTATUS SetEa(FSP_FILE_SYSTEM* fs, PVOID context, PFILE_FULL_EA_INFORMATION ea, ULONG ea_length,
               FSP_FSCTL_FILE_INFO* file_info) {
    State& state = *state_of(fs);
    auto* handle = static_cast<Handle*>(context);
    if (!handle) return STATUS_INVALID_PARAMETER;
    IdentityScope identity_scope(state.client, handle->identity);
    if (handle->identity.read_only) return STATUS_ACCESS_DENIED;
    std::shared_lock recovery(*handle->open.recovery_mutex);
    if (!persist_ea(state, handle->open.node, ea, ea_length)) {
        return status_of(state.fs.last_error());  // not persisted: report, do not pretend
    }
    remember_ea(state, handle->open.node.entry.entry_id, ea, ea_length);
    {
        std::lock_guard loaded(state.loaded_mutex);
        state.ea_loaded.insert(handle->open.node.entry.entry_id);
    }
    handle->ea_size = ea_length;
    fill_file_info(state, *handle, file_info);
    return STATUS_SUCCESS;
}

void Cleanup(FSP_FILE_SYSTEM* fs, PVOID context, PWSTR file_name, ULONG flags) {
    State& state = *state_of(fs);
    auto* handle = static_cast<Handle*>(context);
    if (!handle) return;
    const bool deleting = (flags & FspCleanupDelete) != 0;
    // The FSD detects writes through mapped pages and asks for the archive bit here (NTFS
    // sets it on every modification). Keep the mount-local attribute overlay in step.
    if ((flags & FspCleanupSetArchiveBit) && !deleting) {
        std::string archive_id;
        bool regular_file = false;
        {
            std::lock_guard data(*handle->open.data_mutex);
            archive_id = handle->open.node.entry.entry_id;
            regular_file =
                !handle->open.directory && handle->open.node.entry.entry_type == 2;
        }
        if (regular_file && !archive_id.empty()) {
            uint32_t bits = FILE_ATTRIBUTE_ARCHIVE;
            remembered_attributes(state, archive_id, bits);
            remember_attributes(state, archive_id, bits | FILE_ATTRIBUTE_ARCHIVE);
        }
    }
    if (!deleting) return;
    IdentityScope identity_scope(state.client, handle->identity);
    if (handle->identity.read_only) {
        mount_log("Cleanup: delete denied for read-only identity");
        return;
    }
    std::string path;
    if (!convert_path(file_name, path)) return;
    std::string error;
    std::shared_lock recovery(*handle->open.recovery_mutex);
    std::string entry_id;
    bool handle_directory = false;
    {
        std::lock_guard data(*handle->open.data_mutex);
        entry_id = handle->open.node.entry.entry_id;
        handle_directory = handle->open.directory;
    }
    // POSIX unlink keeps open sessions usable; start any still-lazy sessions
    // before the name (and its entry) disappear.
    std::vector<Handle*> others;
    {
        std::lock_guard lock(state.handles_mutex);
        auto it = state.open_handles.find(entry_id);
        if (it != state.open_handles.end()) {
            for (Handle* other : it->second) {
                if (other != handle && !other->open.directory) {
                    other->retain();  // may be closed concurrently once the lock is dropped
                    others.push_back(other);
                }
            }
        }
    }
    // The deleting handle can also still issue I/O after Cleanup (WinFsp contract);
    // it needs a session before the entry is unlinked just like the others.
    if (!handle_directory) {
        handle->retain();
        others.push_back(handle);
    }
    bool warm_failed = false;
    for (Handle* other : others) {
        bool closed = false;
        {
            std::lock_guard lock(*other->open.data_mutex);
            closed = other->open.closed;
        }
        // A handle that already ran Close needs no session; warming it would leak one.
        if (!closed) {
            // Warm the session as the handle's own user: another user's write handle must
            // not be opened with the deleter's uid/gid and lose its session after unlink.
            IdentityScope other_identity(state.client, other->identity);
            std::string ignored;
            if (!state.fs.ensure_open(other->open, ignored)) warm_failed = true;
        }
        other->release();
    }
    if (warm_failed) {
        // Windows already accepted the delete; honor it and leave a diagnostic. Open
        // handles whose session could not be started may fail subsequent reads.
        mount_log("Cleanup: session warm-up failed for %s; deleting anyway", path.c_str());
    }
    forget_security(state, entry_id);
    forget_ea(state, entry_id);
    // Decide by the entry at the name, not by the followed target: a symlink whose target
    // is a directory opens as a directory but must be removed with unlink, otherwise the
    // rmdir fails (the meta sees a non-directory) and Windows reports a delete that did
    // not happen. A vanished entry keeps the handle's type as a best-effort fallback.
    bool directory = handle_directory;
    Node named;
    std::string probe_error;
    if (state.fs.resolve_nofollow(path, named, probe_error)) {
        directory = named.is_directory();
    }
    if (!state.fs.remove(path, directory, error)) {
        mount_log("Cleanup: delete of %s failed: %s", path.c_str(), error.c_str());
    } else {
        forget_link_directory(state, entry_id);
    }
}

void Close(FSP_FILE_SYSTEM* fs, PVOID context) {
    State& state = *state_of(fs);
    auto* handle = static_cast<Handle*>(context);
    if (!handle) return;
    IdentityScope identity_scope(state.client, handle->identity);
    std::string error;
    const std::string entry_id = handle->open.node.entry.entry_id;
    const bool last = unregister_handle(state, handle);
    if (last) {
        // The initial allocation is a per-open Windows hint; once no handle remains the
        // file's allocation is its rounded size again (WinFsp create_allocation_test).
        remember_allocation(state, entry_id, 0);
    }
    state.fs.close(handle->open, error);
    handle->release();
}

NTSTATUS Read(FSP_FILE_SYSTEM* fs, PVOID context, PVOID buffer, UINT64 offset, ULONG length,
              PULONG bytes_transferred) {
    State& state = *state_of(fs);
    auto* handle = static_cast<Handle*>(context);
    if (!handle) return STATUS_INVALID_PARAMETER;
    IdentityScope identity_scope(state.client, handle->identity);
    *bytes_transferred = 0;
    bool directory = false;
    uint32_t access_flags = protocol::kAccessRead;
    {
        std::lock_guard data(*handle->open.data_mutex);
        directory = handle->open.directory;
        access_flags = handle->open.open.access_flags;
    }
    if (directory) return STATUS_INVALID_PARAMETER;
    handle->io_seen.store(true);
    {
        std::shared_lock recovery(*handle->open.recovery_mutex);
        if (!refresh_after_invalidation(state, *handle)) {
            return status_of(state.fs.last_error());
        }
    }

    int64_t size = 0;
    {
        std::lock_guard lock(*handle->open.stat_mutex);
        size = handle->open.stat.file_size;
    }
    if (offset >= static_cast<uint64_t>(std::max<int64_t>(0, size))) {
        return STATUS_END_OF_FILE;
    }
    const size_t wanted = static_cast<size_t>(
        std::min<uint64_t>(length, static_cast<uint64_t>(size) - offset));

    const bool read_only = access_flags == protocol::kAccessRead;
    if (read_only && cached_read(*handle, static_cast<int64_t>(offset), wanted, buffer) ==
                         wanted) {
        *bytes_transferred = static_cast<ULONG>(wanted);
        return STATUS_SUCCESS;
    }

    if (wanted >= 65536) {
        FSP_FILE_SYSTEM_OPERATION_CONTEXT* op_context = FspFileSystemGetOperationContext();
        const UINT64 hint = op_context->Request->Hint;
        const int64_t available = std::max<int64_t>(0, size - static_cast<int64_t>(offset));
        size_t fetch = wanted;
        if (read_only) {
            fetch = static_cast<size_t>(
                std::min<int64_t>(available,
                                  std::max<int64_t>(static_cast<int64_t>(wanted), 4 << 20)));
        }
        std::string read_entry_id;
        {
            std::lock_guard data_lock(*handle->open.data_mutex);
            read_entry_id = handle->open.node.entry.entry_id;
        }
        const auto read_stamp = state.fs.validation_stamp(read_entry_id);
        handle->retain();
        bool queued = false;
        try {
            queued = state.submit(
                [fs, &state, handle, buffer, offset, wanted, fetch, read_only, hint,
                 read_entry_id, read_stamp] {
                    bool ok = false;
                    size_t count = 0;
                    // An allocation failure must not escape the worker thread: report it
                    // to Windows instead of terminating the mount with a pending IRP.
                    const std::int32_t guard = run_async_guarded(
                        [&] {
                            IdentityScope identity_scope(state.client, handle->identity);
                            std::vector<uint8_t> data;
                            std::string error;
                            ok = state.fs.read(handle->open, static_cast<int64_t>(offset),
                                               fetch, data, error);
                            count = ok ? std::min(wanted, data.size()) : 0;
                            if (ok) std::memcpy(buffer, data.data(), count);
                            if (ok && read_only && data.size() >= wanted) {
                                // Do not keep bytes fetched before an invalidation or a
                                // retarget.
                                std::string current_id;
                                {
                                    std::lock_guard data_lock(*handle->open.data_mutex);
                                    current_id = handle->open.node.entry.entry_id;
                                }
                                if (current_id == read_entry_id &&
                                    state.fs.validation_stamp(current_id) == read_stamp) {
                                    store_readahead(*handle, static_cast<int64_t>(offset), data);
                                }
                            }
                        },
                        STATUS_INSUFFICIENT_RESOURCES, STATUS_UNEXPECTED_IO_ERROR);

                    FSP_FSCTL_TRANSACT_RSP response;
                    std::memset(&response, 0, sizeof(response));
                    response.Size = sizeof(response);
                    response.Kind = FspFsctlTransactReadKind;
                    response.Hint = hint;
                    response.IoStatus.Status =
                        guard != 0 ? static_cast<NTSTATUS>(guard)
                                   : (ok ? STATUS_SUCCESS : status_of(state.fs.last_error()));
                    response.IoStatus.Information = static_cast<ULONG_PTR>(static_cast<ULONG>(
                        guard != 0 ? 0 : count));
                    FspFileSystemSendResponse(fs, &response);
                    handle->release();
                });
        } catch (...) {
            queued = false;
        }
        if (queued) {
            *bytes_transferred = 0;
            return STATUS_PENDING;
        }
        handle->release();
    }

    std::vector<uint8_t> data;
    std::string error;
    if (!state.fs.read(handle->open, static_cast<int64_t>(offset), wanted, data, error)) {
        return status_of(state.fs.last_error());
    }
    const size_t count = std::min(wanted, data.size());
    std::memcpy(buffer, data.data(), count);
    *bytes_transferred = static_cast<ULONG>(count);
    return STATUS_SUCCESS;
}

// A successful write through any handle in this process moves the shared EOF, so the
// next append needs no metadata round trip. A changed validation stamp (local truncate,
// remote invalidation) still forces a fresh stat in the caller.
void note_written_range(State& state, Handle& handle, uint64_t offset, size_t written) {
    if (written == 0) return;
    const std::string& id = handle.open.node.entry.entry_id;
    const int64_t end = static_cast<int64_t>(offset + written);
    {
        std::lock_guard lock(*handle.open.stat_mutex);
        if (end > handle.open.stat.file_size) handle.open.stat.file_size = end;
    }
    const auto stamp = state.fs.validation_stamp(id);
    std::lock_guard lock(state.append_tail_mutex);
    if (state.append_tails.size() > 4096) state.append_tails.clear();
    auto& tail = state.append_tails[id];
    if (end > tail.size) tail.size = end;
    tail.stamp = stamp;
}

NTSTATUS Write(FSP_FILE_SYSTEM* fs, PVOID context, PVOID buffer, UINT64 offset, ULONG length,
               BOOLEAN write_to_end, BOOLEAN constrained_io, PULONG bytes_transferred,
               FSP_FSCTL_FILE_INFO* file_info) {
    State& state = *state_of(fs);
    auto* handle = static_cast<Handle*>(context);
    if (!handle) return STATUS_INVALID_PARAMETER;
    if (is_symlink_handle(*handle)) return STATUS_ACCESS_DENIED;
    IdentityScope identity_scope(state.client, handle->identity);
    if (handle->identity.read_only) return STATUS_ACCESS_DENIED;
    *bytes_transferred = 0;
    bool directory = false;
    {
        std::lock_guard data_lock(*handle->open.data_mutex);
        directory = handle->open.directory;
    }
    if (directory) return STATUS_INVALID_PARAMETER;
    handle->io_seen.store(true);
    {
        std::shared_lock recovery(*handle->open.recovery_mutex);
        if (!refresh_after_invalidation(state, *handle)) {
            return status_of(state.fs.last_error());
        }
    }

    std::shared_ptr<std::unique_lock<filesystem::IoGate>> append_guard;
    int64_t current_size = 0;
    if (write_to_end) {
        // Serialize appends per entry (not per handle): two handles in one process may
        // append to the same file. The EOF is refreshed under the gate, but only once per
        // kAppendStatRefreshMs; our own append writes move the shared tail without an RPC.
        const std::string& entry_id = handle->open.node.entry.entry_id;
        const size_t stripe = std::hash<std::string>{}(entry_id) % State::kAppendStripes;
        append_guard =
            std::make_shared<std::unique_lock<filesystem::IoGate>>(state.append_gates[stripe]);
        const auto stamp = state.fs.validation_stamp(entry_id);
        bool reused = false;
        {
            std::lock_guard lock(state.append_tail_mutex);
            auto it = state.append_tails.find(entry_id);
            if (it != state.append_tails.end() && it->second.stamp == stamp &&
                now_ms() - it->second.stat_ms < State::kAppendStatRefreshMs) {
                current_size = it->second.size;
                reused = true;
            }
        }
        if (reused) {
            std::lock_guard lock(*handle->open.stat_mutex);
            if (current_size > handle->open.stat.file_size) {
                handle->open.stat.file_size = current_size;
            }
        } else {
            protocol::StatData fresh;
            std::string stat_error;
            if (!state.fs.stat(handle->open.node, fresh, stat_error, true)) {
                return status_of(state.fs.last_error());
            }
            {
                std::lock_guard lock(*handle->open.stat_mutex);
                handle->open.stat = fresh;
            }
            current_size = fresh.file_size;
            const auto after = state.fs.validation_stamp(entry_id);
            std::lock_guard lock(state.append_tail_mutex);
            if (state.append_tails.size() > 4096) state.append_tails.clear();
            state.append_tails[entry_id] = {current_size, after, now_ms()};
        }
    } else {
        std::lock_guard lock(*handle->open.stat_mutex);
        current_size = handle->open.stat.file_size;
    }
    uint64_t write_offset = write_to_end ? static_cast<uint64_t>(current_size) : offset;
    size_t wanted = length;
    if (constrained_io) {
        const uint64_t size = static_cast<uint64_t>(std::max<int64_t>(0, current_size));
        if (write_offset >= size) {
            wanted = 0;
        } else {
            wanted = static_cast<size_t>(std::min<uint64_t>(wanted, size - write_offset));
        }
    }
    const auto* bytes = static_cast<const uint8_t*>(buffer);
    if (wanted > 0) drop_readahead(*handle);
    if (wanted >= 65536) {
        FSP_FILE_SYSTEM_OPERATION_CONTEXT* op_context = FspFileSystemGetOperationContext();
        const UINT64 hint = op_context->Request->Hint;
        // Hold the write barrier from queueing onward: a flush/close/truncate must wait
        // for this write even before a worker picks it up.
        std::shared_ptr<std::shared_lock<filesystem::IoGate>> barrier;
        bool retained = false;
        bool queued = false;
        try {
            barrier = std::make_shared<std::shared_lock<filesystem::IoGate>>(
                *handle->open.io_mutex);
            handle->retain();
            retained = true;
            queued = state.submit([fs, &state, handle, bytes, write_offset, wanted, hint,
                                   barrier, append_guard]() mutable {
                size_t written = 0;
                bool ok = false;
                FSP_FSCTL_FILE_INFO info{};
                // An allocation failure must not escape the worker thread: report it to
                // Windows instead of terminating the mount with a pending IRP.
                const std::int32_t guard = run_async_guarded(
                    [&] {
                        if (const int delay = async_write_test_delay_ms(); delay > 0) {
                            std::this_thread::sleep_for(std::chrono::milliseconds(delay));
                        }
                        IdentityScope identity_scope(state.client, handle->identity);
                        std::string error;
                        ok = state.fs.write_locked(
                            handle->open, static_cast<int64_t>(write_offset),
                            std::span<const uint8_t>(bytes, wanted), written, error);
                        if (ok) {
                            note_written_range(state, *handle, write_offset, written);
                            adopt_validation_stamp(state, *handle);
                        }
                        fill_file_info(state, *handle, &info);
                    },
                    STATUS_INSUFFICIENT_RESOURCES, STATUS_UNEXPECTED_IO_ERROR);

                FSP_FSCTL_TRANSACT_RSP response;
                std::memset(&response, 0, sizeof(response));
                response.Size = sizeof(response);
                response.Kind = FspFsctlTransactWriteKind;
                response.Hint = hint;
                response.IoStatus.Status =
                    guard != 0 ? static_cast<NTSTATUS>(guard)
                               : (ok ? STATUS_SUCCESS : status_of(state.fs.last_error()));
                response.IoStatus.Information = static_cast<ULONG_PTR>(
                    static_cast<ULONG>(guard != 0 ? 0 : written));
                response.Rsp.Write.FileInfo = info;
                if (guard != 0) std::memset(&response.Rsp.Write.FileInfo, 0, sizeof info);
                FspFileSystemSendResponse(fs, &response);
                // Release the IoGate locks while the handle still owns the gates: the
                // task's reference can be the last one, and the lock destructors must not
                // touch a destroyed handle (same class as G21).
                barrier.reset();
                append_guard.reset();
                handle->release();
            });
        } catch (...) {
            queued = false;
        }
        if (queued) {
            *bytes_transferred = 0;
            return STATUS_PENDING;
        }
        if (retained) handle->release();
        barrier.reset();  // fall through to the synchronous path without the held lock
    }

    if (wanted > 0) {
        size_t written = 0;
        std::string error;
        if (!state.fs.write(handle->open, static_cast<int64_t>(write_offset),
                            std::span<const uint8_t>(bytes, wanted), written, error)) {
            return status_of(state.fs.last_error());
        }
        *bytes_transferred = static_cast<ULONG>(written);
        note_written_range(state, *handle, write_offset, written);
        adopt_validation_stamp(state, *handle);
    }
    fill_file_info(state, *handle, file_info);
    return STATUS_SUCCESS;
}

NTSTATUS Flush(FSP_FILE_SYSTEM* fs, PVOID context, FSP_FSCTL_FILE_INFO* file_info) {
    State& state = *state_of(fs);
    auto* handle = static_cast<Handle*>(context);
    if (!handle) {
        // NULL context = whole-volume flush (shutdown, volume handle). Flush every open
        // file and report the first failure instead of rejecting the request.
        std::vector<Handle*> handles;
        {
            std::lock_guard lock(state.handles_mutex);
            for (auto& [entry_id, list] : state.open_handles) {
                (void)entry_id;
                for (Handle* open : list) {
                    open->retain();
                    handles.push_back(open);
                }
            }
        }
        Error first = Error::Ok;
        for (Handle* open : handles) {
            bool directory = false;
            {
                std::lock_guard data(*open->open.data_mutex);
                directory = open->open.directory;
            }
            std::string error;
            if (!directory && !state.fs.flush(open->open, error) && first == Error::Ok) {
                first = state.fs.last_error();
            }
            open->release();
        }
        if (first == Error::Ok) std::memset(file_info, 0, sizeof(*file_info));
        return status_of(first);
    }
    IdentityScope identity_scope(state.client, handle->identity);
    std::string error;
    if (!state.fs.flush(handle->open, error)) return status_of(state.fs.last_error());
    {
        std::shared_lock recovery(*handle->open.recovery_mutex);
        fill_file_info(state, *handle, file_info);
    }
    return STATUS_SUCCESS;
}

NTSTATUS GetFileInfo(FSP_FILE_SYSTEM* fs, PVOID context, FSP_FSCTL_FILE_INFO* file_info) {
    State& state = *state_of(fs);
    auto* handle = static_cast<Handle*>(context);
    if (!handle) return STATUS_INVALID_PARAMETER;
    IdentityScope identity_scope(state.client, handle->identity);
    std::shared_lock recovery(*handle->open.recovery_mutex);
    if (!refresh_after_invalidation(state, *handle)) {
        return status_of(state.fs.last_error());
    }
    fill_file_info(state, *handle, file_info);
    return STATUS_SUCCESS;
}

NTSTATUS SetBasicInfo(FSP_FILE_SYSTEM* fs, PVOID context, UINT32 attributes,
                      UINT64 creation_time, UINT64 last_access_time, UINT64 last_write_time,
                      UINT64 change_time, FSP_FSCTL_FILE_INFO* file_info) {
    State& state = *state_of(fs);
    auto* handle = static_cast<Handle*>(context);
    if (!handle) return STATUS_INVALID_PARAMETER;
    IdentityScope identity_scope(state.client, handle->identity);
    if (handle->identity.read_only) return STATUS_ACCESS_DENIED;
    // BeeGFS 8.4 has no settable creation/change time. Still apply the supported fields
    // (mode, access time, write time) before reporting the unsupported ones: CopyFile sends
    // all four times in one call and would otherwise lose the write time too.
    const bool unsupported_times = creation_time != 0 || change_time != 0;
    std::shared_lock recovery(*handle->open.recovery_mutex);

    client::SetAttribs attribs;
    if (attributes != INVALID_FILE_ATTRIBUTES) {
        int32_t mode = 0;
        {
            std::lock_guard lock(*handle->open.stat_mutex);
            mode = static_cast<int32_t>(handle->open.stat.mode);
        }
        if (attributes & FILE_ATTRIBUTE_READONLY) {
            mode &= ~0222;
        } else {
            mode |= 0200;
        }
        attribs.valid |= protocol::kSetAttrMode;
        attribs.mode = mode;
    }
    if (last_write_time != 0) {
        attribs.valid |= protocol::kSetAttrModificationTime;
        attribs.modification_time = seconds_from_filetime(last_write_time);
    }
    if (last_access_time != 0) {
        attribs.valid |= protocol::kSetAttrLastAccessTime;
        attribs.last_access_time = seconds_from_filetime(last_access_time);
    }
    if (attribs.valid != 0) {
        std::string error;
        if (!state.fs.set_attribs(handle->open, attribs, error)) {
            return status_of(state.fs.last_error());
        }
        adopt_validation_stamp(state, *handle);
    }
    if (attributes != INVALID_FILE_ATTRIBUTES) {
        // HIDDEN/SYSTEM have no server field; keep them mount-local so GetFileAttributes
        // returns what SetFileAttributes accepted.
        remember_attributes(state, handle->open.node.entry.entry_id, attributes);
    }
    fill_file_info(state, *handle, file_info);
    return unsupported_times ? STATUS_NOT_SUPPORTED : STATUS_SUCCESS;
}

NTSTATUS SetFileSize(FSP_FILE_SYSTEM* fs, PVOID context, UINT64 new_size, BOOLEAN allocation,
                     FSP_FSCTL_FILE_INFO* file_info) {
    State& state = *state_of(fs);
    auto* handle = static_cast<Handle*>(context);
    if (!handle) return STATUS_INVALID_PARAMETER;
    if (is_symlink_handle(*handle)) return STATUS_ACCESS_DENIED;
    IdentityScope identity_scope(state.client, handle->identity);
    if (handle->identity.read_only) return STATUS_ACCESS_DENIED;
    std::string error;
    // BeeGFS has no separate allocation size. NTFS semantics: an allocation below the current
    // size truncates the file (TRUNCATE_EXISTING is FILE_OPEN + allocation=0); an allocation
    // above it must not grow EOF (Windows sends allocation=4096 right after SetEndOfFile(10)).
    if (allocation) {
        int64_t current = 0;
        {
            std::lock_guard lock(*handle->open.stat_mutex);
            current = handle->open.stat.file_size;
        }
        if (static_cast<int64_t>(new_size) >= current) {
            remember_allocation(state, handle->open.node.entry.entry_id,
                                static_cast<int64_t>(new_size));
            fill_file_info(state, *handle, file_info);
            return STATUS_SUCCESS;
        }
    }
    drop_readahead(*handle);
    // No recovery lock across truncate: truncate's exclusive io_mutex and the write path's
    // shared io_mutex + exclusive recovery would form an ABBA deadlock (see Overwrite).
    if (!state.fs.truncate(handle->open, static_cast<int64_t>(new_size), error)) {
        return status_of(state.fs.last_error());
    }
    std::shared_lock recovery(*handle->open.recovery_mutex);
    // A real size change invalidates a remembered allocation; report the new size.
    remember_allocation(state, handle->open.node.entry.entry_id, 0);
    adopt_validation_stamp(state, *handle);
    fill_file_info(state, *handle, file_info);
    return STATUS_SUCCESS;
}

NTSTATUS CanDelete(FSP_FILE_SYSTEM* fs, PVOID context, PWSTR file_name) {
    State& state = *state_of(fs);
    auto* handle = static_cast<Handle*>(context);
    if (!handle) return STATUS_INVALID_PARAMETER;
    IdentityScope identity_scope(state.client, handle->identity);
    if (handle->identity.read_only) return STATUS_ACCESS_DENIED;
    std::string path;
    if (!convert_path(file_name, path)) return STATUS_OBJECT_NAME_INVALID;
    Node node;
    std::string error;
    if (!state.fs.resolve_nofollow(path, node, error)) return status_of(state.fs.last_error());
    if (node.is_directory()) {
        // One entry is enough to prove non-empty; no need to list a whole large directory.
        std::vector<DirEntry> entries;
        int64_t new_offset = 0;
        if (!state.fs.list_page(node.entry, 0, 1, entries, new_offset, error)) {
            return status_of(state.fs.last_error());
        }
        if (!entries.empty()) return STATUS_DIRECTORY_NOT_EMPTY;
    }
    return STATUS_SUCCESS;
}

NTSTATUS Rename(FSP_FILE_SYSTEM* fs, PVOID context, PWSTR file_name, PWSTR new_file_name,
                BOOLEAN replace_if_exists) {
    State& state = *state_of(fs);
    common::IdentityRule rule;
    if (!caller_rule(state, rule)) return STATUS_ACCESS_DENIED;
    if (rule.read_only) return STATUS_ACCESS_DENIED;
    IdentityScope identity_scope(state.client, rule);
    std::string from;
    std::string to;
    if (!convert_path(file_name, from) || !convert_path(new_file_name, to)) {
        return STATUS_OBJECT_NAME_INVALID;
    }
    if (!replace_if_exists) {
        Node existing;
        std::string error;
        // Do not follow a final symlink: a dangling link still exists and must block the
        // rename. Only a confirmed NotFound means the name is free.
        if (state.fs.resolve_nofollow(to, existing, error)) {
            return STATUS_OBJECT_NAME_COLLISION;
        }
        if (state.fs.last_error() != Error::NotFound) return status_of(state.fs.last_error());
    } else {
        // Windows cannot replace an existing directory, even with MOVEFILE_REPLACE_EXISTING.
        Node existing;
        std::string probe_error;
        if (state.fs.resolve_nofollow(to, existing, probe_error) && existing.is_directory()) {
            return STATUS_ACCESS_DENIED;
        }
    }
    std::string error;
    if (!state.fs.rename(from, to, error)) return status_of(state.fs.last_error());
    auto* handle = static_cast<Handle*>(context);
    if (handle && !from.empty()) {
        // Rename affects every handle on the entry (and children of a renamed directory).
        std::lock_guard lock(state.handles_mutex);
        for (auto& [entry_id, handles] : state.open_handles) {
            (void)entry_id;
            for (Handle* other : handles) {
                const std::string path = handle_path(*other);
                if (path == from) {
                    set_handle_path(*other, to);
                } else if (path.size() > from.size() && path.compare(0, from.size(), from) == 0 &&
                           path[from.size()] == '/') {
                    set_handle_path(*other, to + path.substr(from.size()));
                }
            }
        }
    }
    return STATUS_SUCCESS;
}

// Full-list fallback for a marker this handle did not produce (an enumeration restart
// after a buffer/state reset). Keeps the old name-ordered semantics; rare.
// Directory snapshots are per identity: the server filters names by uid/gid, so a
// listing built as one user must never answer another user's query.
std::string snapshot_key(const Handle& handle) {
    std::string entry_id;
    {
        std::lock_guard lock(*handle.open.data_mutex);
        entry_id = handle.open.node.entry.entry_id;
    }
    return entry_id + "|" + std::to_string(handle.identity.uid) + ":" +
           std::to_string(handle.identity.gid);
}

// Stats a directory page in bounded parallel. Each child needs its own GetEntryInfo RPC;
// on a 100,000-entry directory that is the whole cost of the first walk. A vanished child
// is dropped (normal race); any other failure aborts the page.
// A window, not a whole 256-entry page, so a caller that stops after a few entries
// does not pay for the rest. The pool has a fixed eight workers (8 beat 16 on the lab
// meta: 2,389/s vs 2,025/s cold).
constexpr size_t kPrefetchWindow = 32;

bool prefetch_entries(State& state, Handle& handle, const std::string& dir_path,
                      const std::vector<DirEntry>& page, size_t begin, size_t count,
                      std::vector<filesystem::CachedDirEntry>& out, Error& error) {
    struct Result {
        protocol::StatData stat;
        Error error = Error::Io;
        bool ok = false;
        bool directory_link = false;
    };
    std::vector<Result> results(count);
    auto one = [&](size_t i) {
        Result& result = results[i];
        // Pool workers do not inherit the dispatcher's thread identity. Without this the
        // stats run as uid/gid 0 (the mount default) instead of the user behind the request.
        IdentityScope identity_scope(state.client, handle.identity);
        try {
            const DirEntry& dir_entry = page[begin + i];
            protocol::EntryInfo entry;
            entry.file_name = dir_entry.name;
            entry.entry_type = dir_entry.type;
            entry.entry_id = dir_entry.entry_id;
            entry.parent_id = handle.open.node.entry.entry_id;
            entry.owner_node = handle.open.node.entry.owner_node;
            Node node;
            node.entry = entry;
            std::string message;
            bool ok = !dir_entry.entry_id.empty() && state.fs.stat(node, result.stat, message);
            if (!ok) {
                const std::string path = join_path(dir_path, dir_entry.name);
                ok = state.fs.resolve(path, node, message) &&
                     state.fs.stat(node, result.stat, message);
            }
            result.ok = ok;
            if (!ok) {
                result.error = state.fs.last_error();
            } else if (dir_entry.type == 3 && !dir_entry.entry_id.empty()) {
                // Windows classifies a folder link by its Directory bit during a listing.
                bool is_dir = false;
                if (remembered_link_directory(state, dir_entry.entry_id, is_dir)) {
                    result.directory_link = is_dir;
                } else {
                    Node target;
                    std::string target_error;
                    if (state.fs.resolve(join_path(dir_path, dir_entry.name), target,
                                         target_error) &&
                        target.entry.entry_type != 3) {
                        result.directory_link = target.is_directory();
                        remember_link_directory(state, dir_entry.entry_id,
                                                result.directory_link);
                    }
                }
            }
        } catch (const std::exception&) {
            result.ok = false;
            result.error = Error::Io;
        }
    };
    if (count < 4) {
        for (size_t i = 0; i < count; ++i) one(i);
    } else {
        std::vector<std::function<void()>> tasks;
        try {
            tasks.reserve(count);
            for (size_t i = 0; i < count; ++i) tasks.emplace_back([&one, i] { one(i); });
        } catch (const std::exception&) {
            tasks.clear();
        }
        bool ran = false;
        if (tasks.size() == count) ran = state.stat_pool.run(tasks);
        if (!ran) {
            for (size_t i = 0; i < count; ++i) one(i);
        }
    }
    out.clear();
    out.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        if (results[i].ok) {
            const DirEntry& dir_entry = page[begin + i];
            out.push_back(filesystem::CachedDirEntry{
                DirEntry{dir_entry.name, dir_entry.type, dir_entry.entry_id}, results[i].stat,
                results[i].directory_link});
        } else if (results[i].error != Error::NotFound) {
            error = results[i].error;
            return false;
        }
    }
    return true;
}

bool prefetch_window(State& state, Handle& handle, const std::string& dir_path,
                     Handle::EnumState& e, Error& error) {
    const size_t count = std::min(kPrefetchWindow, e.page.size() - e.page_index);
    e.pending.clear();
    e.pending_index = 0;
    if (count == 0) return true;
    if (!prefetch_entries(state, handle, dir_path, e.page, e.page_index, count, e.pending,
                          error)) {
        return false;
    }
    e.page_index += count;
    return true;
}

// Resume a query whose marker did not match the handle's page state. The previous query
// emitted server order, so scan server-order pages (or the cached snapshot) without stat
// calls until the marker, then continue after it. A vanished marker restarts from the
// beginning: a weak snapshot may repeat entries but never skips them.
NTSTATUS resume_directory(State& state, Handle* handle, const std::string& marker_utf8,
                          const std::string& dir_path, const std::string& key,
                          Handle::EnumState& e) {
    constexpr uint32_t kPageLimit = 256;
    e.active = true;
    e.last_marker = marker_utf8;
    e.page.clear();
    e.page_index = 0;
    e.pending.clear();
    e.pending_index = 0;
    e.next_offset = 0;
    e.more = true;
    e.snapshot.reset();
    e.snapshot_index = 0;
    e.builder.clear();
    e.builder_bytes = 0;
    e.builder_too_big = false;
    e.from_start = false;
    e.dots_emitted = marker_utf8 == "." ? 1 : 2;

    if (state.fs.load_dir_snapshot(key, e.snapshot)) {
        // Not found means restart (0), not "end of listing": the marker can come from a
        // restart request or an older state, and the server-page path below restarts too.
        e.snapshot_index = resume_index_after(
            marker_utf8, *e.snapshot,
            [](const filesystem::CachedDirEntry& entry) -> const std::string& {
                return entry.entry.name;
            });
        return STATUS_SUCCESS;
    }

    int64_t offset = 0;
    while (true) {
        std::vector<DirEntry> page;
        int64_t new_offset = 0;
        std::string error;
        if (!state.fs.list_page(handle->open.node.entry, offset, kPageLimit, page, new_offset,
                                error)) {
            return status_of(state.fs.last_error());
        }
        const bool short_page = page.size() < kPageLimit;
        size_t at = 0;
        for (; at < page.size(); ++at) {
            if (page[at].name == marker_utf8) break;
        }
        if (at < page.size()) {
            e.page = std::move(page);
            e.page_index = at + 1;
            e.pending.clear();
            e.pending_index = 0;
            e.more = !short_page;
            e.next_offset = short_page ? offset : new_offset;
            Error stat_error = Error::Io;
            if (!prefetch_window(state, *handle, dir_path, e, stat_error)) {
                return status_of(stat_error);
            }
            return STATUS_SUCCESS;
        }
        if (short_page) {
            // Marker vanished; start over without repeating the dot entries.
            e.page.clear();
            e.page_index = 0;
            e.pending.clear();
            e.pending_index = 0;
            e.next_offset = 0;
            e.more = true;
            return STATUS_SUCCESS;
        }
        if (new_offset == offset) return STATUS_UNEXPECTED_IO_ERROR;
        offset = new_offset;
    }
}

NTSTATUS ReadDirectory(FSP_FILE_SYSTEM* fs, PVOID context, PWSTR, PWSTR marker, PVOID buffer,
                       ULONG length, PULONG bytes_transferred) {
    State& state = *state_of(fs);
    auto* handle = static_cast<Handle*>(context);
    if (!handle || !handle->open.directory) return STATUS_INVALID_PARAMETER;
    IdentityScope identity_scope(state.client, handle->identity);
    std::shared_lock recovery(*handle->open.recovery_mutex);
    const std::string directory_path = handle_path(*handle);

    std::string marker_utf8;
    if (marker && !wide_to_utf8(marker, marker_utf8)) return STATUS_OBJECT_NAME_INVALID;

    Handle::EnumState& e = handle->enumerator;
    const std::string key = snapshot_key(*handle);
    std::lock_guard enum_lock(e.mutex);
    if (marker_utf8.empty()) {
        // An empty marker always starts a new query, including a restart on the same
        // file object after a previous query finished.
        e.active = true;
        e.last_marker.clear();
        e.page.clear();
        e.page_index = 0;
        e.pending.clear();
        e.pending_index = 0;
        e.next_offset = 0;
        e.more = true;
        e.dots_emitted = 0;
        e.snapshot.reset();
        e.snapshot_index = 0;
        e.builder.clear();
        e.builder_bytes = 0;
        e.builder_too_big = false;
        e.from_start = true;
        e.builder_epoch = state.fs.cache_epoch();
        state.fs.load_dir_snapshot(key, e.snapshot);
    } else if (!e.active || marker_utf8 != e.last_marker) {
        const NTSTATUS status =
            resume_directory(state, handle, marker_utf8, directory_path, key, e);
        if (status != STATUS_SUCCESS) return status;
    }

    constexpr uint32_t kPageLimit = 256;
    constexpr size_t kSnapshotBuilderMaxBytes = 64u << 20;
    *bytes_transferred = 0;
    bool complete = true;
    std::vector<uint8_t> dir_info_storage;
    while (true) {
        if (!directory_path.empty() && e.dots_emitted < 2) {
            const char* dot = e.dots_emitted == 0 ? "." : "..";
            protocol::EntryInfo entry;
            entry.entry_type = 1;
            protocol::StatData stat;
            FSP_FSCTL_FILE_INFO info;
            fill_file_info(entry, stat, true, &info);
            std::wstring wide;
            if (!utf8_to_wide(dot, wide)) return STATUS_OBJECT_NAME_INVALID;
            dir_info_storage.resize(sizeof(FSP_FSCTL_DIR_INFO) + wide.size() * sizeof(WCHAR));
            auto* dir_info = reinterpret_cast<FSP_FSCTL_DIR_INFO*>(dir_info_storage.data());
            fill_dir_info(dir_info, wide, info);
            if (!FspFileSystemAddDirInfo(dir_info, buffer, length, bytes_transferred)) {
                complete = false;
                break;
            }
            e.last_marker = dot;
            ++e.dots_emitted;
            continue;
        }

        if (e.snapshot) {
            if (e.snapshot_index >= e.snapshot->size()) break;
            const auto& cached = (*e.snapshot)[e.snapshot_index];
            FSP_FSCTL_FILE_INFO info;
            fill_cached_child_info(state, *handle, cached, &info);
            std::wstring wide;
            if (!utf8_to_wide(cached.entry.name, wide)) {
                // Never display a replacement character in place of the stored name.
                mount_log("ReadDirectory: skipping entry %s (name is not valid UTF-8)",
                          cached.entry.entry_id.c_str());
                ++e.snapshot_index;
                continue;
            }
            dir_info_storage.resize(sizeof(FSP_FSCTL_DIR_INFO) + wide.size() * sizeof(WCHAR));
            auto* dir_info = reinterpret_cast<FSP_FSCTL_DIR_INFO*>(dir_info_storage.data());
            fill_dir_info(dir_info, wide, info);
            if (!FspFileSystemAddDirInfo(dir_info, buffer, length, bytes_transferred)) {
                complete = false;
                break;
            }
            e.last_marker = cached.entry.name;
            ++e.snapshot_index;
            continue;
        }

        if (e.pending_index >= e.pending.size()) {
            if (e.page_index < e.page.size()) {
                Error window_error = Error::Io;
                if (!prefetch_window(state, *handle, directory_path, e, window_error)) {
                    return status_of(window_error);
                }
                if (e.pending.empty()) continue;  // every child in the window vanished
                continue;
            }
            if (!e.more) break;
            std::vector<DirEntry> page;
            int64_t new_offset = 0;
            std::string error;
            if (!state.fs.list_page(handle->open.node.entry, e.next_offset, kPageLimit, page,
                                    new_offset, error)) {
                return status_of(state.fs.last_error());
            }
            if (page.empty() || page.size() < kPageLimit) {
                e.more = false;
            } else if (new_offset == e.next_offset) {
                return STATUS_UNEXPECTED_IO_ERROR;
            }
            e.next_offset = new_offset;
            e.page = std::move(page);
            e.page_index = 0;
            e.pending.clear();
            e.pending_index = 0;
            if (e.page.empty()) {
                if (!e.more) break;
                continue;
            }
            Error window_error = Error::Io;
            if (!prefetch_window(state, *handle, directory_path, e, window_error)) {
                return status_of(window_error);
            }
            if (e.pending.empty()) continue;
            continue;
        }

        const auto& cached = e.pending[e.pending_index];
        FSP_FSCTL_FILE_INFO info;
        fill_cached_child_info(state, *handle, cached, &info);

        std::wstring wide;
        if (!utf8_to_wide(cached.entry.name, wide)) {
            mount_log("ReadDirectory: skipping entry %s (name is not valid UTF-8)",
                      cached.entry.entry_id.c_str());
            ++e.pending_index;
            continue;
        }
        dir_info_storage.resize(sizeof(FSP_FSCTL_DIR_INFO) + wide.size() * sizeof(WCHAR));
        auto* dir_info = reinterpret_cast<FSP_FSCTL_DIR_INFO*>(dir_info_storage.data());
        fill_dir_info(dir_info, wide, info);
        if (!FspFileSystemAddDirInfo(dir_info, buffer, length, bytes_transferred)) {
            complete = false;
            break;
        }
        if (e.from_start && !e.builder_too_big) {
            const size_t add_bytes = sizeof(filesystem::CachedDirEntry) +
                                     cached.entry.name.size() + cached.entry.entry_id.size();
            if (e.builder_bytes + add_bytes > kSnapshotBuilderMaxBytes) {
                e.builder_too_big = true;
                e.builder.clear();
                e.builder_bytes = 0;
            } else {
                e.builder.push_back(cached);
                e.builder_bytes += add_bytes;
            }
        }
        e.last_marker = cached.entry.name;
        ++e.pending_index;
    }
    const bool at_end =
        e.snapshot ? (e.snapshot_index >= e.snapshot->size())
                   : (!e.more && e.page_index >= e.page.size() &&
                      e.pending_index >= e.pending.size());
    if (complete && at_end && e.from_start && !e.snapshot && !e.builder_too_big &&
        !e.builder.empty()) {
        state.fs.store_dir_snapshot(key, std::move(e.builder), e.builder_epoch);
        e.builder.clear();
        e.builder_bytes = 0;
    }
    if (complete) {
        FspFileSystemAddDirInfo(nullptr, buffer, length, bytes_transferred);
    }
    return STATUS_SUCCESS;
}

NTSTATUS GetDirInfoByName(FSP_FILE_SYSTEM* fs, PVOID context, PWSTR file_name,
                          FSP_FSCTL_DIR_INFO* dir_info) {
    State& state = *state_of(fs);
    auto* handle = static_cast<Handle*>(context);
    if (!handle || !handle->open.directory) return STATUS_INVALID_PARAMETER;
    IdentityScope identity_scope(state.client, handle->identity);

    std::string name;
    if (!wide_to_utf8(file_name, name)) return STATUS_OBJECT_NAME_INVALID;
    const std::string path = join_path(handle_path(*handle), name);

    Node node;
    std::string error;
    // Report the entry at the name itself: Windows expects a symlink here, not its target.
    if (!state.fs.resolve_nofollow(path, node, error)) {
        if (state.fs.last_error() == Error::NotFound) return STATUS_OBJECT_NAME_NOT_FOUND;
        return status_of(state.fs.last_error());
    }
    protocol::StatData stat;
    if (!state.fs.stat(node, stat, error)) return status_of(state.fs.last_error());
    if (node.entry.entry_type == 3) {
        bool ignored_dir = false;
        link_directory_form(state, node.entry.entry_id, path, ignored_dir);
    }

    FSP_FSCTL_FILE_INFO info;
    fill_file_info(node.entry, stat, node.is_directory(), &info);
    apply_attributes(state, node.entry.entry_id, &info);
    apply_allocation(state, node.entry.entry_id, &info);
    apply_link_form(state, node.entry.entry_id, node.entry.entry_type, &info);
    info.EaSize = entry_ea_size(state, node.entry.entry_id);
    std::wstring wide;
    if (!utf8_to_wide(name, wide)) return STATUS_OBJECT_NAME_INVALID;
    fill_dir_info(dir_info, wide, info);
    return STATUS_SUCCESS;
}

#ifndef STATUS_IO_REPARSE_TAG_NOT_HANDLED
#define STATUS_IO_REPARSE_TAG_NOT_HANDLED ((NTSTATUS)0xC0000279L)
#endif
#ifndef STATUS_IO_REPARSE_DATA_INVALID
#define STATUS_IO_REPARSE_DATA_INVALID ((NTSTATUS)0xC0000258L)
#endif

// Converts a reparse substitute name into a BeeGFS target path.
bool bee_target_from_reparse(State& state, const std::wstring& name, bool relative,
                             std::string& target) {
    std::wstring path = name;
    for (auto& c : path) {
        if (c == L'\\') c = L'/';
    }
    if (relative) {
        if (path.empty() || path[0] == L'/' || path.find(L':') != std::wstring::npos) return false;
        return wide_to_utf8(path.c_str(), target);
    }
    if (path.rfind(L"/??/", 0) == 0) path.erase(0, 4);  // "\\??\\"
    if (path.size() >= 2 && path[1] == L':') {
        const wchar_t drive = static_cast<wchar_t>(towupper(path[0]));
        const wchar_t mount = state.mountpoint.size() >= 1
                                  ? static_cast<wchar_t>(towupper(state.mountpoint[0]))
                                  : 0;
        if (drive != mount) return false;  // outside this mount
        path.erase(0, 2);
    }
    if (path.empty()) return false;
    if (path[0] != L'/') path.insert(path.begin(), L'/');
    return wide_to_utf8(path.c_str(), target);
}

// Reads the substitute name of a symlink reparse buffer after validating bounds.
bool symlink_substitute(const REPARSE_DATA_BUFFER* data, SIZE_T size, std::wstring& name,
                        bool& relative) {
    if (!data || size < kReparsePathOffset) return false;
    if (data->ReparseTag != IO_REPARSE_TAG_SYMLINK) return false;
    const auto& link = data->SymbolicLinkReparseBuffer;
    if (link.SubstituteNameOffset % sizeof(WCHAR) != 0 ||
        link.SubstituteNameLength % sizeof(WCHAR) != 0) {
        return false;
    }
    const SIZE_T begin = kReparsePathOffset + link.SubstituteNameOffset;
    const SIZE_T length = link.SubstituteNameLength;
    if (begin > size || length > size - begin) return false;
    name.assign(link.PathBuffer + link.SubstituteNameOffset / sizeof(WCHAR),
                length / sizeof(WCHAR));
    relative = (link.Flags & SYMLINK_FLAG_RELATIVE) != 0;
    return true;
}

void retarget_handle(State& state, Handle& handle, const Node& node) {
    // Close the old session first (Filesystem::close takes the I/O locks itself).
    std::string ignored;
    const uint32_t access = handle.open.access_flags;
    state.fs.close(handle.open, ignored);

    // Mutate the handle in place; its mutexes stay alive so concurrent callbacks that
    // took a shared recovery lock never see a destroyed object. Keep the original access.
    std::unique_lock io(*handle.open.io_mutex);
    std::unique_lock recovery(*handle.open.recovery_mutex);
    std::unique_lock data(*handle.open.data_mutex);
    const std::string old_id = handle.open.node.entry.entry_id;
    unregister_handle(state, &handle);
    forget_security(state, old_id);
    forget_ea(state, old_id);
    forget_link_directory(state, old_id);
    handle.open.node = node;
    handle.open.directory = node.is_directory();
    handle.open.access_flags = access;
    handle.open.open = protocol::OpenFileResp{};
    handle.open.open.access_flags = access;
    handle.open.stat = protocol::StatData{};
    handle.open.data_opened = false;
    handle.open.closed = false;
    handle.open.lock_held = false;
    handle.open.lock_fd = 0;
    handle.open.max_used_node_index = -1;
    drop_readahead(handle);
    handle.stamp_global.store(0);
    handle.stamp_entry.store(0);
    handle.last_validation_ms.store(0);
    handle.coherence_size.store(-1);
    handle.coherence_mtime.store(0);
    state.fs.stat(handle.open.node, handle.open.stat, ignored);
    handle.ea_size = loaded_ea_size(state, handle.open.node);
    seed_coherence(handle);
    adopt_validation_stamp(state, handle);
    register_handle(state, &handle);
}

NTSTATUS SetReparsePoint(FSP_FILE_SYSTEM* fs, PVOID context, PWSTR, PVOID buffer, SIZE_T size) {
    State& state = *state_of(fs);
    auto* handle = static_cast<Handle*>(context);
    if (!handle) return STATUS_INVALID_PARAMETER;
    // mklink /D creates a directory object first and then sets a symlink reparse point on
    // it; the handle is retargeted to the symlink entry below, so accept both types.
    IdentityScope identity_scope(state.client, handle->identity);
    if (handle->identity.read_only) return STATUS_ACCESS_DENIED;
    auto* data = static_cast<REPARSE_DATA_BUFFER*>(buffer);
    if (!data || data->ReparseTag != IO_REPARSE_TAG_SYMLINK) {
        return STATUS_IO_REPARSE_TAG_NOT_HANDLED;
    }
    std::wstring substitute;
    bool relative = false;
    if (!symlink_substitute(data, size, substitute, relative)) return STATUS_IO_REPARSE_DATA_INVALID;

    std::string target;
    if (!bee_target_from_reparse(state, substitute, relative, target)) {
        return STATUS_NOT_SUPPORTED;  // target outside this mount or malformed
    }
    const std::string path = handle_path(*handle);
    const size_t slash = path.rfind('/');
    const std::string parent = slash == std::string::npos ? "" : path.substr(0, slash);
    static std::atomic<unsigned> backup_seq{0};
    const std::string backup_name =
        "bgsym-" + std::to_string(static_cast<unsigned long>(GetCurrentProcessId())) + "-" +
        std::to_string(backup_seq.fetch_add(1));
    const std::string backup = parent.empty() ? backup_name : parent + "/" + backup_name;

    std::string error;
    // BeeGFS has nowhere to keep the replaced entry's data under the new symlink, so a
    // conversion would delete a file's contents or strand a directory's children (NTFS
    // keeps them in the entry). Refuse instead of reporting a destructive success. The
    // resolved entry also decides how the backup is removed, not the opened (possibly
    // followed) handle.
    bool old_directory = handle->open.directory;
    Node existing;
    bool existing_present = false;
    bool existing_link_known = false;
    bool existing_link_dir = false;
    {
        std::string probe_error;
        if (state.fs.resolve_nofollow(path, existing, probe_error)) {
            existing_present = true;
            old_directory = existing.is_directory();
            if (existing.entry.entry_type == 1) {
                std::vector<DirEntry> entries;
                int64_t offset = 0;
                if (!state.fs.list_page(existing.entry, 0, 1, entries, offset, error)) {
                    return status_of(state.fs.last_error());
                }
                if (!entries.empty()) {
                    mount_log("SetReparsePoint: refusing non-empty directory %s", path.c_str());
                    return STATUS_DIRECTORY_NOT_EMPTY;
                }
            } else if (existing.entry.entry_type == 2) {
                protocol::StatData stat;
                if (!state.fs.stat(existing, stat, error)) return status_of(state.fs.last_error());
                if (stat.file_size > 0) {
                    mount_log("SetReparsePoint: refusing non-empty file %s", path.c_str());
                    return STATUS_ACCESS_DENIED;
                }
            } else if (existing.entry.entry_type != 3) {
                return STATUS_NOT_SUPPORTED;
            } else {
                // Retargeting an existing link keeps its file/directory form.
                existing_link_known =
                    link_directory_form(state, existing.entry.entry_id, path, existing_link_dir);
            }
        } else if (state.fs.last_error() != Error::NotFound) {
            return status_of(state.fs.last_error());
        }
    }
    // Keep the old entry under a temporary name until the symlink exists, so a failed
    // creation does not lose the user's data.
    if (!state.fs.rename(path, backup, error)) return status_of(state.fs.last_error());
    Node created;
    if (!state.fs.create_symlink(path, target, created, error)) {
        const Error create_error = state.fs.last_error();
        if (create_error == Error::AlreadyExists) {
            // Another client took the name; keep the original instead of overwriting it.
            mount_log("SetReparsePoint: name reused; original kept at %s", backup.c_str());
            return status_of(create_error);
        }
        std::string restore_error;
        if (!state.fs.rename(backup, path, restore_error)) {
            mount_log("SetReparsePoint: original kept at %s; restore to %s failed (%s)",
                      backup.c_str(), path.c_str(), restore_error.c_str());
        }
        return status_of(create_error);
    }
    // Record how Windows should present the new link: mklink /D sets the reparse point on
    // a directory object (the handle is a directory); a retargeted link keeps its form.
    bool new_link_dir =
        handle->open.directory || (existing_present && existing.entry.entry_type == 1);
    if (existing_present && existing.entry.entry_type == 3 && existing_link_known) {
        new_link_dir = existing_link_dir;
    }
    remember_link_directory(state, created.entry.entry_id, new_link_dir);

    std::string ignored;
    // The replaced entry is whatever this handle named before the retarget: a file or a
    // directory (mklink /D), so remove the backup with its real type.
    if (!state.fs.remove(backup, old_directory, ignored)) {
        mount_log("SetReparsePoint: could not remove backup %s", backup.c_str());
    }
    retarget_handle(state, *handle, created);
    return STATUS_SUCCESS;
}

NTSTATUS DeleteReparsePoint(FSP_FILE_SYSTEM* fs, PVOID context, PWSTR, PVOID, SIZE_T) {
    State& state = *state_of(fs);
    auto* handle = static_cast<Handle*>(context);
    if (!handle) return STATUS_INVALID_PARAMETER;
    bool directory = false;
    bool is_link = false;
    {
        std::lock_guard data(*handle->open.data_mutex);
        directory = handle->open.directory;
        is_link = handle->open.node.entry.entry_type == 3;
    }
    // Refuse anything that is not a reparse point before the rename/create below: NTFS
    // returns ERROR_NOT_A_REPARSE_POINT and keeps the file, while converting a regular
    // file would replace its contents with an empty file.
    if (!is_link) return STATUS_NOT_A_REPARSE_POINT;
    if (directory) return STATUS_INVALID_PARAMETER;  // folder links: use RemoveDirectory
    IdentityScope identity_scope(state.client, handle->identity);
    if (handle->identity.read_only) return STATUS_ACCESS_DENIED;
    const std::string path = handle_path(*handle);
    const size_t slash = path.rfind('/');
    const std::string parent = slash == std::string::npos ? "" : path.substr(0, slash);
    static std::atomic<unsigned> backup_seq{0};
    const std::string backup_name =
        "bgsym-" + std::to_string(static_cast<unsigned long>(GetCurrentProcessId())) + "-" +
        std::to_string(backup_seq.fetch_add(1));
    const std::string backup = parent.empty() ? backup_name : parent + "/" + backup_name;

    std::string error;
    // Keep the link under a temporary name until the replacement file exists.
    if (!state.fs.rename(path, backup, error)) return status_of(state.fs.last_error());
    Node created;
    if (!state.fs.create(path, false, 0644, created, error)) {
        const Error create_error = state.fs.last_error();
        if (create_error == Error::AlreadyExists) {
            mount_log("DeleteReparsePoint: name reused; link kept at %s", backup.c_str());
            return status_of(create_error);
        }
        std::string restore_error;
        if (!state.fs.rename(backup, path, restore_error)) {
            mount_log("DeleteReparsePoint: link kept at %s; restore to %s failed (%s)",
                      backup.c_str(), path.c_str(), restore_error.c_str());
        }
        return status_of(create_error);
    }
    OpenHandle open;
    if (!state.fs.open(path, protocol::kAccessReadWrite, open, error)) {
        const Error open_error = state.fs.last_error();
        mount_log("DeleteReparsePoint: link kept at %s; new entry at %s could not be opened",
                  backup.c_str(), path.c_str());
        return status_of(open_error);
    }
    std::string ignored;
    if (!state.fs.remove(backup, false, ignored)) {
        mount_log("DeleteReparsePoint: could not remove link backup %s", backup.c_str());
    }
    retarget_handle(state, *handle, open.node);
    return STATUS_SUCCESS;
}

FSP_FILE_SYSTEM_INTERFACE make_interface() {
    FSP_FILE_SYSTEM_INTERFACE interface{};
    interface.GetVolumeInfo = GetVolumeInfo;
    interface.GetSecurityByName = GetSecurityByName;
    interface.Create = Create;
    interface.CreateEx = CreateEx;
    interface.Open = Open;
    interface.Overwrite = Overwrite;
    interface.OverwriteEx = OverwriteEx;
    interface.GetEa = GetEa;
    interface.SetEa = SetEa;
    interface.Cleanup = Cleanup;
    interface.Close = Close;
    interface.Read = Read;
    interface.Write = Write;
    interface.Flush = Flush;
    interface.GetFileInfo = GetFileInfo;
    interface.SetBasicInfo = SetBasicInfo;
    interface.SetFileSize = SetFileSize;
    interface.CanDelete = CanDelete;
    interface.Rename = Rename;
    interface.ReadDirectory = ReadDirectory;
    interface.GetSecurity = GetSecurity;
    interface.SetSecurity = SetSecurity;
    interface.GetDirInfoByName = GetDirInfoByName;
    interface.GetReparsePoint = GetReparsePoint;
    interface.SetReparsePoint = SetReparsePoint;
    interface.DeleteReparsePoint = DeleteReparsePoint;
    interface.ResolveReparsePoints = ResolveReparsePoints;
    return interface;
}

std::wstring executable_directory() {
    wchar_t path[MAX_PATH] = {};
    const DWORD length = GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) return L".";
    std::wstring full(path, length);
    const size_t slash = full.find_last_of(L"\\/");
    return slash == std::wstring::npos ? L"." : full.substr(0, slash);
}

bool load_service_config(std::wstring& mountpoint, std::string& host, uint32_t& port) {
    const std::wstring path = executable_directory() + L"\\mount.conf";
    FILE* file = nullptr;
    if (_wfopen_s(&file, path.c_str(), L"rb") != 0 || !file) {
        mount_log("service config missing: %ls", path.c_str());
        return false;
    }
    std::string text;
    char chunk[4096];
    size_t read = 0;
    while ((read = std::fread(chunk, 1, sizeof chunk, file)) > 0) {
        text.append(chunk, read);
        if (text.size() > (1u << 20)) break;  // the config is a few short lines
    }
    std::fclose(file);

    config::ServiceConfig parsed;
    std::string error;
    if (!config::parse_service_config(text, parsed, error)) {
        mount_log("service config: %s", error.c_str());
        return false;
    }
    if (!config::mountpoint_wstring(parsed.mountpoint, mountpoint)) {
        mount_log("service config mount point is not valid UTF-8");
        return false;
    }
    host = std::move(parsed.host);
    port = parsed.port;
    return true;
}

void usage() {
    std::fprintf(stderr, "usage: beegfs_mount.exe <drive:> <mgmtd-host> [mgmtd-port]\n");
}

NTSTATUS SvcStart(FSP_SERVICE* service, ULONG argc, PWSTR* argv) {
    mount_log("SvcStart argc=%lu", static_cast<unsigned long>(argc));
    std::fflush(stderr);
    std::wstring mountpoint;
    std::string host;
    uint32_t port = 8008;
    if (argc >= 3) {
        mountpoint = argv[1];
        if (!wide_to_utf8(argv[2], host)) return STATUS_INVALID_PARAMETER;
        host = config::trim(host);
        if (host.empty()) return STATUS_INVALID_PARAMETER;
        if (argc > 3) {
            std::string port_text;
            if (!wide_to_utf8(argv[3], port_text) || !config::parse_port(port_text, port)) {
                return STATUS_INVALID_PARAMETER;
            }
        }
    } else if (!load_service_config(mountpoint, host, port)) {
        usage();
        return STATUS_INVALID_PARAMETER;
    }

    auto state = std::make_unique<State>();
    state->mountpoint = mountpoint;
    const std::string cache_env = read_env("BEEGFS_META_CACHE_MS");
    if (!cache_env.empty()) {
        uint32_t value = 0;
        if (!config::parse_u32(cache_env, value) || value > 0x7FFFFFFFu) {
            mount_log("ignoring invalid BEEGFS_META_CACHE_MS=%s", cache_env.c_str());
        } else {
            state->fs.set_metadata_cache_ttl_ms(static_cast<int32_t>(value));
        }
    }
    const std::string chunk_env = read_env("BEEGFS_CREATE_CHUNK");
    if (!chunk_env.empty()) {
        uint32_t value = 0;
        if (!config::parse_u32(chunk_env, value) || !config::valid_create_chunk(value)) {
            mount_log("ignoring invalid BEEGFS_CREATE_CHUNK=%s (0 or >= 65536)",
                      chunk_env.c_str());
        } else {
            state->fs.set_create_chunk_size(value);
        }
    }
    std::string error;
    {
        std::string identity_error;
        char identity_path[MAX_PATH * 2] = {};
        std::string path;
        if (GetEnvironmentVariableA("BEEGFS_IDENTITY_FILE", identity_path,
                                    sizeof(identity_path)) > 0) {
            path = identity_path;
        } else {
            const std::wstring candidate = executable_directory() + L"\\identity.conf";
            if (GetFileAttributesW(candidate.c_str()) != INVALID_FILE_ATTRIBUTES) {
                const int need = WideCharToMultiByte(CP_UTF8, 0, candidate.c_str(), -1, nullptr,
                                                     0, nullptr, nullptr);
                path.assign(static_cast<size_t>(need > 0 ? need - 1 : 0), '\0');
                if (need > 1) {
                    WideCharToMultiByte(CP_UTF8, 0, candidate.c_str(), -1, path.data(), need,
                                        nullptr, nullptr);
                }
            }
        }
        if (path.empty()) {
            mount_log("identity map not configured; using legacy uid/gid 0 read-write");
        } else if (!state->identities.load(path, identity_error)) {
            mount_log("identity map %s invalid: %s", path.c_str(), identity_error.c_str());
            std::fprintf(stderr, "identity map %s invalid: %s\n", path.c_str(),
                         identity_error.c_str());
            return STATUS_INVALID_PARAMETER;
        } else {
            state->identity_enforced = true;
            const auto fallback = state->identities.lookup("", "");
            state->default_identity = fallback.value_or(common::IdentityRule{0, 0, true});
            mount_log("identity map loaded from %s (fallback uid=%u gid=%u %s)", path.c_str(),
                      state->default_identity.uid, state->default_identity.gid,
                      state->default_identity.read_only ? "ro" : "rw");
        }
    }
    // A service may start before the network or the BeeGFS server is reachable.
    const int connect_attempts = FspServiceIsInteractive() ? 1 : 20;
    for (int attempt = 1; attempt <= connect_attempts; ++attempt) {
        if (state->client.connect(host, port, 5000, error)) break;
        mount_log("connect %s:%u attempt %d/%d failed: %s", host.c_str(), port, attempt,
                  connect_attempts, error.c_str());
        if (attempt == connect_attempts) {
            std::fprintf(stderr, "connect to %s:%u failed: %s\n", host.c_str(), port,
                         error.c_str());
            return STATUS_IO_DEVICE_ERROR;
        }
        Sleep(3000);
    }

    // Optional push invalidation from meta (requires sysRemoteInvalEnabled=true). A silent
    // failure would leave multi-client caches stale, so record it in the mount log.
    // Diagnostic switch for testing the coherence fallback without a server change.
    bool push_available = false;
    if (std::getenv("BEEGFS_NO_PUSH_INVALIDATION")) {
        mount_log("push invalidation disabled by BEEGFS_NO_PUSH_INVALIDATION");
    } else {
        push_available = state->fs.enable_invalidation();
        if (!push_available) {
            mount_log("push invalidation unavailable (meta sysRemoteInvalEnabled?); "
                      "the coherence poll is the fallback for mapped data");
        }
    }

    ConvertStringSecurityDescriptorToSecurityDescriptorW(
        L"O:BAG:BAD:P(A;;FA;;;SY)(A;;FA;;;BA)(A;;FA;;;WD)", SDDL_REVISION_1, &state->default_sd,
        nullptr);
    std::fflush(stderr);

    FSP_FSCTL_VOLUME_PARAMS params{};
    params.Version = sizeof(params);
    params.SectorSize = 4096;
    params.SectorsPerAllocationUnit = 1;
    params.MaxComponentLength = 255;
    FILETIME now{};
    GetSystemTimeAsFileTime(&now);
    params.VolumeCreationTime =
        (static_cast<uint64_t>(now.dwHighDateTime) << 32) | now.dwLowDateTime;
    params.VolumeSerialNumber = 0xBEE6F501u;
    params.FileInfoTimeout = 1000;
    params.CaseSensitiveSearch = 1;
    params.CasePreservedNames = 1;
    params.UnicodeOnDisk = 1;
    params.PersistentAcls = 0;
    params.ExtendedAttributes = 1;
    params.ReparsePoints = 1;
    params.PostCleanupWhenModifiedOnly = 1;
    params.FlushAndPurgeOnCleanup = 1;  // conservative multi-client rule: drop cached pages on close
    params.PassQueryDirectoryFileName = 1;
    params.UmFileContextIsUserContext2 = 1;
    params.AllowOpenInKernelMode = 1;
    params.SupportsPosixUnlinkRename = 1;
    wcscpy_s(params.FileSystemName, FSP_FSCTL_VOLUME_FSNAME_SIZE / sizeof(WCHAR), L"BeeGFS");

    // Must outlive the mount: WinFsp keeps a pointer to this interface.
    static const FSP_FILE_SYSTEM_INTERFACE kInterface = make_interface();
    NTSTATUS status = FspFileSystemCreate(const_cast<PWSTR>(L"" FSP_FSCTL_DISK_DEVICE_NAME),
                                          &params, &kInterface, &state->file_system);
    if (!NT_SUCCESS(status)) {
        std::fprintf(stderr, "FspFileSystemCreate failed: 0x%08lX\n",
                     static_cast<unsigned long>(status));
        return status;
    }
    state->file_system->UserContext = state.get();
    std::fflush(stderr);
    if (const char* dbg = std::getenv("BEEGFS_WINFSP_DEBUG_LOG")) {
        if (dbg[0] == '1') {
            static HANDLE debug_handle = CreateFileW(
                L"C:\\ProgramData\\beegfs-winfsp.log", FILE_APPEND_DATA,
                FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, CREATE_ALWAYS,
                FILE_ATTRIBUTE_NORMAL, nullptr);
            if (debug_handle != INVALID_HANDLE_VALUE) FspDebugLogSetHandle(debug_handle);
            FspFileSystemSetDebugLog(state->file_system, static_cast<UINT32>(-1));
        }
    }

    status = FspFileSystemSetMountPoint(state->file_system,
                                        const_cast<PWSTR>(mountpoint.c_str()));
    if (!NT_SUCCESS(status)) {
        std::fprintf(stderr, "mount %ls failed: 0x%08lX\n", mountpoint.c_str(),
                     static_cast<unsigned long>(status));
        FspFileSystemDelete(state->file_system);
        return status;
    }

    // Start the async-read pool before the dispatcher so a thread-creation failure can
    // refuse the mount without leaving PENDING callbacks that never complete.
    if (state->start_workers(4) == 0) {
        std::fprintf(stderr, "worker thread creation failed\n");
        FspFileSystemDelete(state->file_system);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    std::fflush(stderr);
    status = FspFileSystemStartDispatcher(state->file_system, 0);
    if (!NT_SUCCESS(status)) {
        std::fprintf(stderr, "dispatcher start failed: 0x%08lX\n",
                     static_cast<unsigned long>(status));
        state->stop_workers();
        FspFileSystemDelete(state->file_system);
        return status;
    }

    state->fs.set_invalidation_hook([raw = state.get()](const std::string& entry_id) {
        purge_cached_pages(*raw, entry_id);
    });
    start_coherence(*state, push_available);
    mount_log("beegfs_mount %s mounted on %ls (mgmtd %hs:%u)", kVersion, mountpoint.c_str(),
              host.c_str(), port);
    std::fwprintf(stdout, L"BeeGFS mounted on %ls (mgmtd %hs:%u)\n", mountpoint.c_str(),
                  host.c_str(), port);
    std::fflush(stdout);
    service->UserContext = state.release();
    return STATUS_SUCCESS;
}

NTSTATUS SvcStop(FSP_SERVICE* service) {
    auto* state = static_cast<State*>(service->UserContext);
    if (!state) return STATUS_SUCCESS;
    stop_coherence(*state);
    // Stop the watcher before the WinFsp volume dies: its hook calls FspFileSystemNotify.
    state->fs.set_invalidation_hook({});
    state->client.disable_invalidation();
    FspFileSystemStopDispatcher(state->file_system);
    state->stop_workers();
    FspFileSystemDelete(state->file_system);
    if (state->default_sd) LocalFree(state->default_sd);
    for (auto& entry : state->acls) LocalFree(entry.second);
    state->eas.clear();
    delete state;
    return STATUS_SUCCESS;
}

}  // namespace

int run(int argc, wchar_t** argv) {
    if (argc > 1 && (wcscmp(argv[1], L"--version") == 0 || wcscmp(argv[1], L"-v") == 0)) {
        std::printf("beegfs_mount %s\n", kVersion);
        return 0;
    }
    if (argc > 1 && (wcscmp(argv[1], L"--help") == 0 || wcscmp(argv[1], L"-h") == 0)) {
        std::printf(
            "beegfs_mount %s\n"
            "usage: beegfs_mount <mountpoint> <mgmtd-host> [mgmtd-port]\n"
            "       beegfs_mount --version | --help\n"
            "Runs as a Windows service (BeeGFSClient) when started by the SCM;\n"
            "service mounts read packaging\\win64\\mount.conf.\n",
            kVersion);
        return 0;
    }
    static WCHAR kServiceName[] = L"BeeGFSClient";
    const ULONG result = FspServiceRun(kServiceName, SvcStart, SvcStop, 0);
    return static_cast<int>(result);
}

}  // namespace beegfs::winfsp
