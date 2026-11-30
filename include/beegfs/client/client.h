#pragma once

#include "beegfs/common/error.h"
#include "beegfs/protocol/messages.h"
#include "beegfs/transport/connection.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <condition_variable>
#include <functional>
#include <deque>
#include <map>
#include <memory>
#include <thread>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace beegfs::client {

struct RangeLockState;  // UDP LockGranted listener, defined in client.cpp

struct ClusterInfo {
    std::vector<protocol::Node> meta_nodes;
    std::vector<protocol::Node> storage_nodes;
    std::vector<protocol::TargetMapping> target_mappings;
    uint32_t root_num_id = 0;
    uint8_t root_is_mirrored = 0;
};

// BeeGFS identity used for metadata mutations. Windows SIDs are never mapped
// implicitly (mission §12); this is explicit configuration.
struct ClientIdentity {
    uint32_t user_id = 0;
    uint32_t group_id = 0;
    int32_t umask = 022;
};

// Fields selected by `valid` (protocol::kSetAttr* bits). Times are Unix seconds.
struct SetAttribs {
    int32_t valid = 0;
    int32_t mode = 0;
    int64_t modification_time = 0;
    int64_t last_access_time = 0;
    uint32_t user_id = 0;
    uint32_t group_id = 0;
};

// M2/M3/M4 client core: discovery, metadata, storage reads and basic mutations.
// One persistent mgmtd connection and one meta connection; storage is per-request.
class Client {
  public:
    explicit Client(transport::ConnectionFactory factory = {});
    ~Client();
    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;

    bool connect(const std::string& mgmtd_host, uint16_t mgmtd_port, uint32_t timeout_ms,
                 std::string& error);

    // A copy: a background refresh replaces the node/target lists, so callers must not
    // hold a reference into the live snapshot.
    ClusterInfo cluster() const;
    // Numeric ID assigned by mgmtd at registration; 1000 when registration failed.
    uint32_t client_num_id() const { return client_num_id_.load(); }
    bool registered() const { return registered_.load(); }
    // Whether mgmtd acknowledged the most recent heartbeat datagram.
    bool last_heartbeat_ok() const { return heartbeat_ok_.load(); }
    // Meta invalidation watcher: receives entry IDs changed by other clients.
    using InvalidationCallback = std::function<void(const std::string& entry_id)>;
    bool enable_invalidation(InvalidationCallback callback);
    // Stops the watcher and drops the callback; the owner must call this before it dies.
    // No callback runs after this returns, and a concurrent re-registration cannot restart
    // the watcher.
    void disable_invalidation();
    bool invalidation_enabled() const { return invalidation_enabled_.load(); }
    protocol::EntryInfo root() const;
    // Per-thread so a concurrent RPC cannot overwrite the error of a failed call.
    Error last_error() const { return last_error_; }

    void set_identity(const ClientIdentity& identity) { identity_ = identity; }
    const ClientIdentity& identity() const { return identity_; }
    // Per-callback identity for the Windows user behind the current request. The adapter
    // sets this before each filesystem call; worker threads set it again in their lambda.
    void set_thread_identity(const ClientIdentity& identity);
    static void clear_thread_identity();
    // The identity this thread's RPCs use (the caller's identity or the mount default).
    const ClientIdentity& current_identity() const { return active_identity(); }
    bool has_thread_identity() const { return thread_identity_set_; }
    // Extra attempts for storage Communication/Again results and transport failures.
    void set_retry_count(uint32_t retries) { retry_count_ = retries; }

    bool mkdir(const protocol::EntryInfo& parent, std::string_view name, int32_t mode,
               protocol::EntryInfo& out, std::string& error);
    bool create_file(const protocol::EntryInfo& parent, std::string_view name, int32_t mode,
                     protocol::EntryInfo& out, std::string& error);
    // Creates a file with an explicit Raid0 chunk size (0 = server default) and optional
    // target list (empty = server-chosen).
    bool create_file_with_pattern(const protocol::EntryInfo& parent, std::string_view name,
                                  int32_t mode, uint32_t chunk_size,
                                  const std::vector<uint16_t>& target_ids,
                                  protocol::EntryInfo& out, std::string& error,
                                  uint32_t storage_pool_id = 0);
    // True when the cluster has storage buddy groups; custom Raid0 patterns are unsafe then.
    bool has_storage_buddy_groups(std::string& error);
    // Creates a BeeGFS symlink whose stored data is `target`.
    bool create_symlink(const protocol::EntryInfo& parent, std::string_view name,
                        std::string_view target, protocol::EntryInfo& out, std::string& error);
    bool rmdir(const protocol::EntryInfo& parent, std::string_view name, std::string& error);
    bool unlink(const protocol::EntryInfo& parent, std::string_view name, std::string& error);
    bool rename(const protocol::EntryInfo& from_dir, std::string_view old_name,
                const protocol::EntryInfo& to_dir, std::string_view new_name,
                uint32_t entry_type, std::string& error);

