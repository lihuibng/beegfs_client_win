#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <bcrypt.h>

#include "beegfs/client/client.h"
#include "beegfs/transport/udp.h"

#include <chrono>
#include <fstream>
#include <cstdlib>
#include <semaphore>

#include "beegfs/storage/stripe.h"
#include "beegfs/transport/tcp_connection.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <span>
#include <thread>
#include <utility>

namespace beegfs::client {

// Meta sends blocking-lock grants as UDP LockGranted datagrams to the client's registered
// notification port (8004). The listener records the lockAckID and acknowledges to the sender.
struct RangeLockState {
    std::mutex mutex;
    std::condition_variable cv;
    std::unordered_set<std::string> pending;  // requests waiting for a grant
    std::unordered_set<std::string> granted;
    std::atomic<bool> stop{false};
    SOCKET socket = INVALID_SOCKET;
    std::thread thread;
};

thread_local Error Client::last_error_{Error::Ok};
thread_local bool Client::thread_identity_set_ = false;
thread_local ClientIdentity Client::thread_identity_{};

void Client::set_thread_identity(const ClientIdentity& identity) {
    thread_identity_ = identity;
    thread_identity_set_ = true;
}

void Client::clear_thread_identity() { thread_identity_set_ = false; }

const ClientIdentity& Client::active_identity() const {
    return thread_identity_set_ ? thread_identity_ : identity_;
}

namespace {

constexpr uint32_t kClientId = 1000;
constexpr size_t kMaxReadChunk = 8u * 1024u * 1024u;
constexpr size_t kMaxMessageBody = 1u * 1024u * 1024u;  // NETMSG_MAX_MSG_SIZE
constexpr uint16_t kLockNotificationPort = 8004;         // advertised in RegisterNode

bool ensure_winsock(std::string& error) {
    static std::once_flag once;
    static int result = 0;
    std::call_once(once, [] {
        WSADATA data;
        result = WSAStartup(MAKEWORD(2, 2), &data);
    });
    if (result != 0) {
        error = "WSAStartup failed: " + std::to_string(result);
        return false;
    }
    return true;
}

void range_lock_listen(const std::shared_ptr<RangeLockState>& state) {
    std::vector<uint8_t> buffer(65536);
    while (!state->stop.load()) {
        fd_set read_set;
        FD_ZERO(&read_set);
        FD_SET(state->socket, &read_set);
        timeval timeout{0, 200000};
        if (select(0, &read_set, nullptr, nullptr, &timeout) <= 0) continue;
        sockaddr_storage from{};
        int from_len = sizeof from;
        const int received =
            recvfrom(state->socket, reinterpret_cast<char*>(buffer.data()),
                     static_cast<int>(buffer.size()), 0, reinterpret_cast<sockaddr*>(&from),
                     &from_len);
        if (received <= 0) continue;
        protocol::Reader reader(buffer.data(), static_cast<size_t>(received));
        protocol::Header header;
        if (!protocol::read_header(reader, header)) continue;
        if (header.type != protocol::msg_id::LockGranted) continue;
        protocol::LockGranted granted;
        if (!protocol::parse_lock_granted(reader, granted)) continue;
        {
            std::lock_guard lock(state->mutex);
            // Ignore grants nobody is waiting for (late, stale or forged), so the set
            // cannot grow without a consumer.
            if (state->pending.count(granted.lock_ack_id) != 0) {
                state->granted.insert(granted.lock_ack_id);
            }
        }
        state->cv.notify_all();
        protocol::Writer ack_body;
        protocol::write_ack(ack_body, granted.ack_id);
        auto ack = protocol::make_message(protocol::msg_id::Ack, ack_body);
        sendto(state->socket, reinterpret_cast<const char*>(ack.data()),
               static_cast<int>(ack.size()), 0, reinterpret_cast<const sockaddr*>(&from),
               from_len);
    }
}

std::string ipv4_string(uint32_t value) {
    // NicEntry.ipv4 is host byte order (0x7F000001 is 127.0.0.1).
    in_addr address{};
    address.s_addr = htonl(value);
    char text[INET_ADDRSTRLEN] = {};
    return InetNtopA(AF_INET, &address, text, INET_ADDRSTRLEN) ? std::string(text)
                                                               : std::string();
}

// Meta and storage node IDs are separate spaces, so the cache key includes the node type.
std::string address_key(const protocol::Node& node) {
    return std::to_string(node.node_type) + ":" + std::to_string(node.id);
}

}  // namespace

void Client::remember_host(const std::string& key, const std::string& host) {
    std::lock_guard lock(address_mutex_);
    preferred_hosts_[key] = host;
}

std::vector<std::string> Client::node_addresses(const protocol::Node& node,
                                                const std::string& fallback) const {
    const uint32_t hint = local_ipv4_hint_.load();
    std::vector<std::string> same_subnet;
    std::vector<std::string> other;
    std::vector<std::string> seen;
    for (const auto& nic : node.nics) {
        if (nic.protocol != 4) continue;
        std::string text = ipv4_string(nic.ipv4);
        if (text.empty() || std::find(seen.begin(), seen.end(), text) != seen.end()) continue;
        seen.push_back(text);
        // Best guess without a netmask: a /24 shared with the address that reaches mgmtd.
        if (hint != 0 && ((nic.ipv4 ^ hint) & 0xFFFFFF00u) == 0) {
            same_subnet.push_back(std::move(text));
        } else {
            other.push_back(std::move(text));
        }
    }
    // The fallback is only for nodes that advertise no NIC at all; adding it next to a
    // real NIC would make every retry try the (possibly data-less) mgmtd host.
    if (same_subnet.empty() && other.empty() && !fallback.empty()) other.push_back(fallback);
    same_subnet.insert(same_subnet.end(), other.begin(), other.end());
    // An address that already accepted a connection goes first; a dead NIC then costs
    // nothing on the next request instead of a connect timeout every time.
    std::string preferred;
    {
        std::lock_guard lock(address_mutex_);
        const auto it = preferred_hosts_.find(address_key(node));
        if (it != preferred_hosts_.end()) preferred = it->second;
    }
    if (!preferred.empty()) {
        const auto it = std::find(same_subnet.begin(), same_subnet.end(), preferred);
        if (it != same_subnet.end()) std::rotate(same_subnet.begin(), it, it + 1);
    }
    return same_subnet;
}

bool Client::acquire_node_connection(const protocol::Node& node, uint16_t port,
                                     const std::string& scope,
                                     std::unique_ptr<transport::Connection>& conn,
                                     std::string& error, std::string* host_used) {
    std::string last_error = "no reachable address";
    for (const std::string& host : node_addresses(node, mgmtd_host_)) {
        std::string attempt_error;
        if (acquire_connection(host, port, scope, conn, attempt_error)) {
            remember_host(address_key(node), host);
            if (host_used) *host_used = host;
            error.clear();
            return true;
        }
        last_error = attempt_error.empty() ? ("connect to " + host + " failed") : attempt_error;
    }
    return fail(error, Error::ConnectionFailed, last_error);
}

namespace {

std::string type_error(const char* what, uint16_t actual) {
    return std::string(what) + ": unexpected response type " + std::to_string(actual);
}

// Unguessable lock ack ID: the meta echoes it in a UDP LockGranted, and a predictable
// sequence let any host on the network forge a grant.
std::string random_ack_id(const char* prefix) {
    uint8_t bytes[16] = {};
    if (BCryptGenRandom(nullptr, bytes, sizeof bytes, BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) {
        return {};  // fail the lock instead of using a guessable ID
    }
    static constexpr char hex[] = "0123456789abcdef";
    std::string id(prefix);
    for (const uint8_t byte : bytes) {
        id.push_back(hex[byte >> 4]);
        id.push_back(hex[byte & 0x0f]);
    }
    return id;
}

// Parallel segment workers per read/write call (default 8); env override 1..32.
size_t parallel_workers(size_t available, const char* env_name, size_t fallback) {
    size_t limit = fallback;
    if (const char* env = std::getenv(env_name)) {
        const int value = std::atoi(env);
        if (value > 0 && value <= 32) limit = static_cast<size_t>(value);
    }
    return std::min(available, limit);
}

// Process-wide cap on segment threads. Calls that cannot reserve slots use the sequential
// path instead of spawning threads that would only block on the storage semaphore.
constexpr int kMaxSegmentThreads = 32;
std::atomic<int>& segment_thread_count() {
    static std::atomic<int> count{0};
    return count;
}

bool reserve_segment_threads(size_t count) {
    auto& active = segment_thread_count();
    const int add = static_cast<int>(count);
    int current = active.load();
    while (current + add <= kMaxSegmentThreads) {
        if (active.compare_exchange_weak(current, current + add)) return true;
    }
    return false;
}

struct SegmentThreadReservation {
    size_t count;
    ~SegmentThreadReservation() {
        segment_thread_count().fetch_sub(static_cast<int>(count));
    }
};

// Worker threads start with an empty thread-local identity; storage writes must carry the
// caller's BeeGFS uid/gid (quota and ownership attribution), so each worker sets it again.
// Saves and restores the thread's BeeGFS identity. Worker threads start without one, but
// the fallback path runs the worker on the caller's thread, whose identity (set by the
// adapter's IdentityScope) must survive.
struct ThreadIdentityRestore {
    Client& client;
    bool had = false;
    ClientIdentity previous{};
    explicit ThreadIdentityRestore(Client& target) : client(target) {
        had = client.has_thread_identity();
        if (had) previous = client.current_identity();
    }
    ~ThreadIdentityRestore() {
        if (had) {
            client.set_thread_identity(previous);
        } else {
            Client::clear_thread_identity();
        }
    }
};

// Runs worker(index) over [0, count) on parallel_workers(count, env_name, 8) threads.
// Returns false when slots cannot be reserved; the caller then uses its sequential path.
template <typename Fn>
bool run_segment_workers(size_t count, const char* env_name, Fn&& worker) {
    const size_t workers = parallel_workers(count, env_name, 8);
    if (workers < 2 || !reserve_segment_threads(workers)) return false;
    SegmentThreadReservation reservation{workers};
    std::atomic<size_t> next{0};
    std::vector<std::thread> threads;
    threads.reserve(workers);
    for (size_t w = 0; w < workers; ++w) {
        try {
            threads.emplace_back([&] {
                for (;;) {
                    const size_t index = next.fetch_add(1);
                    if (index >= count) return;
                    worker(index);
                }
            });
        } catch (const std::exception&) {
            break;  // finish the remaining segments on this thread
        }
    }
    for (size_t index = next.fetch_add(1); index < count; index = next.fetch_add(1)) {
        worker(index);
    }
    for (auto& thread : threads) thread.join();
    return true;
}

// Linux client retries COMMUNICATION and AGAIN results; see docs/TEST_PLAN.md.
bool retryable(Error error) {
    return error == Error::Communication || error == Error::Again ||
           error == Error::ConnectionFailed;
}

}  // namespace

Client::~Client() {
    // Join the heartbeat first: it may rebind the watcher during re-registration. Stopping
    // invalidation first would let that rebind create a watcher after shutdown.
    stop_heartbeat();
    stop_invalidation();
    unregister_client();
    if (range_lock_state_) {
        range_lock_state_->stop.store(true);
        if (range_lock_state_->thread.joinable()) range_lock_state_->thread.join();
        closesocket(range_lock_state_->socket);
    }
}

Client::Client(transport::ConnectionFactory factory) : connection_factory_(std::move(factory)) {
    if (!connection_factory_) {
        connection_factory_ = [](const std::string&, uint16_t)
            -> std::unique_ptr<transport::Connection> {
            return std::make_unique<transport::TcpConnection>();
        };
    }
}

bool Client::fail(std::string& error, Error code, std::string message) {
    last_error_ = code;
    error = std::move(message);
    return false;
}

bool Client::connect(const std::string& mgmtd_host, uint16_t mgmtd_port, uint32_t timeout_ms,
                     std::string& error) {
    last_error_ = Error::Ok;
    stop_invalidation();
    stop_heartbeat();
    unregister_client();
    registered_ = false;
    client_num_id_ = kClientId;
    timeout_ms_ = timeout_ms;
    mgmtd_host_ = mgmtd_host;
    mgmtd_port_ = mgmtd_port;
    mgmtd_.reset();
    {
        std::lock_guard lock(pool_mutex_);
        pools_.clear();
    }
    {
        std::lock_guard lock(sessions_mutex_);
        storage_sessions_.clear();
        storage_session_order_.clear();
        dirty_sessions_.clear();
        lost_sessions_.clear();
    }
    {
        std::unique_lock lock(cluster_mutex_);
        cluster_ = ClusterInfo{};
        root_ = protocol::EntryInfo{};
    }
    {
        std::lock_guard lock(refresh_mutex_);
        last_refresh_ = std::chrono::steady_clock::time_point{};
    }
    {
        // A new connection may target a different cluster or a changed topology.
        std::lock_guard lock(buddy_mutex_);
        storage_buddy_groups_.clear();
        buddy_groups_loaded_ = false;
    }

    if (!load_auth_hash(error)) return fail(error, Error::PermissionDenied, error);
    mgmtd_ = connection_factory_(mgmtd_host, mgmtd_port);
    if (!mgmtd_) {
        return fail(error, Error::ConnectionFailed, "connection factory returned null");
    }
    if (!mgmtd_->connect(mgmtd_host, mgmtd_port, timeout_ms, error) ||
        !authenticate_connection(*mgmtd_, error)) {
        last_error_ = Error::ConnectionFailed;
        return false;
    }

    protocol::Header header;
    std::vector<uint8_t> response;

    protocol::Writer meta_body;
    protocol::write_get_nodes(meta_body, static_cast<uint32_t>(protocol::NodeType::Meta));
    auto meta_req = protocol::make_message(protocol::msg_id::GetNodes, meta_body);
    if (!mgmtd_->transact(meta_req, header, response, error)) {
        last_error_ = Error::ConnectionFailed;
        return false;
    }
    if (header.type != protocol::msg_id::GetNodesResp) {
        return fail(error, Error::ProtocolError, type_error("GetNodes(meta)", header.type));
    }
    protocol::Reader meta_reader(response);
    protocol::GetNodesResp meta;
    if (!protocol::parse_get_nodes_resp(meta_reader, meta)) {
        return fail(error, Error::ProtocolError, "GetNodes(meta) parse failed");
    }
    ClusterInfo fresh;
    fresh.meta_nodes = std::move(meta.nodes);
    fresh.root_num_id = meta.root_num_id;
    fresh.root_is_mirrored = meta.root_is_mirrored;

    protocol::Writer storage_body;
    protocol::write_get_nodes(storage_body, static_cast<uint32_t>(protocol::NodeType::Storage));
    auto storage_req = protocol::make_message(protocol::msg_id::GetNodes, storage_body);
    if (!mgmtd_->transact(storage_req, header, response, error)) {
        last_error_ = Error::ConnectionFailed;
        return false;
    }
    if (header.type != protocol::msg_id::GetNodesResp) {
        return fail(error, Error::ProtocolError, type_error("GetNodes(storage)", header.type));
    }
    protocol::Reader storage_reader(response);
    protocol::GetNodesResp storage;
    if (!protocol::parse_get_nodes_resp(storage_reader, storage)) {
        return fail(error, Error::ProtocolError, "GetNodes(storage) parse failed");
    }
    fresh.storage_nodes = std::move(storage.nodes);

    protocol::Writer mapping_body;
    auto mapping_req = protocol::make_message(protocol::msg_id::GetTargetMappings, mapping_body);
    if (!mgmtd_->transact(mapping_req, header, response, error)) {
        last_error_ = Error::ConnectionFailed;
        return false;
    }
    if (header.type != protocol::msg_id::GetTargetMappingsResp) {
        return fail(error, Error::ProtocolError, type_error("GetTargetMappings", header.type));
    }
    protocol::Reader mapping_reader(response);
    if (!protocol::parse_target_mappings_resp(mapping_reader, fresh.target_mappings)) {
        return fail(error, Error::ProtocolError, "GetTargetMappings parse failed");
    }

    if (fresh.meta_nodes.empty()) {
        return fail(error, Error::UnknownNode, "management returned no metadata nodes");
    }

    {
        std::unique_lock lock(cluster_mutex_);
        cluster_ = std::move(fresh);
        root_ = protocol::EntryInfo{};
        root_.owner_node = cluster_.root_num_id;
        root_.entry_id = "root";
        root_.entry_type = 1;  // DIRECTORY
    }

    // Register as a BeeGFS client node so meta keeps our sessions alive (it drops
    // sessions of unknown client IDs). A server without registration support just
    // leaves us on the legacy fixed ID; the mount still works for short sessions.
    std::string registration_error;
    // Diagnostics/legacy escape hatch: BEEGFS_NO_REGISTER=1 keeps the old fixed ID.
    if (std::getenv("BEEGFS_NO_REGISTER") == nullptr &&
        register_client(registration_error)) {
        if (!start_heartbeat()) {
            return fail(error, Error::ConnectionFailed, "heartbeat thread creation failed");
        }
    }
    if (invalidation_enabled_.load()) start_invalidation();
    return true;
}

ClusterInfo Client::cluster() const {
    std::shared_lock lock(cluster_mutex_);
    return cluster_;
}

protocol::EntryInfo Client::root() const {
    std::shared_lock lock(cluster_mutex_);
    return root_;
}

std::pair<uint32_t, uint8_t> Client::cluster_root() const {
    std::shared_lock lock(cluster_mutex_);
    return {cluster_.root_num_id, cluster_.root_is_mirrored};
}

bool Client::refresh_cluster(std::string& error) {
    std::lock_guard refresh_lock(refresh_mutex_);
    const auto now = std::chrono::steady_clock::now();
    constexpr auto kRefreshInterval = std::chrono::seconds(5);
    if (last_refresh_ != std::chrono::steady_clock::time_point{} &&
        now - last_refresh_ < kRefreshInterval) {
        return true;  // a recent attempt is still fresh; callers re-read the mapping
    }
    last_refresh_ = now;
    const Error saved = last_error_;
    auto done = [&](bool ok) {
        last_error_ = saved;  // the refresh is best effort; keep the caller's error
        return ok;
    };

    ClusterInfo fresh;
    protocol::Header header;
    std::vector<uint8_t> response;

    protocol::Writer meta_body;
    protocol::write_get_nodes(meta_body, static_cast<uint32_t>(protocol::NodeType::Meta));
    if (!mgmtd_transact(protocol::msg_id::GetNodes, meta_body, protocol::msg_id::GetNodesResp,
                        "GetNodes(meta)", header, response, error)) {
        return done(false);
    }
    protocol::Reader meta_reader(response);
    protocol::GetNodesResp meta;
    if (!protocol::parse_get_nodes_resp(meta_reader, meta) || meta.nodes.empty()) {
        error = "refreshed GetNodes(meta) parse failed or returned no nodes";
        return done(false);
    }
    fresh.meta_nodes = std::move(meta.nodes);
    fresh.root_num_id = meta.root_num_id;
    fresh.root_is_mirrored = meta.root_is_mirrored;

    protocol::Writer storage_body;
    protocol::write_get_nodes(storage_body, static_cast<uint32_t>(protocol::NodeType::Storage));
    if (!mgmtd_transact(protocol::msg_id::GetNodes, storage_body,
                        protocol::msg_id::GetNodesResp, "GetNodes(storage)", header, response,
                        error)) {
        return done(false);
    }
    protocol::Reader storage_reader(response);
    protocol::GetNodesResp storage;
    if (!protocol::parse_get_nodes_resp(storage_reader, storage)) {
        error = "refreshed GetNodes(storage) parse failed";
        return done(false);
    }
    fresh.storage_nodes = std::move(storage.nodes);

    protocol::Writer mapping_body;
    if (!mgmtd_transact(protocol::msg_id::GetTargetMappings, mapping_body,
                        protocol::msg_id::GetTargetMappingsResp, "GetTargetMappings", header,
                        response, error)) {
        return done(false);
    }
    protocol::Reader mapping_reader(response);
    if (!protocol::parse_target_mappings_resp(mapping_reader, fresh.target_mappings)) {
        error = "refreshed GetTargetMappings parse failed";
        return done(false);
    }

    {
        std::unique_lock lock(cluster_mutex_);
        cluster_ = std::move(fresh);
        root_.owner_node = cluster_.root_num_id;
        root_.entry_id = "root";
        root_.entry_type = 1;  // DIRECTORY
    }
    {
        // A refreshed topology may also have changed the buddy groups; reload them lazily.
        std::lock_guard lock(buddy_mutex_);
        storage_buddy_groups_.clear();
        buddy_groups_loaded_ = false;
    }
    return done(true);
}

bool Client::load_auth_hash(std::string& error) {
    const char* path = std::getenv("BEEGFS_AUTH_FILE");
    if (!path || !*path) {
        auth_hash_ = 0;
        return true;
    }
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        error = std::string("cannot open auth file: ") + path;
        return false;
    }
    const std::vector<uint8_t> secret((std::istreambuf_iterator<char>(file)),
                                      std::istreambuf_iterator<char>());
    auth_hash_ = protocol::auth_hash_bytes(secret);
    if (auth_hash_ == 0) {
        error = std::string("cannot hash auth file: ") + path;
        return false;
    }
    return true;
}

bool Client::authenticate_connection(transport::Connection& connection, std::string& error) {
    if (auth_hash_ == 0) return true;
    protocol::Writer body;
    protocol::write_authenticate_channel(body, auth_hash_);
    auto message = protocol::make_message(protocol::msg_id::AuthenticateChannel, body);
    if (!connection.send_all(message, error)) {
        last_error_ = Error::ConnectionFailed;
        return false;
    }
    return true;
}

bool Client::handshake_connection(transport::Connection& connection, std::string& error) {
    protocol::Writer body;
    protocol::write_handshake(body, client_num_id_);
    auto message = protocol::make_message(protocol::msg_id::Handshake, body);
    protocol::Header header;
    std::vector<uint8_t> response;
    if (!connection.transact(message, header, response, error)) return false;
    if (header.type != protocol::msg_id::HandshakeResp) {
        error = type_error("Handshake", header.type);
        return false;
    }
    protocol::Reader reader(response);
    int32_t result = 1;
    if (!protocol::parse_handshake_resp(reader, result)) {
        error = "HandshakeResp parse failed";
        return false;
    }
    if (result != 0) {
        error = "meta refused invalidation handshake: " +
                std::string(to_string(from_fhgfs_ops_err(result)));
        return false;
    }
    return true;
}

bool Client::enable_invalidation(InvalidationCallback callback) {
    {
        std::lock_guard lock(watcher_mutex_);
        invalidation_callback_ = std::move(callback);
        watcher_disabled_ = false;
    }
    if (meta_endpoints().empty()) return false;
    return start_invalidation();
}

void Client::disable_invalidation() {
    {
        std::lock_guard lock(watcher_mutex_);
        watcher_disabled_ = true;
    }
    stop_invalidation();
    std::lock_guard lock(watcher_mutex_);
    invalidation_callback_ = nullptr;
}

bool Client::start_invalidation() {
    std::lock_guard lifecycle(watcher_lifecycle_mutex_);
    stop_invalidation_locked();
    const auto endpoints = meta_endpoints();
    if (endpoints.empty()) return false;
    // Registration is asynchronous on the meta side; retry the initial handshake briefly.
    // Try every discovered meta address, not just the first: one dead NIC or node must not
    // leave push invalidation off for the life of the mount.
    bool started = false;
    for (int attempt = 0; attempt < 3 && !started; ++attempt) {
        for (const auto& endpoint : endpoints) {
            std::string ignored;
            auto probe = connection_factory_(endpoint.host, endpoint.port);
            if (probe &&
                probe->connect(endpoint.host, endpoint.port, timeout_ms_, ignored) &&
                authenticate_connection(*probe, ignored) &&
                handshake_connection(*probe, ignored)) {
                probe->close();
                remember_host(endpoint.key, endpoint.host);
                started = true;
                break;
            }
        }
        if (!started && attempt < 2) {
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
        }
    }
    if (!started) {
        invalidation_enabled_.store(false);
        return false;
    }
    {
        std::lock_guard lock(watcher_mutex_);
        // disable_invalidation may have run while the handshake was in flight; starting a
        // watcher after that would race the join and could outlive the owner.
        if (watcher_disabled_) {
            invalidation_enabled_.store(false);
            return false;
        }
        invalidation_enabled_.store(true);
        watcher_stop_ = false;
        try {
            watcher_thread_ = std::thread([this] { watcher_loop(); });
        } catch (const std::exception&) {
            invalidation_enabled_.store(false);
            return false;  // run without pushes; the coherence poll covers mapped readers
        }
    }
    return true;
}

void Client::stop_invalidation() {
    std::lock_guard lifecycle(watcher_lifecycle_mutex_);
    stop_invalidation_locked();
}

void Client::stop_invalidation_locked() {
    std::thread worker;
    {
        std::lock_guard lock(watcher_mutex_);
        watcher_stop_ = true;
        worker = std::move(watcher_thread_);
    }
    watcher_cv_.notify_all();
    if (worker.joinable()) worker.join();
    invalidation_enabled_.store(false);
}

void Client::watcher_loop() {
    auto endpoints = meta_endpoints();
    if (endpoints.empty()) return;
    size_t endpoint_index = 0;
    std::string error;
    uint32_t read_pos = 0;
    bool resync = true;
    auto pause = [this](std::chrono::milliseconds delay) {
        std::unique_lock lock(watcher_mutex_);
        watcher_cv_.wait_for(lock, delay, [this] { return watcher_stop_.load(); });
        return !watcher_stop_.load();
    };
    // Copy the callback under the mutex so disable_invalidation can clear it without a
    // data race; an in-flight invocation keeps its own copy alive.
    auto notify = [this](const std::string& entry_id) {
        InvalidationCallback callback;
        {
            std::lock_guard lock(watcher_mutex_);
            callback = invalidation_callback_;
        }
        if (callback) callback(entry_id);
    };
    // After a full pass over the known metas fails, re-download the node list: a meta node
    // whose address changed would otherwise be unreachable for the mount's lifetime.
    auto refresh_endpoints = [&] {
        std::string refresh_error;
        if (refresh_cluster(refresh_error)) {
            auto fresh = meta_endpoints();
            if (!fresh.empty()) endpoints = std::move(fresh);
        }
        endpoint_index = 0;
        return !endpoints.empty();
    };
    auto reconnect_delay = std::chrono::seconds(1);
    while (!watcher_stop_.load()) {
        const std::string host = endpoints[endpoint_index].host;
        const uint16_t port = endpoints[endpoint_index].port;
        auto connection = connection_factory_(host, port);
        if (!connection || !connection->connect(host, port, timeout_ms_, error) ||
            !authenticate_connection(*connection, error) ||
            !handshake_connection(*connection, error)) {
            endpoint_index = (endpoint_index + 1) % endpoints.size();  // try another meta
            if (endpoint_index == 0 && !refresh_endpoints()) return;
            if (!pause(reconnect_delay)) return;
            continue;
        }
        remember_host(endpoints[endpoint_index].key, host);
        reconnect_delay = std::chrono::seconds(1);
        while (!watcher_stop_.load()) {
            protocol::Writer body;
            protocol::write_read_invalidations(body, read_pos, resync);
            auto message = protocol::make_message(protocol::msg_id::ReadInvalidations, body);
            protocol::Header header;
            std::vector<uint8_t> response;
            if (!connection->transact(message, header, response, error)) break;
            if (header.type != protocol::msg_id::ReadInvalidationsResp) break;
            protocol::Reader reader(response);
            protocol::InvalidationBatch batch;
            if (!protocol::parse_read_invalidations_resp(reader, batch)) break;
            if (batch.error_flags &
                (protocol::kInvalidationDisabled | protocol::kInvalidationUnavailable)) {
                // The meta cannot serve invalidations right now: drop every cache and
                // reconnect instead of disabling the watcher for the mount's lifetime.
                notify("");
                reconnect_delay =
                    (batch.error_flags & protocol::kInvalidationDisabled)
                        ? std::chrono::seconds(10)
                        : std::chrono::seconds(3);
                break;
            }
            if (batch.error_flags & (protocol::kInvalidationInvalidReadPos |
                                     protocol::kInvalidationQueueOverflow |
                                     protocol::kInvalidationResyncNeeded)) {
                // Entries may have been missed: invalidate all caches, like InvalReader.
                notify("");
                read_pos = 0;
                resync = true;
            } else {
                read_pos = batch.end_pos;
                resync = false;
            }
            for (const auto& entry_id : batch.entry_ids) {
                notify(entry_id);
            }
        }
        endpoint_index = (endpoint_index + 1) % endpoints.size();
        if (endpoint_index == 0 && !refresh_endpoints()) return;
        // Use the delay chosen above: "disabled"/"unavailable" set 10 s/3 s so a meta in
        // that state is not polled every second with a full cache purge each time.
        if (!pause(reconnect_delay)) return;
    }
}

bool Client::register_exchange(transport::Connection& connection, uint32_t requested_id,
                               protocol::RegisterNodeResp& info, std::string& error) {
    // Recompute the advertised NIC from this connection: after a route/NIC change, the
    // address captured at first registration would send lock grants to the wrong host.
    const uint32_t local_ip = connection.local_ipv4();
    if (local_ip != 0) local_ipv4_hint_.store(local_ip);
    nic_.ipv4 = local_ip != 0 ? local_ip : (nic_.ipv4 != 0 ? nic_.ipv4 : 0x7F000001u);
    if (nic_.name.empty()) nic_.name = "win0";
    if (node_alias_.empty()) {
        const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
        node_alias_ = "winclient-" +
                      std::to_string(static_cast<unsigned long long>(now) & 0xFFFFFFull);
    }