    bool stat(const protocol::EntryInfo& entry, protocol::StatData& out, std::string& error);
    bool lookup(const protocol::EntryInfo& dir, std::string_view name, protocol::EntryInfo& out,
                std::string& error);
    bool list_dir(const protocol::EntryInfo& dir, uint32_t limit, protocol::ListDirResp& out,
                  std::string& error);
    // Follows server offsets until a short page; page_limit must be > 0.
    bool list_all(const protocol::EntryInfo& dir, uint32_t page_limit,
                  protocol::ListDirResp& out, std::string& error);
    // One ListDirFromOffset page; the adapter resumes from the returned new_offset.
    bool list_dir_page(const protocol::EntryInfo& dir, int64_t server_offset, uint32_t limit,
                       protocol::ListDirResp& out, std::string& error);
    bool open_file(const protocol::EntryInfo& file, protocol::OpenFileResp& out,
                   std::string& error, uint32_t access_flags = protocol::kAccessRead);
    // keep_dirty is used by session recovery: the handle is reopened, but data written under
    // the old session is still unflushed, so flush must not report success without an fsync.
    bool close_file(const protocol::EntryInfo& file, std::string_view file_handle,
                    std::string& error, int32_t max_used_node_index = -1,
                    bool keep_dirty = false);
    bool read_file(const protocol::OpenFileResp& open, int64_t offset, int64_t count,
                   std::vector<uint8_t>& out, std::string& error);
    // POSIX-style partial writes: on success `written` may be less than data.size().
    bool write_file(const protocol::OpenFileResp& open, int64_t offset,
                    std::span<const uint8_t> data, int64_t& written, std::string& error);
    bool flush(const protocol::OpenFileResp& open, std::string& error);
    // True while writes acknowledged for this file have not been fsynced.
    bool has_unflushed_writes(const protocol::OpenFileResp& open) const;
    // True once a session was lost with unflushed data. Flush fails until the file is closed.
    bool has_lost_writes(const protocol::OpenFileResp& open) const;
    // Marks all unflushed writes for this file as lost (called before recovery reopens it).
    void mark_unflushed_lost(const protocol::OpenFileResp& open);
    // One reference per open handle that owns the dirty/lost state for `tracking` (entry ID).
    // Filesystem takes it after a successful open and releases it when the handle dies, so
    // a failed recovery cannot hand the markers to a handle that never saw the writes.
    void retain_tracking(std::string_view tracking);
    // keep_dirty=true keeps the markers when the last reference goes away.
    void release_tracking(std::string_view tracking, bool keep_dirty);
    // Open handles that currently own the dirty/lost state for this entry (tests/diagnostics).
    size_t tracking_ref_count(std::string_view tracking) const;
    bool truncate(const protocol::EntryInfo& file, int64_t size, std::string& error);
    bool set_attribs(const protocol::EntryInfo& file, const SetAttribs& attribs,
                     std::string& error);
    // Metadata file version (multi-client cache coherence foundation).
    bool get_file_version(const protocol::EntryInfo& file, uint32_t& version, std::string& error);
    bool bump_file_version(const protocol::EntryInfo& file, std::string& error);
    // Sums sizeTotal/sizeFree over every mapped storage target.
    bool statfs(int64_t& total_bytes, int64_t& free_bytes, std::string& error);
    struct TargetStats {
        uint16_t target_id = 0;
        protocol::StatStoragePathResp stats;
    };
    // Per-target capacity and inode counts (StatStoragePath).
    bool statfs_details(std::vector<TargetStats>& out, std::string& error);
    // Extended attributes. Names keep their Linux namespace prefix ("user.", ...).
    // Requires storeClientXAttrs on the metadata server; otherwise Error::NotSupported.
    bool list_xattr(const protocol::EntryInfo& entry, std::vector<std::string>& names,
                    std::string& error);
    bool get_xattr(const protocol::EntryInfo& entry, std::string_view name,
                   std::vector<uint8_t>& value, std::string& error);
    bool set_xattr(const protocol::EntryInfo& entry, std::string_view name,
                   std::span<const uint8_t> value, int32_t flags, std::string& error);
    bool remove_xattr(const protocol::EntryInfo& entry, std::string_view name,
                      std::string& error);
    // BeeGFS entry lock on an open file handle (kEntryLock* flags). Opt-in.
    bool flock_entry(const protocol::EntryInfo& entry, std::string_view file_handle,
                     int64_t client_fd, int32_t flags, std::string& error);
    // FLockRange byte-range lock, opt-in via BEEGFS_RANGE_LOCKS=1. Without
    // protocol::kEntryLockNowait a WOULDBLOCK reply is followed by a wait for the meta UDP
    // LockGranted notification (the client Ack's it automatically) up to timeout_ms. Unlock by
    // passing protocol::kEntryLockUnlock. A grant timeout sends kEntryLockCancel, whose upstream
    // semantics remove **all** granted and pending range locks for that handle. Windows
    // LockFileEx does not reach this: WinFsp handles byte-range locks in the kernel (FsRtl) with
    // no user-mode callback.
    bool range_lock(const protocol::EntryInfo& entry, std::string_view file_handle,
                    uint64_t start, uint64_t end, int32_t flags, uint32_t timeout_ms,
                    std::string& error);
    // Management queries. GetStoragePools goes to mgmtd; GetQuotaInfo goes to a storage node
    // (only the storage daemon handles 2097; mgmtd answers "Unhandled msg"). Tools only.
    bool get_storage_pools(std::vector<protocol::StoragePoolInfo>& out, std::string& error);
    bool get_quota_info(const protocol::QuotaQuery& query, protocol::QuotaInfo& out,
                        std::string& error);
    // node_type 1 = meta, 2 = storage. Used to resolve BuddyMirror group IDs to target pairs.
    bool get_mirror_buddy_groups(uint32_t node_type, std::vector<protocol::BuddyGroup>& out,
                                 std::string& error);
    // Re-downloads the meta/storage node lists and target mappings. Called automatically
    // when a target is missing or a node can no longer be reached, so a target moved by
    // mgmtd or a changed node address does not need a remount. Throttled to one attempt
    // per 5 s; returns true without network I/O when a recent attempt is still fresh.
    bool refresh_cluster(std::string& error);