    const auto root = cluster_root();
    protocol::Writer body;
    protocol::write_register_node(body, node_alias_, nic_, requested_id, root.first,
                                  root.second != 0);
    auto message = protocol::make_message(protocol::msg_id::RegisterNode, body);
    protocol::Header header;
    std::vector<uint8_t> response;
    if (!connection.transact(message, header, response, error)) return false;
    if (header.type != protocol::msg_id::RegisterNodeResp) {
        error = type_error("RegisterNode", header.type);
        return false;
    }
    protocol::Reader reader(response);
    if (!protocol::parse_register_node_resp(reader, info)) {
        error = "RegisterNodeResp parse failed";
        return false;
    }
    if (info.node_num_id == 0) {
        error = "mgmtd rejected client registration";
        return false;
    }
    return true;
}

bool Client::register_client(std::string& error) {
    if (!mgmtd_ || !mgmtd_->connected()) {
        error = "management connection is not open";
        return false;
    }
    protocol::RegisterNodeResp info;
    if (!register_exchange(*mgmtd_, 0, info, error)) return false;
    client_num_id_.store(info.node_num_id);
    registered_.store(true);
    heartbeat_ok_.store(send_heartbeat_once());
    error.clear();
    return true;
}

bool Client::send_heartbeat_once() {
    static std::atomic<int> test_failures = [] {
        const char* env = std::getenv("BEEGFS_TEST_HEARTBEAT_FAIL_COUNT");
        return env ? std::atoi(env) : 0;
    }();
    if (test_failures.load() > 0) {
        test_failures.fetch_sub(1);
        return false;
    }
    std::string ack_id = "winhb-" + std::to_string(++heartbeat_seq_);
    const auto root = cluster_root();
    protocol::Writer body;
    protocol::write_heartbeat(body, node_alias_, ack_id, nic_, client_num_id_, root.first,
                              root.second != 0);
    auto message = protocol::make_message(protocol::msg_id::Heartbeat, body);
    std::vector<uint8_t> reply;
    std::string ignored;
    if (!transport::send_udp_recv(mgmtd_host_, mgmtd_port_, message, reply, 1000, ignored)) {
        return false;
    }
    protocol::Reader reader(reply);
    protocol::Header header;
    return protocol::read_header(reader, header) && header.type == protocol::msg_id::Ack;
}

void Client::unregister_client() {
    if (!registered_) return;
    registered_ = false;
    protocol::Writer body;
    protocol::write_remove_node(body, client_num_id_, "");
    auto message = protocol::make_message(protocol::msg_id::RemoveNode, body);
    std::string ignored;
    protocol::Header header;
    std::vector<uint8_t> response;
    // Prefer the original connection, but mgmtd closes idle TCP sessions; open a
    // fresh one if needed so a long-running mount still deregisters on exit.
    if (mgmtd_ && mgmtd_->connected() && mgmtd_->transact(message, header, response, ignored)) {
        return;
    }
    auto connection = connection_factory_(mgmtd_host_, mgmtd_port_);
    if (!connection || !connection->connect(mgmtd_host_, mgmtd_port_, timeout_ms_, ignored) ||
        !authenticate_connection(*connection, ignored)) {
        return;
    }
    connection->transact(message, header, response, ignored);
}

bool Client::start_heartbeat() {
    stop_heartbeat();
    {
        std::lock_guard lock(heartbeat_mutex_);
        heartbeat_stop_ = false;
    }
    try {
        heartbeat_thread_ = std::thread([this] { heartbeat_loop(); });
    } catch (const std::exception&) {
        return false;  // the caller refuses the connection instead of running unregistered
    }
    return true;
}

void Client::stop_heartbeat() {
    {
        std::lock_guard lock(heartbeat_mutex_);
        heartbeat_stop_ = true;
    }
    heartbeat_cv_.notify_all();
    if (heartbeat_thread_.joinable()) heartbeat_thread_.join();
}

namespace {
// Test override for the 50 s heartbeat interval; clamped to a sane range.
std::chrono::milliseconds heartbeat_interval() {
    static const int ms = [] {
        const char* env = std::getenv("BEEGFS_HEARTBEAT_MS");
        const int parsed = env ? std::atoi(env) : 50000;
        return (parsed >= 10 && parsed <= 600000) ? parsed : 50000;
    }();
    return std::chrono::milliseconds(ms);
}
}  // namespace

bool Client::reregister_client() {
    std::string error;
    auto connection = connection_factory_(mgmtd_host_, mgmtd_port_);
    if (!connection || !connection->connect(mgmtd_host_, mgmtd_port_, timeout_ms_, error) ||
        !authenticate_connection(*connection, error)) {
        std::fprintf(stderr, "client re-registration failed: %s\n", error.c_str());
        return false;
    }
    const uint32_t old_id = client_num_id_.load();
    // Re-register the existing node instead of taking a new ID. Meta open handles, storage
    // sessions, locks and the invalidation watcher all reference this ID; requesting it
    // keeps them valid across an mgmtd restart.
    protocol::RegisterNodeResp info;
    if (!register_exchange(*connection, old_id, info, error)) {
        std::fprintf(stderr, "client re-registration failed: %s\n", error.c_str());
        return false;
    }
    const uint32_t new_id = info.node_num_id;
    // Storage sessions are deliberately NOT cleared. If mgmtd still assigned a different
    // ID, the next I/O carries SESSION_CHECK and is rejected, so the filesystem reopens the
    // handle instead of a flush silently reporting success without an fsync.
    client_num_id_.store(new_id);
    registered_.store(true);
    if (new_id != old_id) {
        protocol::Writer remove;
        protocol::write_remove_node(remove, old_id, "");
        auto remove_message = protocol::make_message(protocol::msg_id::RemoveNode, remove);
        protocol::Header remove_header;
        std::vector<uint8_t> remove_response;
        connection->transact(remove_message, remove_header, remove_response, error);
    }
    mgmtd_ = std::move(connection);
    heartbeat_ok_.store(send_heartbeat_once());
    std::fprintf(stderr, "client re-registered: %u -> %u\n", old_id, new_id);
    if (new_id != old_id && invalidation_enabled_.load()) {
        // The watcher handshake is bound to the client ID; rebind it under the new one.
        start_invalidation();
    }
    return true;
}

void Client::heartbeat_loop() {
    std::unique_lock lock(heartbeat_mutex_);
    int failures = 0;
    while (!heartbeat_stop_) {
        if (heartbeat_cv_.wait_for(lock, heartbeat_interval(),
                                   [this] { return heartbeat_stop_; })) {
            break;
        }
        lock.unlock();
        const bool ok = send_heartbeat_once();
        heartbeat_ok_.store(ok);
        if (ok) {
            failures = 0;
        } else if (++failures >= 3) {
            failures = 0;
            reregister_client();
        }
        lock.lock();
    }
}

namespace {

constexpr size_t kMaxIdlePerKey = 8;
constexpr size_t kMaxIdleTotal = 64;
constexpr auto kIdleTimeout = std::chrono::seconds(20);

}  // namespace

void Client::reap_idle_connections_locked(std::chrono::steady_clock::time_point now) {
    size_t total = 0;
    for (auto it = pools_.begin(); it != pools_.end();) {
        auto& idle = it->second.idle;
        // Entries are appended on release, so the front is the oldest.
        while (!idle.empty() && now - idle.front().idle_since >= kIdleTimeout) {
            idle.erase(idle.begin());
        }
        if (idle.empty()) {
            it = pools_.erase(it);
            continue;
        }
        total += idle.size();
        ++it;
    }
    while (total > kMaxIdleTotal) {
        auto victim = pools_.end();
        for (auto it = pools_.begin(); it != pools_.end(); ++it) {
            if (it->second.idle.empty()) continue;
            if (victim == pools_.end() ||
                it->second.idle.front().idle_since < victim->second.idle.front().idle_since) {
                victim = it;
            }
        }
        if (victim == pools_.end()) break;
        victim->second.idle.erase(victim->second.idle.begin());
        if (victim->second.idle.empty()) pools_.erase(victim);
        --total;
    }
}

bool Client::acquire_connection(const std::string& host, uint16_t port, const std::string& scope,
                               std::unique_ptr<transport::Connection>& conn,
                               std::string& error) {
    const std::string key = host + ":" + std::to_string(port) + "/" + scope;
    {
        std::lock_guard lock(pool_mutex_);
        reap_idle_connections_locked(std::chrono::steady_clock::now());
        auto it = pools_.find(key);
        if (it != pools_.end() && !it->second.idle.empty()) {
            auto pooled = std::move(it->second.idle.back());
            it->second.idle.pop_back();
            // A server-side idle timeout can close the socket without the local handle
            // noticing; do not hand a long-idle connection to a mutation.
            const auto idle_for = std::chrono::steady_clock::now() - pooled.idle_since;
            if (idle_for < kIdleTimeout && pooled.connection->alive()) {
                conn = std::move(pooled.connection);
            }
        }
    }
    if (conn && conn->connected()) return true;
    conn.reset();

    conn = connection_factory_(host, port);
    if (!conn) {
        return fail(error, Error::ConnectionFailed, "connection factory returned null");
    }
    if (!conn->connect(host, port, timeout_ms_, error) ||
        !authenticate_connection(*conn, error)) {
        conn.reset();
        last_error_ = Error::ConnectionFailed;
        return false;
    }
    return true;
}

void Client::release_connection(const std::string& host, uint16_t port, const std::string& scope,
                                std::unique_ptr<transport::Connection>& conn) {
    if (!conn) return;
    if (!conn->connected()) {
        conn.reset();
        return;
    }
    std::lock_guard lock(pool_mutex_);
    const auto now = std::chrono::steady_clock::now();
    auto& idle = pools_[host + ":" + std::to_string(port) + "/" + scope].idle;
    if (idle.size() < kMaxIdlePerKey) {
        idle.push_back(PooledConnection{std::move(conn), now});
    } else {
        conn.reset();
    }
    reap_idle_connections_locked(now);
}

bool Client::valid_entry_name(std::string_view name) {
    // BeeGFS stores the name as a dentry filename; the backing filesystem's NAME_MAX is
    // 255 bytes. Windows checks 255 WCHARs, so UTF-8 names can exceed it.
    return !name.empty() && name.size() <= 255 && name != "." && name != ".." &&
           name.find('/') == std::string_view::npos &&
           name.find('\0') == std::string_view::npos;
}

namespace {

Error name_error(std::string_view name) {
    return name.size() > 255 ? Error::NameTooLong : Error::InvalidArgument;
}

}  // namespace

namespace {

// Retrying a mutation after a transport failure could apply it twice (the server may have
// committed before the response was lost), so only read-only metadata requests are retried.
bool idempotent_meta_request(uint16_t type) {
    switch (type) {
        case protocol::msg_id::Stat:
        case protocol::msg_id::LookupIntent:
        case protocol::msg_id::ListDirFromOffset:
        case protocol::msg_id::GetFileVersion:
        case protocol::msg_id::GetEntryInfo:
        case protocol::msg_id::ListXAttr:
        case protocol::msg_id::GetXAttr:
            return true;
        default:
            return false;
    }
}

}  // namespace

std::vector<Client::MetaEndpoint> Client::meta_endpoints() const {
    std::vector<protocol::Node> nodes;
    {
        std::shared_lock lock(cluster_mutex_);
        nodes = cluster_.meta_nodes;
    }
    std::vector<MetaEndpoint> endpoints;
    for (const auto& node : nodes) {
        const uint16_t port = static_cast<uint16_t>(node.port != 0 ? node.port : 8005);
        for (const std::string& host : node_addresses(node, mgmtd_host_)) {
            endpoints.push_back({host, port, address_key(node)});
        }
    }
    return endpoints;
}

bool Client::meta_transact(uint16_t type, const protocol::Writer& body, uint16_t expected_type,
                           const char* op, uint32_t user_id, protocol::Header& header,
                           std::vector<uint8_t>& response, std::string& error,
                           uint16_t feature_flags) {
    auto endpoints = meta_endpoints();
    if (endpoints.empty()) {
        return fail(error, Error::UnknownNode, "no metadata node available");
    }

    auto message = protocol::make_message(type, body, feature_flags, 0, 0, user_id);
    const bool idempotent = idempotent_meta_request(type);
    const int max_sends = idempotent ? 2 : 1;
    int handshake_failures = 0;
    int sends = 0;
    size_t start_index = 0;
    bool refreshed = false;
    // Extra rounds are only for connection/handshake failures before anything is sent.
    for (int round = 0; round < max_sends + 2 && sends < max_sends; ++round) {
        bool sent = false;
        for (size_t i = 0; i < endpoints.size(); ++i) {
            const size_t index = (start_index + i) % endpoints.size();
            const std::string& host = endpoints[index].host;
            const uint16_t port = endpoints[index].port;
            std::unique_ptr<transport::Connection> meta;
            if (!acquire_connection(host, port, "meta", meta, error)) {
                error.clear();  // try the next meta node
                continue;
            }
            remember_host(endpoints[index].key, host);
            if (invalidation_enabled_.load() && !meta->handshake_done()) {
                // Watches are only registered by requests on handshaken connections.
                if (handshake_connection(*meta, error)) {
                    meta->set_handshake_done(true);
                } else {
                    // A failed handshake may have left a late or unread reply on this
                    // socket, so never send the real request on it. Fall back to no
                    // invalidation after repeated failures and try the next node.
                    meta.reset();
                    error.clear();
                    if (++handshake_failures >= 2) invalidation_enabled_.store(false);
                    continue;
                }
            }
            ++sends;
            sent = true;
            if (meta->transact(message, header, response, error)) {
                release_connection(host, port, "meta", meta);
                last_error_ = Error::Ok;
                if (header.type == protocol::msg_id::GenericResponse) {
                    protocol::Reader reader(response);
                    const int32_t code = reader.i32();
                    if (code == 0) {  // TRYAGAIN
                        if (idempotent && sends < max_sends) {
                            start_index = (index + 1) % endpoints.size();
                            error.clear();
                            std::this_thread::sleep_for(std::chrono::milliseconds(50));
                            break;  // retry this read-only request on the next round
                        }
                        last_error_ = Error::Again;
                        error = std::string(op) + ": server asked to try again";
                    } else {  // INDIRECTCOMMERR and anything else
                        last_error_ = Error::Communication;
                        error = std::string(op) + ": indirect communication error";
                    }
                    return false;
                }
                if (header.type != expected_type) {
                    return fail(error, Error::ProtocolError, type_error(op, header.type));
                }
                return true;
            }
            // Sent and failed: a mutation must not be re-sent (a lost reply could duplicate
            // it). A read-only request may try another meta node on the next round.
            start_index = (index + 1) % endpoints.size();
            break;
        }
        if (!sent && sends == 0 && !refreshed) {
            // No meta node accepted a connection and nothing was sent, so a changed node
            // address can be picked up safely. One refresh attempt per request.
            refreshed = true;
            std::string refresh_error;
            if (refresh_cluster(refresh_error)) {
                endpoints = meta_endpoints();
                if (endpoints.empty()) {
                    return fail(error, Error::UnknownNode, "no metadata node available");
                }
                start_index = 0;
                error.clear();
                continue;
            }
        }
        if (!sent && sends == 0) error.clear();
        if (!sent && sends >= max_sends) break;
    }
    if (error.empty()) error = std::string(op) + ": no metadata node reachable";
    last_error_ = Error::ConnectionFailed;
    return false;
}

bool Client::mkdir(const protocol::EntryInfo& parent, std::string_view name, int32_t mode,
                   protocol::EntryInfo& out, std::string& error) {
    last_error_ = Error::Ok;
    if (!valid_entry_name(name)) {
        return fail(error, name_error(name), "invalid directory name");
    }