  private:
    // Idle connections keyed by host:port; acquired exclusively per request.
    bool acquire_connection(const std::string& host, uint16_t port, const std::string& scope,
                            std::unique_ptr<transport::Connection>& conn, std::string& error);
    bool ensure_range_lock_listener(std::string& error);
    bool ensure_storage_buddy_groups(std::string& error);
    void release_connection(const std::string& host, uint16_t port, const std::string& scope,
                            std::unique_ptr<transport::Connection>& conn);
    // Drops expired idle sockets and enforces the global idle cap. pool_mutex_ held.
    void reap_idle_connections_locked(std::chrono::steady_clock::time_point now);
    struct MetaEndpoint {
        std::string host;
        uint16_t port = 0;
        std::string key;  // address-key of the owning node for the preference cache
    };
    std::vector<MetaEndpoint> meta_endpoints() const;
    // Remembers the address that last accepted a connection, so later calls do not retry
    // a dead NIC first on every request.
    void remember_host(const std::string& key, const std::string& host);
    bool register_client(std::string& error);
    // Shared RegisterNode exchange. requested_id != 0 re-registers the existing node, which
    // keeps the client ID that meta opens, storage sessions and locks are keyed on.
    bool register_exchange(transport::Connection& connection, uint32_t requested_id,
                           protocol::RegisterNodeResp& info, std::string& error);
    void unregister_client();
    bool start_heartbeat();
    void stop_heartbeat();
    void heartbeat_loop();
    bool send_heartbeat_once();
    // Re-registers after repeated heartbeat failures (mgmtd restart) and adopts a new ID.
    bool reregister_client();
    bool authenticate_connection(transport::Connection& connection, std::string& error);
    bool load_auth_hash(std::string& error);
    bool handshake_connection(transport::Connection& connection, std::string& error);
    bool start_invalidation();
    void stop_invalidation();
    void watcher_loop();
    // node_target_id locates the storage node; request_target_id is what goes into the
    // message/header (a BuddyMirror group ID for type 3). mirror_second sets the SECOND flag.
    bool read_target(const protocol::OpenFileResp& open, uint16_t node_target_id,
                     uint16_t request_target_id, bool mirror_second, int64_t target_offset,
                     int64_t count, std::vector<uint8_t>& out, std::string& error);
    bool write_segment(const protocol::OpenFileResp& open, uint16_t node_target_id,
                       uint16_t request_target_id, int64_t target_offset, int64_t length,
                       std::span<const uint8_t> chunk, int64_t& result, std::string& error);
    static uint16_t node_target_for_slot(const protocol::OpenFileResp& open, uint32_t slot);
    // Sends one framed request plus its raw write payload and returns the response body.
    // `sent` (optional) is set once the request may have reached the server, so a caller can
    // tell a failure-before-send from an uncertain write result.
    // node_target_id locates the storage node; request_target_id is what goes into the
    // message/header (a BuddyMirror group ID for type 3).
    bool storage_transact(uint16_t node_target_id, uint16_t request_target_id,
                          std::vector<uint8_t> message, std::span<const uint8_t> payload,
                          uint16_t expected_type, std::vector<uint8_t>& body,
                          std::string& error, bool* sent = nullptr);
    // Sends one framed request plus its raw write payload, then parses the i64 response.
    bool storage_request(uint16_t node_target_id, uint16_t request_target_id,
                         std::vector<uint8_t> message, std::span<const uint8_t> payload,
                         uint16_t expected_type, int64_t& result, std::string& error,
                         bool* sent = nullptr);
    bool storage_node_for_target(uint16_t target_id, protocol::Node& out) const;
    // Resolves a target to its storage node, refreshing the cluster once when the target is
    // not in the current mapping.
    bool resolve_storage_node(uint16_t target_id, protocol::Node& out, std::string& error);
    // Acquires a pooled storage connection. On a connection failure it refreshes the cluster
    // once and retries when the resolved node (addresses or port) changed.
    bool acquire_storage_connection(uint16_t node_target_id, uint16_t request_target_id,
                                    std::string& host, uint16_t& port,
                                    std::unique_ptr<transport::Connection>& conn,
                                    std::string& error);
    std::pair<uint32_t, uint8_t> cluster_root() const;
    // All IPv4 addresses advertised by a node, with the ones in the local /24 of the
    // mgmtd connection first, so a multi-homed server that lists its management NIC
    // first does not black-hole all data traffic. The fallback host is tried last.
    std::vector<std::string> node_addresses(const protocol::Node& node,
                                            const std::string& fallback) const;
    bool acquire_node_connection(const protocol::Node& node, uint16_t port,
                                 const std::string& scope,
                                 std::unique_ptr<transport::Connection>& conn,
                                 std::string& error, std::string* host_used = nullptr);

    // Sends one management request to mgmtd over a pooled connection.
    bool mgmtd_transact(uint16_t type, const protocol::Writer& body, uint16_t expected_type,
                        const char* op, protocol::Header& header,
                        std::vector<uint8_t>& response, std::string& error);
    // Sends one metadata request and verifies the response opcode.
    bool meta_transact(uint16_t type, const protocol::Writer& body, uint16_t expected_type,
                       const char* op, uint32_t user_id, protocol::Header& header,
                       std::vector<uint8_t>& response, std::string& error,
                       uint16_t feature_flags = 0);
    static bool valid_entry_name(std::string_view name);

    bool fail(std::string& error, Error code, std::string message);

    static thread_local Error last_error_;
    ClientIdentity identity_;
    static thread_local bool thread_identity_set_;
    static thread_local ClientIdentity thread_identity_;
    const ClientIdentity& active_identity() const;
    uint32_t retry_count_ = 2;
    uint32_t timeout_ms_ = 5000;
    std::string mgmtd_host_;
    uint16_t mgmtd_port_ = 8008;
    // Local IPv4 used to reach mgmtd (host byte order), hint for node NIC ordering.
    std::atomic<uint32_t> local_ipv4_hint_{0};
    std::atomic<uint32_t> client_num_id_{1000};
    uint64_t auth_hash_ = 0;  // BEEGFS_AUTH_FILE; 0 = server auth disabled/unconfigured
    std::atomic<bool> registered_{false};
    std::string node_alias_;
    protocol::NicEntry nic_;
    std::thread heartbeat_thread_;
    std::mutex heartbeat_mutex_;
    std::condition_variable heartbeat_cv_;
    bool heartbeat_stop_ = false;
    std::atomic<bool> heartbeat_ok_{false};
    uint32_t heartbeat_seq_ = 0;
    std::atomic<bool> invalidation_enabled_{false};
    InvalidationCallback invalidation_callback_;
    // Guards watcher_thread_, invalidation_callback_ and watcher_disabled_. The loop copies
    // the callback under this mutex and invokes the copy outside it.
    std::thread watcher_thread_;
    std::mutex watcher_mutex_;
    bool watcher_disabled_ = false;
    // Serializes whole start/stop sequences (handshake + thread replace/join), so two
    // re-registrations or an unmount cannot join/assign the same std::thread at once.
    std::mutex watcher_lifecycle_mutex_;
    void stop_invalidation_locked();
    std::condition_variable watcher_cv_;
    std::atomic<bool> watcher_stop_{false};
    std::shared_ptr<RangeLockState> range_lock_state_;
    std::mutex range_lock_mutex_;
    std::mutex buddy_mutex_;
    std::map<uint16_t, protocol::BuddyGroup> storage_buddy_groups_;
    bool buddy_groups_loaded_ = false;
    // Guards cluster_ and root_; refresh_cluster replaces both while other threads read.
    mutable std::shared_mutex cluster_mutex_;
    std::mutex refresh_mutex_;
    std::chrono::steady_clock::time_point last_refresh_{};
    ClusterInfo cluster_;
    protocol::EntryInfo root_;
    transport::ConnectionFactory connection_factory_;
    std::unique_ptr<transport::Connection> mgmtd_;