    protocol::MkDirRequest request;
    request.user_id = active_identity().user_id;
    request.group_id = active_identity().group_id;
    request.mode = (mode | protocol::kPosixModeDirectory) & ~active_identity().umask;
    request.umask = active_identity().umask;
    request.parent = parent;
    request.name = std::string(name);

    protocol::Writer body;
    protocol::write_mk_dir(body, request);

    protocol::Header header;
    std::vector<uint8_t> response;
    if (!meta_transact(protocol::msg_id::MkDir, body, protocol::msg_id::MkDirResp, "MkDir",
                       request.user_id, header, response, error)) {
        return false;
    }

    protocol::Reader reader(response);
    int32_t result = 1;
    protocol::EntryInfo entry;
    if (!protocol::parse_entry_resp(reader, result, entry)) {
        return fail(error, Error::ProtocolError, "MkDir parse failed");
    }
    if (result != 0) {
        return fail(error, from_fhgfs_ops_err(result),
                    "mkdir failed: " + std::string(to_string(from_fhgfs_ops_err(result))));
    }
    out = std::move(entry);
    return true;
}

bool Client::create_file(const protocol::EntryInfo& parent, std::string_view name, int32_t mode,
                         protocol::EntryInfo& out, std::string& error) {
    last_error_ = Error::Ok;
    if (!valid_entry_name(name)) {
        return fail(error, name_error(name), "invalid file name");
    }

    protocol::MkFileRequest request;
    request.user_id = active_identity().user_id;
    request.group_id = active_identity().group_id;
    request.mode = (mode | protocol::kPosixModeRegularFile) & ~active_identity().umask;
    request.umask = active_identity().umask;
    request.parent = parent;
    request.name = std::string(name);

    protocol::Writer body;
    protocol::write_mk_file(body, request);

    protocol::Header header;
    std::vector<uint8_t> response;
    if (!meta_transact(protocol::msg_id::MkFile, body, protocol::msg_id::MkFileResp, "MkFile",
                       request.user_id, header, response, error)) {
        return false;
    }

    protocol::Reader reader(response);
    int32_t result = 1;
    protocol::EntryInfo entry;
    if (!protocol::parse_entry_resp(reader, result, entry)) {
        return fail(error, Error::ProtocolError, "MkFile parse failed");
    }
    if (result != 0) {
        return fail(error, from_fhgfs_ops_err(result),
                    "create failed: " + std::string(to_string(from_fhgfs_ops_err(result))));
    }
    out = std::move(entry);
    return true;
}

bool Client::create_file_with_pattern(const protocol::EntryInfo& parent, std::string_view name,
                                      int32_t mode, uint32_t chunk_size,
                                      const std::vector<uint16_t>& target_ids,
                                      protocol::EntryInfo& out, std::string& error,
                                      uint32_t storage_pool_id) {
    last_error_ = Error::Ok;
    if (!valid_entry_name(name)) {
        return fail(error, name_error(name), "invalid file name");
    }
    protocol::MkFileWithPatternRequest request;
    request.user_id = active_identity().user_id;
    request.group_id = active_identity().group_id;
    request.mode = (mode | protocol::kPosixModeRegularFile) & ~active_identity().umask;
    request.umask = active_identity().umask;
    request.parent = parent;
    request.name = std::string(name);
    request.chunk_size = chunk_size;
    request.target_ids = target_ids;
    request.storage_pool_id = storage_pool_id;

    protocol::Writer body;
    protocol::write_mk_file_with_pattern(body, request);
    protocol::Header header;
    std::vector<uint8_t> response;
    if (!meta_transact(protocol::msg_id::MkFileWithPattern, body,
                       protocol::msg_id::MkFileWithPatternResp, "MkFileWithPattern",
                       request.user_id, header, response, error)) {
        return false;
    }
    protocol::Reader reader(response);
    int32_t result = 1;
    protocol::EntryInfo entry;
    if (!protocol::parse_entry_resp(reader, result, entry)) {
        return fail(error, Error::ProtocolError, "MkFileWithPattern parse failed");
    }
    if (result != 0) {
        return fail(error, from_fhgfs_ops_err(result),
                    "create failed: " + std::string(to_string(from_fhgfs_ops_err(result))));
    }
    out = std::move(entry);
    return true;
}

bool Client::create_symlink(const protocol::EntryInfo& parent, std::string_view name,
                            std::string_view target, protocol::EntryInfo& out,
                            std::string& error) {
    last_error_ = Error::Ok;
    if (!valid_entry_name(name)) {
        return fail(error, name_error(name), "invalid symlink name");
    }

    protocol::MkFileRequest request;
    request.user_id = active_identity().user_id;
    request.group_id = active_identity().group_id;
    request.mode = (protocol::kPosixModeSymlink | 0777) & ~active_identity().umask;
    request.umask = active_identity().umask;
    request.parent = parent;
    request.name = std::string(name);

    protocol::Writer body;
    protocol::write_mk_file(body, request);
    protocol::Header header;
    std::vector<uint8_t> response;
    if (!meta_transact(protocol::msg_id::MkFile, body, protocol::msg_id::MkFileResp, "MkFile",
                       request.user_id, header, response, error)) {
        return false;
    }
    protocol::Reader reader(response);
    int32_t result = 1;
    protocol::EntryInfo entry;
    if (!protocol::parse_entry_resp(reader, result, entry)) {
        return fail(error, Error::ProtocolError, "MkFile(symlink) parse failed");
    }
    if (result != 0) {
        return fail(error, from_fhgfs_ops_err(result),
                    "symlink create failed: " +
                        std::string(to_string(from_fhgfs_ops_err(result))));
    }

    protocol::OpenFileResp open;
    if (!open_file(entry, open, error, protocol::kAccessReadWrite)) return false;

    const std::span<const uint8_t> bytes(
        reinterpret_cast<const uint8_t*>(target.data()), target.size());
    int64_t written = 0;
    const bool write_ok = write_file(open, 0, bytes, written, error) &&
                          written == static_cast<int64_t>(target.size());
    std::string close_error;
    if (!close_file(entry, open.file_handle, close_error, 0) && write_ok) {
        error = close_error;
        return false;
    }
    if (!write_ok) return false;
    out = std::move(entry);
    return true;
}

bool Client::rmdir(const protocol::EntryInfo& parent, std::string_view name,
                   std::string& error) {
    last_error_ = Error::Ok;
    if (!valid_entry_name(name)) {
        return fail(error, name_error(name), "invalid directory name");
    }

    protocol::RmDirRequest request;
    request.parent = parent;
    request.name = std::string(name);
    protocol::Writer body;
    protocol::write_rm_dir(body, request);

    protocol::Header header;
    std::vector<uint8_t> response;
    if (!meta_transact(protocol::msg_id::RmDir, body, protocol::msg_id::RmDirResp, "RmDir",
                       active_identity().user_id, header, response, error)) {
        return false;
    }

    protocol::Reader reader(response);
    int32_t result = 1;
    if (!protocol::parse_result_resp(reader, result)) {
        return fail(error, Error::ProtocolError, "RmDir parse failed");
    }
    if (result != 0) {
        return fail(error, from_fhgfs_ops_err(result),
                    "rmdir failed: " + std::string(to_string(from_fhgfs_ops_err(result))));
    }
    return true;
}

bool Client::unlink(const protocol::EntryInfo& parent, std::string_view name,
                    std::string& error) {
    last_error_ = Error::Ok;
    if (!valid_entry_name(name)) {
        return fail(error, name_error(name), "invalid file name");
    }

    protocol::UnlinkFileRequest request;
    request.parent = parent;
    request.name = std::string(name);
    protocol::Writer body;
    protocol::write_unlink_file(body, request);

    protocol::Header header;
    std::vector<uint8_t> response;
    if (!meta_transact(protocol::msg_id::UnlinkFile, body,
                       protocol::msg_id::UnlinkFileResp, "UnlinkFile", active_identity().user_id, header,
                       response, error)) {
        return false;
    }

    protocol::Reader reader(response);
    int32_t result = 1;
    if (!protocol::parse_result_resp(reader, result)) {
        return fail(error, Error::ProtocolError, "UnlinkFile parse failed");
    }
    if (result != 0) {
        return fail(error, from_fhgfs_ops_err(result),
                    "unlink failed: " + std::string(to_string(from_fhgfs_ops_err(result))));
    }
    return true;
}

bool Client::rename(const protocol::EntryInfo& from_dir, std::string_view old_name,
                    const protocol::EntryInfo& to_dir, std::string_view new_name,
                    uint32_t entry_type, std::string& error) {
    last_error_ = Error::Ok;
    if (!valid_entry_name(old_name) || !valid_entry_name(new_name)) {
        return fail(error,
                    (old_name.size() > 255 || new_name.size() > 255) ? Error::NameTooLong
                                                                     : Error::InvalidArgument,
                    "invalid rename name");
    }

    protocol::RenameRequest request;
    request.entry_type = entry_type;
    request.from_dir = from_dir;
    request.to_dir = to_dir;
    request.old_name = std::string(old_name);
    request.new_name = std::string(new_name);
    protocol::Writer body;
    protocol::write_rename(body, request);

    protocol::Header header;
    std::vector<uint8_t> response;
    if (!meta_transact(protocol::msg_id::Rename, body, protocol::msg_id::RenameResp, "Rename",
                       active_identity().user_id, header, response, error)) {
        return false;
    }

    protocol::Reader reader(response);
    int32_t result = 1;
    if (!protocol::parse_result_resp(reader, result)) {
        return fail(error, Error::ProtocolError, "Rename parse failed");
    }
    if (result != 0) {
        return fail(error, from_fhgfs_ops_err(result),
                    "rename failed: " + std::string(to_string(from_fhgfs_ops_err(result))));
    }
    return true;
}

bool Client::truncate(const protocol::EntryInfo& file, int64_t size, std::string& error) {
    last_error_ = Error::Ok;
    if (size < 0) {
        return fail(error, Error::InvalidArgument, "negative truncate size");
    }

    protocol::TruncFileRequest request;
    request.size = size;
    request.entry = file;
    protocol::Writer body;
    protocol::write_trunc_file(body, request);

    protocol::Header header;
    std::vector<uint8_t> response;
    if (!meta_transact(protocol::msg_id::TruncFile, body, protocol::msg_id::TruncFileResp,
                       "TruncFile", active_identity().user_id, header, response, error)) {
        return false;
    }

    protocol::Reader reader(response);
    int32_t result = 1;
    if (!protocol::parse_result_resp(reader, result)) {
        return fail(error, Error::ProtocolError, "TruncFile parse failed");
    }
    if (result != 0) {
        return fail(error, from_fhgfs_ops_err(result),
                    "truncate failed: " + std::string(to_string(from_fhgfs_ops_err(result))));
    }
    return true;
}

bool Client::stat(const protocol::EntryInfo& entry, protocol::StatData& out,
                  std::string& error) {
    last_error_ = Error::Ok;

    protocol::Writer body;
    protocol::write_stat(body, entry);
    protocol::Header header;
    std::vector<uint8_t> response;
    if (!meta_transact(protocol::msg_id::Stat, body, protocol::msg_id::StatResp, "Stat",
                       active_identity().user_id, header, response, error)) {
        return false;
    }

    protocol::Reader reader(response);
    int32_t result = 1;
    if (!protocol::parse_stat_resp(reader, result, out)) {
        return fail(error, Error::ProtocolError, "Stat parse failed");
    }
    if (result != 0) {
        return fail(error, from_fhgfs_ops_err(result),
                    "stat failed: " + std::string(to_string(from_fhgfs_ops_err(result))));
    }
    return true;
}

bool Client::lookup(const protocol::EntryInfo& dir, std::string_view name,
                    protocol::EntryInfo& out, std::string& error) {
    last_error_ = Error::Ok;

    protocol::LookupIntentRequest request;
    request.parent = dir;
    request.name = std::string(name);

    protocol::Writer body;
    protocol::write_lookup_intent(body, request);
    protocol::Header header;
    std::vector<uint8_t> response;
    if (!meta_transact(protocol::msg_id::LookupIntent, body,
                       protocol::msg_id::LookupIntentResp, "LookupIntent", active_identity().user_id,
                       header, response, error)) {
        return false;
    }

    protocol::Reader reader(response);
    protocol::LookupIntentResp result;
    if (!protocol::parse_lookup_intent_resp(reader, result)) {
        return fail(error, Error::ProtocolError, "LookupIntent parse failed");
    }
    if (result.result != 0) {
        return fail(error, from_fhgfs_ops_err(result.result),
                    "lookup failed: " + std::string(to_string(from_fhgfs_ops_err(result.result))));
    }
    out = std::move(result.entry);
    return true;
}

bool Client::list_dir_page(const protocol::EntryInfo& dir, int64_t server_offset, uint32_t limit,
                           protocol::ListDirResp& out, std::string& error) {
    if (limit == 0) {
        return fail(error, Error::InvalidArgument, "directory page limit must be greater than zero");
    }

    protocol::ListDirRequest request;
    request.server_offset = server_offset;
    request.dir = dir;
    request.limit = limit;
    request.filter_dots = true;

    protocol::Writer body;
    protocol::write_list_dir(body, request);
    protocol::Header header;
    std::vector<uint8_t> response;
    if (!meta_transact(protocol::msg_id::ListDirFromOffset, body,
                       protocol::msg_id::ListDirFromOffsetResp, "ListDirFromOffset",
                       active_identity().user_id, header, response, error)) {
        return false;
    }