    struct PooledConnection {
        std::unique_ptr<transport::Connection> connection;
        std::chrono::steady_clock::time_point idle_since;
    };
    struct EndpointPool {
        std::vector<PooledConnection> idle;
    };
    std::mutex pool_mutex_;
    std::map<std::string, EndpointPool> pools_;

    // file handle + target pairs whose storage session exists. SESSION_CHECK is only set
    // after the first successful storage I/O, otherwise storage marks a new session dirty.
    bool storage_session_established(std::string_view handle, uint16_t target) const;
    void mark_storage_session(std::string_view handle, uint16_t target);
    void forget_storage_sessions(std::string_view handle);
    void forget_storage_session(std::string_view handle, uint16_t target);
    // Dirty/lost tracking is keyed by OpenFileResp::tracking_id (entry ID), not file handle,
    // so it survives recovery reopening the file with a new handle.
    static std::string tracking_key(const protocol::OpenFileResp& open);
    bool storage_session_dirty(std::string_view tracking, uint16_t target) const;
    bool storage_session_lost(std::string_view tracking, uint16_t target) const;
    void mark_storage_dirty(std::string_view tracking, uint16_t target);
    void mark_storage_lost(std::string_view tracking, uint16_t target);
    uint64_t storage_dirty_generation(std::string_view tracking, uint16_t target) const;
    // Clears the dirty mark only if no write landed since the flush snapshotted it.
    void clear_storage_dirty(std::string_view tracking, uint16_t target,
                             uint64_t expected_generation);
    void forget_tracking(std::string_view tracking);
    void forget_tracking_locked(std::string_view tracking);
    mutable std::mutex address_mutex_;
    std::unordered_map<std::string, std::string> preferred_hosts_;
    mutable std::mutex sessions_mutex_;
    std::unordered_set<std::string> storage_sessions_;
    std::deque<std::string> storage_session_order_;  // oldest-first eviction
    std::unordered_set<std::string> dirty_sessions_;  // tracking#target written, not fsynced
    std::unordered_set<std::string> lost_sessions_;   // tracking#target data lost (fail closed)
    // Open data sessions per file: tracking ends only when the last handle closes.
    std::unordered_map<std::string, int> tracking_refs_;
    // Bumped on every write so a concurrent flush cannot clear a newer dirty mark.
    std::unordered_map<std::string, uint64_t> dirty_generations_;
};

}  // namespace beegfs::client