    protocol::Reader reader(response);
    if (!protocol::parse_list_dir_resp(reader, out)) {
        return fail(error, Error::ProtocolError, "ListDirFromOffset parse failed");
    }
    if (out.result != 0) {
        return fail(error, from_fhgfs_ops_err(out.result),
                    "list failed: " + std::string(to_string(from_fhgfs_ops_err(out.result))));
    }
    return true;
}

bool Client::list_dir(const protocol::EntryInfo& dir, uint32_t limit,
                      protocol::ListDirResp& out, std::string& error) {
    last_error_ = Error::Ok;
    return list_dir_page(dir, 0, limit, out, error);
}

bool Client::list_all(const protocol::EntryInfo& dir, uint32_t page_limit,
                      protocol::ListDirResp& out, std::string& error) {
    last_error_ = Error::Ok;
    out = protocol::ListDirResp{};
    if (page_limit == 0) {
        return fail(error, Error::InvalidArgument, "page_limit must be greater than zero");
    }

    constexpr int kMaxPages = 100000;
    int64_t server_offset = 0;
    for (int page = 0; page < kMaxPages; ++page) {
        protocol::ListDirResp chunk;
        if (!list_dir_page(dir, server_offset, page_limit, chunk, error)) return false;

        out.offsets.insert(out.offsets.end(), chunk.offsets.begin(), chunk.offsets.end());
        out.types.insert(out.types.end(), chunk.types.begin(), chunk.types.end());
        out.ids.insert(out.ids.end(), chunk.ids.begin(), chunk.ids.end());
        out.names.insert(out.names.end(), chunk.names.begin(), chunk.names.end());
        out.new_offset = chunk.new_offset;

        if (chunk.names.size() < static_cast<size_t>(page_limit)) return true;
        if (chunk.new_offset == server_offset) {
            return fail(error, Error::ProtocolError, "directory offset did not advance");
        }
        server_offset = chunk.new_offset;
    }
    return fail(error, Error::Internal, "directory listing exceeded page limit");
}

bool Client::open_file(const protocol::EntryInfo& file, protocol::OpenFileResp& out,
                       std::string& error, uint32_t access_flags) {
    last_error_ = Error::Ok;

    protocol::OpenFileRequest request;
    request.file = file;
    request.client_id = client_num_id_;
    request.access_flags = access_flags;

    protocol::Writer body;
    protocol::write_open_file(body, request);
    protocol::Header header;
    std::vector<uint8_t> response;
    if (!meta_transact(protocol::msg_id::OpenFile, body, protocol::msg_id::OpenFileResp,
                       "OpenFile", active_identity().user_id, header, response, error)) {
        return false;
    }

    protocol::Reader reader(response);
    if (!protocol::parse_open_file_resp(reader, header.compat_flags, out)) {
        return fail(error, Error::ProtocolError, "OpenFile parse failed");
    }
    if (out.result != 0) {
        return fail(error, from_fhgfs_ops_err(out.result),
                    "open failed: " + std::string(to_string(from_fhgfs_ops_err(out.result))));
    }
    // Dirty tracking follows the file, not the handle: recovery reopens with a new handle.
    out.tracking_id = file.entry_id;
    retain_tracking(file.entry_id);
    // Raid0, Raid10 and BuddyMirror are supported (mirrored read failures fall back to the
    // secondary leg). BuddyMirror carries group IDs; resolve them via mgmtd before use.
    if (out.pattern.type == 3) {
        std::vector<uint16_t> primaries;
        std::vector<uint16_t> secondaries;
        bool resolved = ensure_storage_buddy_groups(error);
        if (resolved) {
            std::lock_guard lock(buddy_mutex_);
            for (const uint16_t group : out.pattern.target_ids) {
                const auto it = storage_buddy_groups_.find(group);
                if (it == storage_buddy_groups_.end()) {
                    resolved = false;
                    error = "unknown buddy group " + std::to_string(group);
                    last_error_ = Error::UnknownTarget;
                    break;
                }
                primaries.push_back(it->second.primary_target);
                secondaries.push_back(it->second.secondary_target);
            }
        }
        if (!resolved) {
            std::string ignored;
            close_file(file, out.file_handle, ignored, -1);
            return false;
        }
        // Keep the group IDs as the protocol target (upstream sends the group ID plus mirror
        // flags); the resolved primary targets only locate the storage nodes.
        out.pattern.node_target_ids = std::move(primaries);
        out.pattern.mirror_target_ids = std::move(secondaries);
    }
    const bool mirrored = out.pattern.type == 2 || out.pattern.type == 3;
    if ((mirrored && out.pattern.mirror_target_ids.size() != out.pattern.target_ids.size()) ||
        (out.pattern.type == 3 &&
         (out.pattern.target_ids.empty() ||
          out.pattern.node_target_ids.size() != out.pattern.target_ids.size()))) {
        std::string ignored;
        close_file(file, out.file_handle, ignored, -1);
        return fail(error, Error::ProtocolError, "mirrored stripe target list mismatch");
    }
    out.access_flags = access_flags;
    return true;
}

bool Client::close_file(const protocol::EntryInfo& file, std::string_view file_handle,
                        std::string& error, int32_t max_used_node_index, bool keep_dirty) {
    last_error_ = Error::Ok;

    protocol::CloseFileRequest request;
    request.client_id = client_num_id_;
    request.file_handle = std::string(file_handle);
    request.file = file;
    request.max_used_node_index = max_used_node_index;

    protocol::Writer body;
    protocol::write_close_file(body, request);
    protocol::Header header;
    std::vector<uint8_t> response;
    if (!meta_transact(protocol::msg_id::CloseFile, body, protocol::msg_id::CloseFileResp,
                       "CloseFile", active_identity().user_id, header, response, error)) {
        // A failed close leaks the meta session until the client node is removed; retry
        // once on a fresh connection for transport failures (a duplicate close is benign).
        const Error code = last_error_;
        if ((code == Error::ConnectionFailed || code == Error::Communication) &&
            !meta_transact(protocol::msg_id::CloseFile, body, protocol::msg_id::CloseFileResp,
                           "CloseFile", active_identity().user_id, header, response, error)) {
            return false;
        }
    }

    protocol::Reader reader(response);
    int32_t result = 1;
    if (!protocol::parse_close_file_resp(reader, result)) {
        return fail(error, Error::ProtocolError, "CloseFile parse failed");
    }
    if (result != 0) {
        return fail(error, from_fhgfs_ops_err(result),
                    "close failed: " + std::string(to_string(from_fhgfs_ops_err(result))));
    }
    forget_storage_sessions(file_handle);
    // Recovery keeps the dirty/lost state so a later flush cannot silently succeed. Only the
    // last open session on the file ends tracking; another handle's flush must still see it.
    release_tracking(file.entry_id, keep_dirty);
    return true;
}

bool Client::storage_node_for_target(uint16_t target_id, protocol::Node& out) const {
    std::shared_lock lock(cluster_mutex_);
    for (const auto& mapping : cluster_.target_mappings) {
        if (mapping.target_id != target_id) continue;
        for (const auto& node : cluster_.storage_nodes) {
            if (node.id == mapping.node_id) {
                out = node;
                return true;
            }
        }
    }
    return false;
}

bool Client::resolve_storage_node(uint16_t target_id, protocol::Node& out,
                                  std::string& error) {
    if (storage_node_for_target(target_id, out)) return true;
    std::string refresh_error;
    if (refresh_cluster(refresh_error) && storage_node_for_target(target_id, out)) return true;
    return fail(error, Error::UnknownTarget,
                "no storage node for target " + std::to_string(target_id));
}

bool Client::acquire_storage_connection(uint16_t node_target_id, uint16_t request_target_id,
                                        std::string& host, uint16_t& port,
                                        std::unique_ptr<transport::Connection>& conn,
                                        std::string& error) {
    protocol::Node node;
    if (!resolve_storage_node(node_target_id, node, error)) return false;
    port = node.port != 0 ? node.port : 8003;
    const std::string scope = std::to_string(request_target_id);
    if (acquire_node_connection(node, port, scope, conn, error, &host)) return true;

    // The target may have moved to another node or the node address may have changed.
    // Refresh once and retry only when the resolved connection data actually differs.
    std::string refresh_error;
    if (!refresh_cluster(refresh_error)) return false;
    protocol::Node fresh;
    if (!storage_node_for_target(node_target_id, fresh)) return false;
    const uint16_t fresh_port = fresh.port != 0 ? fresh.port : 8003;
    if (fresh_port == port &&
        node_addresses(fresh, mgmtd_host_) == node_addresses(node, mgmtd_host_)) {
        return false;  // same dead endpoint; the original error stands
    }
    node = std::move(fresh);
    port = fresh_port;
    return acquire_node_connection(node, port, scope, conn, error, &host);
}

bool Client::read_file(const protocol::OpenFileResp& open, int64_t offset, int64_t count,
                       std::vector<uint8_t>& out, std::string& error) {
    last_error_ = Error::Ok;
    std::vector<storage::ReadSegment> segments;
    if (!storage::plan_read(open.pattern, offset, count, segments, error)) {
        last_error_ = Error::InvalidArgument;
        return false;
    }

    out.clear();
    if (count > 0) {
        const size_t reserve =
            static_cast<size_t>(std::min<int64_t>(count, 16 * 1024 * 1024));
        out.reserve(reserve);
    }

    // Mirrored patterns: when the stripe leg fails, read the same chunk offset from the mirror
    // leg. For BuddyMirror the request target stays the group ID and the SECOND flag is set.
    auto read_segment = [&](const storage::ReadSegment& segment, std::vector<uint8_t>& chunk,
                            std::string& segment_error) {
        const uint16_t primary_request = segment.target_id;
        const uint16_t primary_node = node_target_for_slot(open, segment.target_slot);
        if (read_target(open, primary_node, primary_request, false, segment.target_offset,
                        segment.length, chunk, segment_error)) {
            return true;
        }
        const Error primary_error = last_error_;
        if ((open.pattern.type != 2 && open.pattern.type != 3) ||
            segment.target_slot >= open.pattern.mirror_target_ids.size()) {
            last_error_ = primary_error;
            return false;
        }
        const uint16_t mirror_node = open.pattern.mirror_target_ids[segment.target_slot];
        if (mirror_node == primary_node) {
            last_error_ = primary_error;
            return false;
        }
        const uint16_t mirror_request =
            open.pattern.type == 3 ? primary_request : mirror_node;
        std::string mirror_error;
        if (read_target(open, mirror_node, mirror_request, open.pattern.type == 3,
                        segment.target_offset, segment.length, chunk, mirror_error)) {
            return true;
        }
        last_error_ = primary_error;  // report the stripe leg's failure
        segment_error = "stripe: " + segment_error + "; mirror: " + mirror_error;
        return false;
    };

    if (segments.size() >= 8) {
        std::vector<std::vector<uint8_t>> parts(segments.size());
        std::atomic<bool> failed{false};
        std::mutex failure_mutex;
        std::string failure_error;
        Error failure_code = Error::Internal;
        const ClientIdentity caller_identity = active_identity();

        if (run_segment_workers(segments.size(), "BEEGFS_READ_WORKERS",
                                [&, caller_identity](size_t index) {
                ThreadIdentityRestore restore(*this);
                set_thread_identity(caller_identity);
                if (failed.load()) return;
                const auto& segment = segments[index];
                std::string thread_error;
                if (!read_segment(segment, parts[index], thread_error)) {
                    std::lock_guard lock(failure_mutex);
                    if (!failed.exchange(true)) {
                        failure_error = std::move(thread_error);
                        failure_code = last_error_;
                    }
                }
            })) {
            if (failed.load()) return fail(error, failure_code, failure_error);

            out.clear();
            for (size_t i = 0; i < segments.size(); ++i) {
                out.insert(out.end(), parts[i].begin(), parts[i].end());
                if (static_cast<int64_t>(parts[i].size()) < segments[i].length) break;  // EOF
            }
            return true;
        }
    }

    for (const auto& segment : segments) {
        std::vector<uint8_t> chunk;
        if (!read_segment(segment, chunk, error)) {
            return false;
        }
        out.insert(out.end(), chunk.begin(), chunk.end());
        if (static_cast<int64_t>(chunk.size()) < segment.length) break;  // EOF
    }
    return true;
}

uint16_t Client::node_target_for_slot(const protocol::OpenFileResp& open, uint32_t slot) {
    if (slot < open.pattern.node_target_ids.size()) {
        return open.pattern.node_target_ids[slot];
    }
    return open.pattern.target_ids[slot];
}

namespace {
std::counting_semaphore<64>& storage_semaphore();
struct StorageSlot {
    StorageSlot() : sem(storage_semaphore()) { sem.acquire(); }
    ~StorageSlot() { sem.release(); }
    std::counting_semaphore<64>& sem;
};
}  // namespace

bool Client::read_target(const protocol::OpenFileResp& open, uint16_t node_target_id,
                         uint16_t request_target_id, bool mirror_second, int64_t target_offset,
                         int64_t count, std::vector<uint8_t>& out, std::string& error) {
    last_error_ = Error::Ok;
    StorageSlot slot;  // reads count against the same storage-transaction bound as writes
    const std::string scope = std::to_string(request_target_id);
    std::unique_ptr<transport::Connection> storage;
    std::string host;
    uint16_t port = 0;
    if (!acquire_storage_connection(node_target_id, request_target_id, host, port, storage,
                                    error)) {
        return false;
    }
    auto discard = [&] { storage.reset(); };

    protocol::ReadLocalFileRequest request;
    request.offset = target_offset;
    request.count = count;
    request.access_flags = open.access_flags;
    request.file_handle = open.file_handle;
    request.client_id = client_num_id_;
    request.path = open.path;
    request.target_id = request_target_id;

    protocol::Writer body;
    protocol::write_read_local_file(body, request);
    // SESSION_CHECK only after this handle already has a storage session (first I/O
    // establishes it); otherwise storage reports a false "server crashed". Session state
    // is keyed by the actual target: a BuddyMirror read on the secondary must not claim
    // that the primary target has a session.
    const bool established = storage_session_established(open.file_handle, node_target_id);
    uint16_t feature_flags = established ? 1 : 0;
    if (open.pattern.type == 3) feature_flags |= 4;  // BUDDYMIRROR: target is a group ID
    if (mirror_second) feature_flags |= 8;           // BUDDYMIRROR_SECOND
    auto message = protocol::make_message(protocol::msg_id::ReadLocalFileV2, body, feature_flags,
                                          0, 0, active_identity().user_id, request_target_id);
    if (!storage->send_all(message, error)) {
        last_error_ = Error::ConnectionFailed;
        discard();
        return false;
    }

    out.clear();
    for (;;) {
        uint8_t length_bytes[8];
        if (!storage->recv_all(length_bytes, sizeof length_bytes, error)) {
            last_error_ = Error::ConnectionFailed;
            discard();
            return false;
        }
        protocol::Reader length_reader(length_bytes, sizeof length_bytes);
        int64_t length = length_reader.i64();
        if (length == 0) {
            mark_storage_session(open.file_handle, node_target_id);
            release_connection(host, port, scope, storage);
            return true;
        }
        if (length < 0) {
            discard();
            if (length <= std::numeric_limits<int32_t>::min()) {
                return fail(error, Error::ProtocolError, "invalid storage error code");
            }
            const int32_t code = static_cast<int32_t>(-length);
            const Error mapped = from_fhgfs_ops_err(code);
            return fail(error, mapped,
                        "storage error: " + std::string(to_string(mapped)));
        }
        if (static_cast<uint64_t>(length) > kMaxReadChunk) {
            discard();
            return fail(error, Error::ProtocolError,
                        "absurd read chunk " + std::to_string(length));
        }
        const int64_t remaining = count - static_cast<int64_t>(out.size());
        if (remaining < 0 || length > remaining) {
            discard();
            return fail(error, Error::ProtocolError,
                        "storage chunk exceeds requested segment");
        }
        const size_t old_size = out.size();
        out.resize(old_size + static_cast<size_t>(length));
        if (!storage->recv_all(out.data() + old_size, static_cast<size_t>(length), error)) {
            last_error_ = Error::ConnectionFailed;
            discard();
            return false;
        }
    }
}

namespace {

// Bounds concurrent storage transactions. The lab storage closes connections under
// larger bursts (see TEST_PLAN soak notes); 4 keeps 8-thread mounted I/O at line rate
// (83/106 MiB/s) while running 30 minutes / 1.8M operations without failures.
// BEEGFS_STORAGE_CONCURRENCY overrides the limit (1..64).
std::counting_semaphore<64>& storage_semaphore() {
    static const int limit = [] {
        const char* env = std::getenv("BEEGFS_STORAGE_CONCURRENCY");
        int value = env ? std::atoi(env) : 4;
        if (value <= 0 || value > 64) value = 4;
        return value;
    }();
    static std::counting_semaphore<64> semaphore(limit);
    return semaphore;
}

}  // namespace

bool Client::storage_transact(uint16_t node_target_id, uint16_t request_target_id,
                              std::vector<uint8_t> message, std::span<const uint8_t> payload,
                              uint16_t expected_type, std::vector<uint8_t>& body,
                              std::string& error, bool* sent) {
    auto& semaphore = storage_semaphore();
    semaphore.acquire();
    struct Release {
        std::counting_semaphore<64>& sem;
        ~Release() { sem.release(); }
    } release{semaphore};
    uint16_t port = 0;
    const std::string scope = std::to_string(request_target_id);
    std::unique_ptr<transport::Connection> storage;
    std::string host;
    if (!acquire_storage_connection(node_target_id, request_target_id, host, port, storage,
                                    error)) {
        return false;
    }

    auto discard = [&] { storage.reset(); };
    if (!storage->send_all(message, error)) {
        last_error_ = Error::ConnectionFailed;
        discard();
        return false;
    }
    if (sent) *sent = true;  // the server may act on this even if the reply is lost
    if (!payload.empty() && !storage->send_all(payload, error)) {
        last_error_ = Error::ConnectionFailed;
        discard();
        return false;
    }

    uint8_t header_bytes[protocol::kHeaderLen];
    if (!storage->recv_all(header_bytes, sizeof header_bytes, error)) {
        last_error_ = Error::ConnectionFailed;
        discard();
        return false;
    }
    protocol::Reader header_reader(header_bytes, sizeof header_bytes);
    protocol::Header header;
    if (!protocol::read_header(header_reader, header)) {
        discard();
        return fail(error, Error::ProtocolError, "malformed storage response header");
    }
    if (header.type != expected_type) {
        discard();  // the unread body would desynchronize the pooled connection
        return fail(error, Error::ProtocolError, type_error("storage", header.type));
    }
    const size_t body_len = header.length - protocol::kHeaderLen;
    if (body_len > kMaxMessageBody) {
        discard();
        return fail(error, Error::ProtocolError, "absurd storage response body");
    }
    body.resize(body_len);
    if (body_len > 0 && !storage->recv_all(body.data(), body_len, error)) {
        last_error_ = Error::ConnectionFailed;
        discard();
        return false;
    }
    release_connection(host, port, scope, storage);
    return true;
}

bool Client::storage_request(uint16_t node_target_id, uint16_t request_target_id,
                             std::vector<uint8_t> message, std::span<const uint8_t> payload,
                             uint16_t expected_type, int64_t& result, std::string& error,
                             bool* sent) {
    std::vector<uint8_t> body;
    if (!storage_transact(node_target_id, request_target_id, std::move(message), payload,
                          expected_type, body, error, sent)) {
        return false;
    }
    protocol::Reader reader(body);
    return protocol::parse_i64_result(reader, result);
}

bool Client::set_attribs(const protocol::EntryInfo& file, const SetAttribs& attribs,
                         std::string& error) {
    last_error_ = Error::Ok;
    protocol::SetAttrRequest request;
    request.valid_attribs = attribs.valid;
    request.mode = attribs.mode;
    if (attribs.valid & protocol::kSetAttrMode) {
        request.mode = protocol::posix_mode_with_type(attribs.mode, file.entry_type);
    }
    request.modification_time = attribs.modification_time;
    request.last_access_time = attribs.last_access_time;
    request.user_id = attribs.user_id;
    request.group_id = attribs.group_id;
    request.entry = file;
    protocol::Writer body;
    protocol::write_set_attr(body, request);

    protocol::Header header;
    std::vector<uint8_t> response;
    if (!meta_transact(protocol::msg_id::SetAttr, body, protocol::msg_id::SetAttrResp,
                       "SetAttr", active_identity().user_id, header, response, error)) {
        return false;
    }
    protocol::Reader reader(response);
    int32_t result = 1;
    if (!protocol::parse_result_resp(reader, result)) {
        return fail(error, Error::ProtocolError, "SetAttr parse failed");
    }
    if (result != 0) {
        return fail(error, from_fhgfs_ops_err(result),
                    "setattr failed: " + std::string(to_string(from_fhgfs_ops_err(result))));
    }
    return true;
}

bool Client::get_file_version(const protocol::EntryInfo& file, uint32_t& version,
                              std::string& error) {
    last_error_ = Error::Ok;
    protocol::Writer body;
    protocol::write_entry_only(body, file);
    protocol::Header header;
    std::vector<uint8_t> response;
    if (!meta_transact(protocol::msg_id::GetFileVersion, body,
                       protocol::msg_id::GetFileVersionResp, "GetFileVersion",
                       active_identity().user_id, header, response, error)) {
        return false;
    }
    protocol::Reader reader(response);
    int32_t result = 1;
    if (!protocol::parse_get_file_version_resp(reader, result, version)) {
        return fail(error, Error::ProtocolError, "GetFileVersion parse failed");
    }
    if (result != 0) {
        return fail(error, from_fhgfs_ops_err(result),
                    "get version failed: " + std::string(to_string(from_fhgfs_ops_err(result))));
    }
    return true;
}

bool Client::bump_file_version(const protocol::EntryInfo& file, std::string& error) {
    last_error_ = Error::Ok;
    protocol::Writer body;
    protocol::write_entry_only(body, file);
    protocol::Header header;
    std::vector<uint8_t> response;
    // Feature flag 1 = PERSISTENT, matching the kernel client's flush/close bump.
    if (!meta_transact(protocol::msg_id::BumpFileVersion, body,
                       protocol::msg_id::BumpFileVersionResp, "BumpFileVersion",
                       active_identity().user_id, header, response, error, 1)) {
        return false;
    }
    protocol::Reader reader(response);
    int32_t result = 1;
    if (!protocol::parse_result_resp(reader, result)) {
        return fail(error, Error::ProtocolError, "BumpFileVersion parse failed");
    }
    if (result != 0) {
        return fail(error, from_fhgfs_ops_err(result),
                    "bump version failed: " + std::string(to_string(from_fhgfs_ops_err(result))));
    }
    return true;
}

namespace {
// Stored values are capped at 61440 bytes; ask for one more so any larger stored value
// returns Range instead of being silently truncated.
constexpr int32_t kMaxXAttrSize = 61441;
}  // namespace

bool Client::list_xattr(const protocol::EntryInfo& entry, std::vector<std::string>& names,
                        std::string& error) {
    last_error_ = Error::Ok;
    protocol::Writer body;
    protocol::write_list_xattr(body, entry, kMaxXAttrSize);
    protocol::Header header;
    std::vector<uint8_t> response;
    if (!meta_transact(protocol::msg_id::ListXAttr, body, protocol::msg_id::ListXAttrResp,
                       "ListXAttr", active_identity().user_id, header, response, error)) {
        return false;
    }
    protocol::Reader reader(response);
    protocol::ListXAttrResp out;
    if (!protocol::parse_list_xattr_resp(reader, out)) {
        return fail(error, Error::ProtocolError, "ListXAttr parse failed");
    }
    if (out.result != 0) {
        last_error_ = from_fhgfs_ops_err(out.result);
        error = "listxattr failed: " + std::string(to_string(last_error_));
        return false;
    }
    names = std::move(out.names);
    return true;
}

bool Client::get_xattr(const protocol::EntryInfo& entry, std::string_view name,
                       std::vector<uint8_t>& value, std::string& error) {
    last_error_ = Error::Ok;
    protocol::Writer body;
    protocol::write_get_xattr(body, entry, name, kMaxXAttrSize);
    protocol::Header header;
    std::vector<uint8_t> response;
    if (!meta_transact(protocol::msg_id::GetXAttr, body, protocol::msg_id::GetXAttrResp,
                       "GetXAttr", active_identity().user_id, header, response, error)) {
        return false;
    }
    protocol::Reader reader(response);
    protocol::XAttrValueResp out;
    if (!protocol::parse_xattr_value_resp(reader, out)) {
        return fail(error, Error::ProtocolError, "GetXAttr parse failed");
    }
    if (out.result != 0) {
        last_error_ = from_fhgfs_ops_err(out.result);
        error = "getxattr failed: " + std::string(to_string(last_error_));
        return false;
    }
    value = std::move(out.value);
    return true;
}

bool Client::set_xattr(const protocol::EntryInfo& entry, std::string_view name,
                       std::span<const uint8_t> value, int32_t flags, std::string& error) {
    last_error_ = Error::Ok;
    protocol::Writer body;
    protocol::write_set_xattr(body, entry, name, value, flags);
    protocol::Header header;
    std::vector<uint8_t> response;
    if (!meta_transact(protocol::msg_id::SetXAttr, body, protocol::msg_id::SetXAttrResp,
                       "SetXAttr", active_identity().user_id, header, response, error)) {
        return false;
    }
    protocol::Reader reader(response);
    int32_t result = 1;
    if (!protocol::parse_result_resp(reader, result)) {
        return fail(error, Error::ProtocolError, "SetXAttr parse failed");
    }
    if (result != 0) {
        last_error_ = from_fhgfs_ops_err(result);
        error = "setxattr failed: " + std::string(to_string(last_error_));
        return false;
    }
    return true;
}

bool Client::flock_entry(const protocol::EntryInfo& entry, std::string_view file_handle,
                         int64_t client_fd, int32_t flags, std::string& error) {
    last_error_ = Error::Ok;
    const std::string ack_id = random_ack_id("winlk-");
    if (ack_id.empty()) {
        return fail(error, Error::Internal, "secure random unavailable for lock ack id");
    }
    protocol::Writer body;
    protocol::write_flock_entry(body, client_num_id_, client_fd, 0, flags, entry, file_handle,
                                ack_id);
    protocol::Header header;
    std::vector<uint8_t> response;
    if (!meta_transact(protocol::msg_id::FLockEntry, body, protocol::msg_id::FLockEntryResp,
                       "FLockEntry", active_identity().user_id, header, response, error)) {
        return false;
    }
    protocol::Reader reader(response);
    int32_t result = 1;
    if (!protocol::parse_result_resp(reader, result)) {
        return fail(error, Error::ProtocolError, "FLockEntry parse failed");
    }
    if (result == 16) {  // FhgfsOpsErr_WOULDBLOCK with NOWAIT
        return fail(error, Error::Locked, "file is locked by another client");
    }
    if (result != 0) {
        return fail(error, from_fhgfs_ops_err(result),
                    "flock failed: " + std::string(to_string(from_fhgfs_ops_err(result))));
    }
    return true;
}

bool Client::ensure_range_lock_listener(std::string& error) {
    std::lock_guard lock(range_lock_mutex_);
    if (range_lock_state_) return true;
    if (!ensure_winsock(error)) return false;
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) {
        error = "socket(UDP) failed: " + std::to_string(WSAGetLastError());
        return false;
    }
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    address.sin_port = htons(kLockNotificationPort);
    if (bind(s, reinterpret_cast<sockaddr*>(&address), sizeof address) != 0) {
        error = "bind UDP " + std::to_string(kLockNotificationPort) +
                " failed: " + std::to_string(WSAGetLastError());
        closesocket(s);
        return false;
    }
    auto state = std::make_shared<RangeLockState>();
    state->socket = s;
    try {
        state->thread = std::thread(range_lock_listen, state);
    } catch (const std::exception&) {
        closesocket(s);  // the listener never started, so nothing else owns the socket
        error = "lock listener thread creation failed";
        return false;
    }
    range_lock_state_ = state;
    return true;
}

bool Client::range_lock(const protocol::EntryInfo& entry, std::string_view file_handle,
                        uint64_t start, uint64_t end, int32_t flags, uint32_t timeout_ms,
                        std::string& error) {
    last_error_ = Error::Ok;
    const char* enabled = std::getenv("BEEGFS_RANGE_LOCKS");
    if (!enabled || std::string_view(enabled) != "1") {
        return fail(error, Error::NotSupported,
                    "range locks disabled (set BEEGFS_RANGE_LOCKS=1)");
    }
    const bool wait_for_grant =
        (flags & protocol::kEntryLockNowait) == 0 &&
        (flags & (protocol::kEntryLockUnlock | protocol::kEntryLockCancel)) == 0;
    if (wait_for_grant && !ensure_range_lock_listener(error)) return false;

    const std::string ack_id = random_ack_id("winrlk-");
    if (ack_id.empty()) {
        return fail(error, Error::Internal, "secure random unavailable for lock ack id");
    }
    if (wait_for_grant) {
        const auto state = range_lock_state_;
        std::lock_guard lock(state->mutex);
        state->pending.insert(ack_id);
    }
    auto drop_pending = [&] {
        if (!wait_for_grant) return;
        const auto state = range_lock_state_;
        std::lock_guard lock(state->mutex);
        state->pending.erase(ack_id);
        state->granted.erase(ack_id);
    };

    protocol::Writer body;
    protocol::write_flock_range(body, client_num_id_, start, end, 0, flags, entry, file_handle,
                                ack_id);
    protocol::Header header;
    std::vector<uint8_t> response;
    if (!meta_transact(protocol::msg_id::FLockRange, body, protocol::msg_id::FLockRangeResp,
                       "FLockRange", active_identity().user_id, header, response, error)) {
        drop_pending();
        return false;
    }
    protocol::Reader reader(response);
    int32_t result = 1;
    if (!protocol::parse_result_resp(reader, result)) {
        drop_pending();
        return fail(error, Error::ProtocolError, "FLockRange parse failed");
    }
    constexpr int32_t kWouldBlock = 16;  // FhgfsOpsErr_WOULDBLOCK
    if (result == 0) {
        drop_pending();  // granted immediately; no follow-up notification is expected
        return true;
    }
    if (result != kWouldBlock) {
        drop_pending();
        last_error_ = from_fhgfs_ops_err(result);
        error = "range lock failed: " + std::string(to_string(last_error_));
        return false;
    }
    if (!wait_for_grant) {
        return fail(error, Error::Locked, "byte range is locked by another client");
    }

    bool granted = false;
    {
        const auto state = range_lock_state_;
        std::unique_lock lock(state->mutex);
        granted = state->cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] {
            return state->granted.count(ack_id) != 0;
        });
        state->granted.erase(ack_id);
        state->pending.erase(ack_id);
    }
    if (granted) return true;

    // Withdraw the queued request so a late grant cannot leak; best effort.
    protocol::Writer cancel;
    protocol::write_flock_range(cancel, client_num_id_, start, end, 0,
                                protocol::kEntryLockCancel, entry, file_handle, "");
    protocol::Header cancel_header;
    std::vector<uint8_t> cancel_response;
    std::string cancel_error;
    meta_transact(protocol::msg_id::FLockRange, cancel, protocol::msg_id::FLockRangeResp,
                  "FLockRange(cancel)", active_identity().user_id, cancel_header,
                  cancel_response, cancel_error);
    return fail(error, Error::Timeout, "range lock grant timed out");
}

bool Client::mgmtd_transact(uint16_t type, const protocol::Writer& body, uint16_t expected_type,
                            const char* op, protocol::Header& header,
                            std::vector<uint8_t>& response, std::string& error) {
    last_error_ = Error::Ok;
    std::unique_ptr<transport::Connection> conn;
    if (!acquire_connection(mgmtd_host_, mgmtd_port_, "mgmtd", conn, error)) return false;
    auto message = protocol::make_message(type, body);
    const bool ok = conn->transact(message, header, response, error);
    release_connection(mgmtd_host_, mgmtd_port_, "mgmtd", conn);
    if (!ok) {
        last_error_ = Error::ConnectionFailed;
        return false;
    }
    if (header.type == protocol::msg_id::GenericResponse) {
        protocol::Reader reader(response);
        const int32_t code = reader.i32();
        const std::string detail = reader.cstr();
        if (code == 0) {  // TRYAGAIN
            return fail(error, Error::Again,
                        std::string(op) + ": server asked to try again" +
                            (detail.empty() ? "" : ": " + detail));
        }
        return fail(error, Error::Communication,
                    std::string(op) + ": indirect communication error" +
                        (detail.empty() ? "" : ": " + detail));
    }
    if (header.type != expected_type) {
        return fail(error, Error::ProtocolError, type_error(op, header.type));
    }
    return true;
}

bool Client::get_storage_pools(std::vector<protocol::StoragePoolInfo>& out, std::string& error) {
    protocol::Writer body;
    protocol::Header header;
    std::vector<uint8_t> response;
    if (!mgmtd_transact(protocol::msg_id::GetStoragePools, body,
                        protocol::msg_id::GetStoragePoolsResp, "GetStoragePools", header, response,
                        error)) {
        return false;
    }
    protocol::Reader reader(response);
    if (!protocol::parse_storage_pools_resp(reader, out)) {
        return fail(error, Error::ProtocolError, "GetStoragePools parse failed");
    }
    return true;
}

bool Client::get_quota_info(const protocol::QuotaQuery& query, protocol::QuotaInfo& out,
                            std::string& error) {
    last_error_ = Error::Ok;
    out = {};
    // AllTargetsOneRequest covers every target of one daemon, so a cluster with several storage
    // nodes needs one request per node and a sum per ID (upstream GetQuotaInfo does the same).
    const bool all_nodes =
        query.target_selection == protocol::QuotaTargetSelection::AllTargetsOneRequest;
    const bool per_target =
        query.target_selection == protocol::QuotaTargetSelection::AllTargetsOneRequestPerTarget;
    std::vector<protocol::TargetMapping> mappings;
    {
        std::shared_lock lock(cluster_mutex_);
        mappings = cluster_.target_mappings;
    }
    struct Endpoint {
        uint32_t node_id;
        uint16_t target_id;
    };
    std::vector<Endpoint> endpoints;
    if (all_nodes) {
        std::map<uint32_t, Endpoint> by_node;
        for (const auto& mapping : mappings) {
            by_node.emplace(mapping.node_id, Endpoint{mapping.node_id, mapping.target_id});
        }
        for (const auto& entry : by_node) endpoints.push_back(entry.second);
    } else if (per_target) {
        // Upstream sends one request per target; each response is merged below.
        for (const auto& mapping : mappings) {
            endpoints.push_back({mapping.node_id, mapping.target_id});
        }
    } else {
        uint16_t target_id = query.target_id;
        if (target_id == 0 && !mappings.empty()) {
            target_id = mappings.front().target_id;
        }
        if (target_id == 0) {
            return fail(error, Error::UnknownTarget, "no storage target for quota query");
        }
        uint32_t node_id = 0;
        for (const auto& mapping : mappings) {
            if (mapping.target_id == target_id) node_id = mapping.node_id;
        }
        endpoints.push_back({node_id, target_id});
    }
    if (endpoints.empty()) {
        return fail(error, Error::UnknownTarget, "no storage node for quota query");
    }

    std::map<std::pair<uint32_t, int32_t>, protocol::QuotaData> merged;
    size_t all_support = 0;
    size_t none_support = 0;
    for (const auto& endpoint : endpoints) {
        protocol::QuotaQuery effective = query;
        if (!all_nodes) effective.target_id = endpoint.target_id;  // send the resolved target
        protocol::Writer body;
        protocol::write_get_quota_info(body, effective);
        auto message = protocol::make_message(protocol::msg_id::GetQuotaInfo, body);
        std::vector<uint8_t> response;
        if (!storage_transact(endpoint.target_id, endpoint.target_id, std::move(message), {},
                              protocol::msg_id::GetQuotaInfoResp, response, error)) {
            error = "quota query on storage node " + std::to_string(endpoint.node_id) + ": " +
                    error;
            return false;
        }
        protocol::QuotaInfo part;
        protocol::Reader reader(response);
        if (!protocol::parse_get_quota_info_resp(reader, part)) {
            return fail(error, Error::ProtocolError, "GetQuotaInfo parse failed");
        }
        all_support += part.inode_support == 1 ? 1 : 0;
        none_support += part.inode_support == 3 ? 1 : 0;
        for (const auto& entry : part.entries) {
            auto key = std::make_pair(entry.id, static_cast<int32_t>(entry.type));
            auto it = merged.find(key);
            if (it == merged.end()) {
                merged.emplace(key, entry);
                continue;
            }
            // Same rule as QuotaData::mergeQuotaDataCounter: invalid counters do not merge.
            if (it->second.valid && entry.valid) {
                it->second.size += entry.size;
                it->second.inodes += entry.inodes;
            } else {
                it->second.valid = false;
            }
        }
    }
    out.entries.reserve(merged.size());
    for (const auto& entry : merged) out.entries.push_back(entry.second);
    out.inode_support = all_support == endpoints.size() ? 1
                        : none_support == endpoints.size() ? 3
                                                           : 2;
    return true;
}

bool Client::get_mirror_buddy_groups(uint32_t node_type,
                                     std::vector<protocol::BuddyGroup>& out,
                                     std::string& error) {
    protocol::Writer body;
    protocol::write_get_mirror_buddy_groups(body, node_type);
    protocol::Header header;
    std::vector<uint8_t> response;
    if (!mgmtd_transact(protocol::msg_id::GetMirrorBuddyGroups, body,
                        protocol::msg_id::GetMirrorBuddyGroupsResp, "GetMirrorBuddyGroups", header,
                        response, error)) {
        return false;
    }
    protocol::Reader reader(response);
    if (!protocol::parse_mirror_buddy_groups_resp(reader, out)) {
        return fail(error, Error::ProtocolError, "GetMirrorBuddyGroups parse failed");
    }
    return true;
}

bool Client::ensure_storage_buddy_groups(std::string& error) {
    {
        std::lock_guard lock(buddy_mutex_);
        if (buddy_groups_loaded_) return true;
    }
    std::vector<protocol::BuddyGroup> groups;
    if (!get_mirror_buddy_groups(static_cast<uint32_t>(protocol::NodeType::Storage), groups,
                                 error)) {
        return false;
    }
    std::lock_guard lock(buddy_mutex_);
    storage_buddy_groups_.clear();
    for (const auto& group : groups) storage_buddy_groups_[group.group_id] = group;
    buddy_groups_loaded_ = true;
    return true;
}

bool Client::has_storage_buddy_groups(std::string& error) {
    if (!ensure_storage_buddy_groups(error)) return false;
    std::lock_guard lock(buddy_mutex_);
    return !storage_buddy_groups_.empty();
}

bool Client::remove_xattr(const protocol::EntryInfo& entry, std::string_view name,
                          std::string& error) {
    last_error_ = Error::Ok;
    protocol::Writer body;
    protocol::write_remove_xattr(body, entry, name);
    protocol::Header header;
    std::vector<uint8_t> response;
    if (!meta_transact(protocol::msg_id::RemoveXAttr, body, protocol::msg_id::RemoveXAttrResp,
                       "RemoveXAttr", active_identity().user_id, header, response, error)) {
        return false;
    }
    protocol::Reader reader(response);
    int32_t result = 1;
    if (!protocol::parse_result_resp(reader, result)) {
        return fail(error, Error::ProtocolError, "RemoveXAttr parse failed");
    }
    if (result != 0) {
        last_error_ = from_fhgfs_ops_err(result);
        error = "removexattr failed: " + std::string(to_string(last_error_));
        return false;
    }
    return true;
}

bool Client::statfs_details(std::vector<TargetStats>& out, std::string& error) {
    last_error_ = Error::Ok;
    out.clear();
    std::vector<protocol::TargetMapping> mappings;
    {
        std::shared_lock lock(cluster_mutex_);
        mappings = cluster_.target_mappings;
    }
    if (mappings.empty()) {
        return fail(error, Error::UnknownTarget, "no storage targets known");
    }
    // One failed target must not hide the healthy ones: aggregate what answers and fail only
    // when every target failed.
    Error first_code = Error::UnknownTarget;
    std::string first_error;
    for (const auto& mapping : mappings) {
        auto remember_failure = [&](Error code, std::string message) {
            if (first_error.empty()) {
                first_code = code;
                first_error = "target " + std::to_string(mapping.target_id) + ": " + message;
            }
        };
        protocol::Writer body;
        protocol::write_stat_storage_path(body, mapping.target_id);
        auto message = protocol::make_message(protocol::msg_id::StatStoragePath, body);

        std::vector<uint8_t> response;
        std::string target_error;
        if (!storage_transact(mapping.target_id, mapping.target_id, std::move(message), {},
                              protocol::msg_id::StatStoragePathResp, response, target_error)) {
            remember_failure(last_error_ == Error::Ok ? Error::Communication : last_error_,
                             target_error);
            continue;
        }
        protocol::Reader reader(response);
        TargetStats entry;
        entry.target_id = mapping.target_id;
        if (!protocol::parse_stat_storage_path_resp(reader, entry.stats)) {
            remember_failure(Error::ProtocolError, "StatStoragePath parse failed");
            continue;
        }
        if (entry.stats.result != 0) {
            const Error mapped = from_fhgfs_ops_err(entry.stats.result);
            remember_failure(mapped, std::string(to_string(mapped)));
            continue;
        }
        out.push_back(entry);
    }
    if (out.empty()) {
        return fail(error, first_code, "statfs failed on every target: " + first_error);
    }
    return true;
}

bool Client::statfs(int64_t& total_bytes, int64_t& free_bytes, std::string& error) {
    std::vector<TargetStats> details;
    if (!statfs_details(details, error)) return false;
    total_bytes = 0;
    free_bytes = 0;
    for (const auto& entry : details) {
        total_bytes += entry.stats.size_total;
        free_bytes += entry.stats.size_free;
    }
    return true;
}

bool Client::storage_session_established(std::string_view handle, uint16_t target) const {
    std::lock_guard lock(sessions_mutex_);
    return storage_sessions_.count(std::string(handle) + "#" + std::to_string(target)) != 0;
}

void Client::mark_storage_session(std::string_view handle, uint16_t target) {
    std::lock_guard lock(sessions_mutex_);
    const std::string key = std::string(handle) + "#" + std::to_string(target);
    if (!storage_sessions_.insert(key).second) return;
    storage_session_order_.push_back(key);
    while (storage_session_order_.size() > 65536) {
        storage_sessions_.erase(storage_session_order_.front());
        storage_session_order_.pop_front();
    }
}

std::string Client::tracking_key(const protocol::OpenFileResp& open) {
    return open.tracking_id.empty() ? open.file_handle : open.tracking_id;
}

bool Client::storage_session_dirty(std::string_view tracking, uint16_t target) const {
    std::lock_guard lock(sessions_mutex_);
    return dirty_sessions_.count(std::string(tracking) + "#" + std::to_string(target)) != 0;
}

bool Client::storage_session_lost(std::string_view tracking, uint16_t target) const {
    std::lock_guard lock(sessions_mutex_);
    return lost_sessions_.count(std::string(tracking) + "#" + std::to_string(target)) != 0;
}

void Client::mark_storage_dirty(std::string_view tracking, uint16_t target) {
    const std::string key = std::string(tracking) + "#" + std::to_string(target);
    std::lock_guard lock(sessions_mutex_);
    dirty_sessions_.insert(key);
    ++dirty_generations_[key];
}

void Client::mark_storage_lost(std::string_view tracking, uint16_t target) {
    std::lock_guard lock(sessions_mutex_);
    lost_sessions_.insert(std::string(tracking) + "#" + std::to_string(target));
}

uint64_t Client::storage_dirty_generation(std::string_view tracking, uint16_t target) const {
    const std::string key = std::string(tracking) + "#" + std::to_string(target);
    std::lock_guard lock(sessions_mutex_);
    const auto it = dirty_generations_.find(key);
    return it == dirty_generations_.end() ? 0 : it->second;
}

void Client::clear_storage_dirty(std::string_view tracking, uint16_t target,
                                 uint64_t expected_generation) {
    const std::string key = std::string(tracking) + "#" + std::to_string(target);
    std::lock_guard lock(sessions_mutex_);
    const auto it = dirty_generations_.find(key);
    if (it != dirty_generations_.end() && it->second != expected_generation) {
        return;  // a write landed after the flush snapshotted the mark
    }
    dirty_sessions_.erase(key);
    dirty_generations_.erase(key);
}

bool Client::has_unflushed_writes(const protocol::OpenFileResp& open) const {
    const std::string prefix = tracking_key(open) + "#";
    std::lock_guard lock(sessions_mutex_);
    for (const auto& key : dirty_sessions_) {
        if (key.compare(0, prefix.size(), prefix) == 0) return true;
    }
    return false;
}

bool Client::has_lost_writes(const protocol::OpenFileResp& open) const {
    const std::string prefix = tracking_key(open) + "#";
    std::lock_guard lock(sessions_mutex_);
    for (const auto& key : lost_sessions_) {
        if (key.compare(0, prefix.size(), prefix) == 0) return true;
    }
    return false;
}

void Client::mark_unflushed_lost(const protocol::OpenFileResp& open) {
    const std::string prefix = tracking_key(open) + "#";
    std::lock_guard lock(sessions_mutex_);
    for (const auto& key : dirty_sessions_) {
        if (key.compare(0, prefix.size(), prefix) == 0) lost_sessions_.insert(key);
    }
}

void Client::retain_tracking(std::string_view tracking) {
    std::lock_guard lock(sessions_mutex_);
    ++tracking_refs_[std::string(tracking)];
}

void Client::release_tracking(std::string_view tracking, bool keep_dirty) {
    std::lock_guard lock(sessions_mutex_);
    auto it = tracking_refs_.find(std::string(tracking));
    if (it != tracking_refs_.end()) {
        if (--it->second > 0) return;
        tracking_refs_.erase(it);
    }
    if (!keep_dirty) forget_tracking_locked(tracking);
}

size_t Client::tracking_ref_count(std::string_view tracking) const {
    std::lock_guard lock(sessions_mutex_);
    auto it = tracking_refs_.find(std::string(tracking));
    return it == tracking_refs_.end() ? 0 : static_cast<size_t>(it->second);
}

void Client::forget_tracking(std::string_view tracking) {
    std::lock_guard lock(sessions_mutex_);
    forget_tracking_locked(tracking);
}

void Client::forget_tracking_locked(std::string_view tracking) {
    const std::string prefix = std::string(tracking) + "#";
    for (auto it = dirty_sessions_.begin(); it != dirty_sessions_.end();) {
        if (it->compare(0, prefix.size(), prefix) == 0) {
            it = dirty_sessions_.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = lost_sessions_.begin(); it != lost_sessions_.end();) {
        if (it->compare(0, prefix.size(), prefix) == 0) {
            it = lost_sessions_.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = dirty_generations_.begin(); it != dirty_generations_.end();) {
        if (it->first.compare(0, prefix.size(), prefix) == 0) {
            it = dirty_generations_.erase(it);
        } else {
            ++it;
        }
    }
}

void Client::forget_storage_session(std::string_view handle, uint16_t target) {
    std::lock_guard lock(sessions_mutex_);
    storage_sessions_.erase(std::string(handle) + "#" + std::to_string(target));
    while (!storage_session_order_.empty() &&
           storage_sessions_.count(storage_session_order_.front()) == 0) {
        storage_session_order_.pop_front();
    }
}

void Client::forget_storage_sessions(std::string_view handle) {
    const std::string prefix = std::string(handle) + "#";
    std::lock_guard lock(sessions_mutex_);
    for (auto it = storage_sessions_.begin(); it != storage_sessions_.end();) {
        if (it->compare(0, prefix.size(), prefix) == 0) {
            it = storage_sessions_.erase(it);
        } else {
            ++it;
        }
    }
    while (!storage_session_order_.empty() &&
           storage_sessions_.count(storage_session_order_.front()) == 0) {
        storage_session_order_.pop_front();
    }
}

bool Client::write_segment(const protocol::OpenFileResp& open, uint16_t node_target_id,
                           uint16_t request_target_id, int64_t target_offset, int64_t length,
                           std::span<const uint8_t> chunk, int64_t& result, std::string& error) {
    for (uint32_t attempt = 0;; ++attempt) {
        protocol::WriteLocalFileRequest request;
        request.offset = target_offset;
        request.count = length;
        request.access_flags = open.access_flags;
        request.file_handle = open.file_handle;
        request.client_id = client_num_id_;
        request.path = open.path;
        request.target_id = request_target_id;
        request.use_quota = true;
        request.user_id = active_identity().user_id;
        request.group_id = active_identity().group_id;

        protocol::Writer body;
        protocol::write_write_local_file(body, request);
        // SESSION_CHECK (1) only once the session exists (see read_target); USE_QUOTA (2)
        // so server-side size quotas are enforced for this identity. BuddyMirror writes send
        // the group ID with BUDDYMIRROR|FORWARD so the primary mirrors them to the secondary.
        const bool established =
            storage_session_established(open.file_handle, node_target_id);
        uint16_t feature_flags = static_cast<uint16_t>((established ? 1 : 0) | 2);
        if (open.pattern.type == 3) feature_flags |= 8 | 32;
        auto message = protocol::make_message(protocol::msg_id::WriteLocalFile, body,
                                              feature_flags, 0, 0, active_identity().user_id,
                                              request_target_id);

        bool sent = false;
        if (!storage_request(node_target_id, request_target_id, std::move(message), chunk,
                             protocol::msg_id::WriteLocalFileResp, result, error, &sent)) {
            // A sent write may still have committed even though the reply was lost. Mark the
            // session dirty so a later flush cannot sync an unknown session and report
            // success. A failure before send is safe to retry normally.
            if (sent) {
                // The server may have applied it, but no session is confirmed yet. Mark only
                // the data dirty: a retry must still open with SESSION_CHECK cleared.
                mark_storage_dirty(tracking_key(open), node_target_id);
            }
            if (attempt < retry_count_ && retryable(last_error_)) continue;
            return false;
        }
        if (result < 0) {
            if (result <= std::numeric_limits<int32_t>::min()) {
                return fail(error, Error::ProtocolError, "invalid storage write result");
            }
            const Error mapped = from_fhgfs_ops_err(static_cast<int32_t>(-result));
            if (mapped == Error::StorageServerCrashed) {
                // Storage flags an unverifiable write result; the bytes may have landed.
                mark_storage_dirty(tracking_key(open), node_target_id);
            }
            if (attempt < retry_count_ && retryable(mapped)) continue;
            return fail(error, mapped, "write failed: " + std::string(to_string(mapped)));
        }
        if (result > length) {
            return fail(error, Error::ProtocolError, "storage wrote more than requested");
        }
        last_error_ = Error::Ok;
        error.clear();
        mark_storage_session(open.file_handle, node_target_id);
        mark_storage_dirty(tracking_key(open), node_target_id);
        return true;
    }
}

bool Client::write_file(const protocol::OpenFileResp& open, int64_t offset,
                        std::span<const uint8_t> data, int64_t& written, std::string& error) {
    last_error_ = Error::Ok;
    written = 0;
    if (offset < 0) {
        return fail(error, Error::InvalidArgument, "negative write offset");
    }
    if (data.empty()) return true;
    if (data.size() > static_cast<size_t>(std::numeric_limits<int64_t>::max())) {
        return fail(error, Error::InvalidArgument, "write size overflows int64");
    }

    std::vector<storage::ReadSegment> segments;
    if (!storage::plan_read(open.pattern, offset, static_cast<int64_t>(data.size()), segments,
                            error)) {
        last_error_ = Error::InvalidArgument;
        return false;
    }

    if (segments.size() >= 4) {
        const size_t count = segments.size();
        std::vector<int64_t> results(count, -1);
        std::vector<std::string> errors(count);
        std::vector<Error> codes(count, Error::Ok);
        const ClientIdentity caller_identity = active_identity();

        if (run_segment_workers(count, "BEEGFS_WRITE_WORKERS",
                                [&, caller_identity](size_t index) {
                ThreadIdentityRestore restore(*this);
                set_thread_identity(caller_identity);
                const auto& segment = segments[index];
                const size_t data_offset =
                    static_cast<size_t>(segment.file_offset - offset);
                const auto chunk = data.subspan(data_offset,
                                                static_cast<size_t>(segment.length));
                const uint16_t node_target =
                    node_target_for_slot(open, segment.target_slot);
                if (!write_segment(open, node_target, segment.target_id,
                                   segment.target_offset, segment.length, chunk,
                                   results[index], errors[index])) {
                    codes[index] = last_error_;
                    if (errors[index].empty()) errors[index] = "write failed";
                }
            })) {
            // Report the file-order prefix that landed, even on failure: a later target
            // may fail after earlier segments committed, and the caller must not reuse
            // the old EOF/max-target bookkeeping.
            int64_t prefix = 0;
            for (size_t i = 0; i < count; ++i) {
                if (!errors[i].empty()) {
                    written = prefix;
                    return fail(error, codes[i], errors[i]);
                }
                prefix += results[i];
                if (results[i] < segments[i].length) break;
            }
            written = prefix;
            return true;
        }
    }

    for (const auto& segment : segments) {
        const size_t data_offset = static_cast<size_t>(segment.file_offset - offset);
        const auto chunk = data.subspan(data_offset, static_cast<size_t>(segment.length));
        int64_t result = 0;
        const uint16_t node_target = node_target_for_slot(open, segment.target_slot);
        if (!write_segment(open, node_target, segment.target_id, segment.target_offset,
                           segment.length, chunk, result, error)) {
            return false;
        }
        written += result;
        if (result < segment.length) return true;  // short write, POSIX-style
    }
    return true;
}

bool Client::flush(const protocol::OpenFileResp& open, std::string& error) {
    last_error_ = Error::Ok;
    const std::string tracking = tracking_key(open);
    for (size_t slot = 0; slot < open.pattern.target_ids.size(); ++slot) {
        const uint16_t request_target = open.pattern.target_ids[slot];
        const uint16_t node_target =
            node_target_for_slot(open, static_cast<uint32_t>(slot));
        if (storage_session_lost(tracking, node_target)) {
            // Writes acknowledged for this file were lost with their storage session. No
            // later flush can make them durable; fail until the file is closed and reopened.
            return fail(error, Error::StorageServerCrashed,
                        "unflushed writes were lost with the storage session");
        }

        for (uint32_t attempt = 0;; ++attempt) {
            protocol::FSyncLocalFileRequest request;
            request.session_id = client_num_id_;
            request.file_handle = open.file_handle;
            request.target_id = request_target;
            protocol::Writer body;
            protocol::write_fsync_local_file(body, request);
            // SESSION_CHECK (2) once a session exists, so storage reports a lost session
            // instead of answering an empty-session fsync with success.
            bool established =
                storage_session_established(open.file_handle, node_target);
            const bool dirty = storage_session_dirty(tracking, node_target);
            const uint64_t dirty_generation =
                storage_dirty_generation(tracking, node_target);
            if (!established && dirty) {
                // This handle has not opened the file on storage (for example a second
                // handle to a file written through another handle). A one-byte read opens
                // it so the FSync reaches the inode and its dirty pages.
                std::vector<uint8_t> probe;
                std::string probe_error;
                if (!read_target(open, node_target, request_target, false, 0, 1, probe,
                                 probe_error)) {
                    return fail(error, last_error_,
                                "flush could not open storage session: " + probe_error);
                }
                established = storage_session_established(open.file_handle, node_target);
                if (!established) {
                    return fail(error, Error::StorageServerCrashed,
                                "flush could not establish a storage session");
                }
            }
            // With no session and no unflushed data there is nothing local to sync; sending
            // an unchecked FSync avoids a needless probe read on clean handles.
            uint16_t feature_flags = established ? 2 : 0;
            if (open.pattern.type == 3) feature_flags |= 4;  // group ID + BUDDYMIRROR
            auto message = protocol::make_message(protocol::msg_id::FSyncLocalFile, body,
                                                  feature_flags, 0, 0,
                                                  active_identity().user_id, request_target);

            int64_t result = 0;
            if (!storage_request(node_target, request_target, std::move(message), {},
                                 protocol::msg_id::FSyncLocalFileResp, result, error)) {
                if (attempt < retry_count_ && retryable(last_error_)) continue;
                return false;
            }
            // FSync reports a positive FhgfsOpsErr (unlike writes, which are negative).
            if (result != 0) {
                if (result < 0 || result > std::numeric_limits<int32_t>::max()) {
                    return fail(error, Error::ProtocolError, "invalid storage fsync result");
                }
                const Error mapped = from_fhgfs_ops_err(static_cast<int32_t>(result));
                if (mapped == Error::StorageServerCrashed && dirty) {
                    // Acknowledged writes are gone with the session: fail closed from now on.
                    mark_storage_lost(tracking, node_target);
                    return fail(error, mapped,
                                "unflushed writes were lost with the storage session");
                }
                if (mapped == Error::StorageServerCrashed && !dirty) {
                    // Clean handle with a stale session record: forget it; nothing local to
                    // sync, so the flush is complete.
                    forget_storage_session(open.file_handle, node_target);
                    last_error_ = Error::Ok;
                    error.clear();
                    break;
                }
                if (attempt < retry_count_ && retryable(mapped)) continue;
                return fail(error, mapped, "flush failed: " + std::string(to_string(mapped)));
            }
            // FSyncLocalFile persists only the local leg. A mirrored file needs a second
            // request on the mirror target, or half the copy can be lost on power failure.
            if (open.pattern.type == 3 && slot < open.pattern.mirror_target_ids.size()) {
                const uint16_t mirror_target = open.pattern.mirror_target_ids[slot];
                auto mirror_message = protocol::make_message(
                    protocol::msg_id::FSyncLocalFile, body,
                    static_cast<uint16_t>(4 | 8), 0, 0, active_identity().user_id,
                    request_target);
                int64_t mirror_result = 0;
                if (!storage_request(mirror_target, request_target, std::move(mirror_message), {},
                                     protocol::msg_id::FSyncLocalFileResp, mirror_result,
                                     error)) {
                    return fail(error, last_error_,
                                "mirror fsync failed: " + error);
                }
                if (mirror_result != 0) {
                    return fail(error,
                                from_fhgfs_ops_err(static_cast<int32_t>(mirror_result)),
                                "mirror fsync failed: " +
                                    std::string(to_string(from_fhgfs_ops_err(
                                        static_cast<int32_t>(mirror_result)))));
                }
                mark_storage_session(open.file_handle, mirror_target);
            }
            last_error_ = Error::Ok;
            error.clear();
            if (established) mark_storage_session(open.file_handle, node_target);
            clear_storage_dirty(tracking, node_target, dirty_generation);
            break;
        }
    }
    return true;
}

}  // namespace beegfs::client
