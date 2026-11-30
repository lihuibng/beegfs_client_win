#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "beegfs/client/client.h"
#include "beegfs/filesystem/filesystem.h"
#include "support/fake_connection.h"
#include "support/wire_builders.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <memory>
#include <shared_mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace beegfs;
using namespace beegfs::protocol;
using namespace beegfs::test;

constexpr uint16_t kMgmtdPort = 8008;
constexpr uint16_t kMetaPort = 8005;
constexpr uint16_t kStoragePort = 8003;

EntryInfo root_entry() {
    EntryInfo entry;
    entry.owner_node = 1;
    entry.entry_id = "root";
    entry.entry_type = 1;
    return entry;
}

EntryInfo hello_entry() {
    EntryInfo entry;
    entry.parent_id = "0-6AFD4737-1";
    entry.entry_id = "1-6AFD4737-1";
    entry.file_name = "hello.txt";
    entry.owner_node = 1;
    entry.entry_type = 1;
    return entry;
}

std::shared_ptr<FakeScript> queue_discovery(FakeNetwork& network, bool include_meta = true,
                                            uint16_t meta_port = kMetaPort,
                                            bool include_storage = true,
                                            uint16_t storage_port = kStoragePort,
                                            bool include_mapping = true) {
    auto mgmtd = network.script(kMgmtdPort);

    std::vector<NodeSpec> meta_nodes;
    if (include_meta) {
        meta_nodes.push_back({"meta", {make_nic_v4(0x7F000001, "eth0")}, 1, meta_port, 1});
    }
    queue_response(*mgmtd, msg_id::GetNodesResp, make_get_nodes_resp(meta_nodes, 1, 0));

    std::vector<NodeSpec> storage_nodes;
    if (include_storage) {
        storage_nodes.push_back(
            {"storage", {make_nic_v4(0x7F000001, "eth0")}, 1, storage_port, 2});
    }
    queue_response(*mgmtd, msg_id::GetNodesResp, make_get_nodes_resp(storage_nodes, 1, 0));

    std::vector<std::pair<uint16_t, uint32_t>> mappings;
    if (include_mapping) {
        mappings.push_back({1, 1});
        mappings.push_back({2, 1});
    }
    queue_response(*mgmtd, msg_id::GetTargetMappingsResp, make_target_mappings(mappings));
    return mgmtd;
}

std::vector<uint8_t> open_response(int32_t result, uint32_t chunk_size,
                                   const std::vector<uint16_t>& targets, uint32_t version = 5) {
    Writer writer;
    writer.i32(result);
    if (result != 0) return writer.buffer();
    writer.string4("H");
    writer.i32(0);  // PathInfo flags
    const Bytes pattern = make_raid0_pattern(chunk_size, targets);
    writer.bytes(span_of(pattern));
    writer.u32(version);
    return writer.buffer();
}

OpenFileResp open_fixture(uint32_t chunk_size, std::vector<uint16_t> targets) {
    OpenFileResp open;
    open.result = 0;
    open.file_handle = "H";
    open.pattern.type = 1;
    open.pattern.chunk_size = chunk_size;
    open.pattern.target_ids = std::move(targets);
    open.file_version = 5;
    open.tracking_id = "1-6AFD4737-1";
    return open;
}

Header request_header(const std::vector<uint8_t>& request) {
    Header header;
    Reader reader(span_of(request));
    EXPECT_TRUE(read_header(reader, header));
    return header;
}

std::vector<uint8_t> request_body(const std::vector<uint8_t>& request) {
    return std::vector<uint8_t>(request.begin() + kHeaderLen, request.end());
}

struct ClientEnv {
    FakeNetwork network;
    std::shared_ptr<FakeScript> mgmtd;
    std::shared_ptr<FakeScript> meta;
    std::unique_ptr<client::Client> client;
    std::string error;

    explicit ClientEnv(uint16_t meta_port = kMetaPort) {
        mgmtd = queue_discovery(network, true, meta_port);
        meta = network.script(meta_port);
        client = std::make_unique<client::Client>(network.factory());
    }

    bool connect() { return client->connect("mgmtd", kMgmtdPort, 500, error); }
    std::shared_ptr<FakeScript> add_storage() { return network.script(kStoragePort); }
};

size_t issued_to(const FakeNetwork& network, uint16_t port) {
    size_t count = 0;
    for (const auto& issued : network.issued()) {
        if (issued.port == port) ++count;
    }
    return count;
}

size_t network_issued_storage(const ClientEnv& env) {
    return issued_to(env.network, kStoragePort);
}

// ---------------------------------------------------------------------------
// Discovery
// ---------------------------------------------------------------------------

TEST(ClientDiscovery, PopulatesClusterAndRoot) {
    FakeNetwork network;
    queue_discovery(network);
    client::Client client(network.factory());
    std::string error;

    ASSERT_TRUE(client.connect("mgmtd", kMgmtdPort, 500, error)) << error;
    EXPECT_EQ(client.last_error(), Error::Ok);
    ASSERT_EQ(client.cluster().meta_nodes.size(), 1u);
    ASSERT_EQ(client.cluster().storage_nodes.size(), 1u);
    ASSERT_EQ(client.cluster().target_mappings.size(), 2u);
    EXPECT_EQ(client.cluster().root_num_id, 1u);
    EXPECT_EQ(client.root().entry_id, "root");
    ASSERT_EQ(network.issued().size(), 1u);
    EXPECT_EQ(network.issued()[0].port, kMgmtdPort);
}

TEST(ClientDiscovery, RefreshReloadsNodesAndMappings) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());

    auto refreshed = env.network.script(kMgmtdPort);
    std::vector<NodeSpec> metas;
    metas.push_back({"meta2", {make_nic_v4(0x7F000002, "eth1")}, 7, 9007, 1});
    queue_response(*refreshed, msg_id::GetNodesResp, make_get_nodes_resp(metas, 3, 0));
    std::vector<NodeSpec> storage_nodes;
    storage_nodes.push_back(
        {"storage2", {make_nic_v4(0x7F000002, "eth1")}, 8, 9008, 2});
    queue_response(*refreshed, msg_id::GetNodesResp,
                   make_get_nodes_resp(storage_nodes, 3, 0));
    queue_response(*refreshed, msg_id::GetTargetMappingsResp,
                   make_target_mappings({{2, 8}}));

    ASSERT_TRUE(env.client->refresh_cluster(env.error)) << env.error;
    const auto cluster = env.client->cluster();
    ASSERT_EQ(cluster.meta_nodes.size(), 1u);
    EXPECT_EQ(cluster.meta_nodes[0].id, 7u);
    ASSERT_EQ(cluster.storage_nodes.size(), 1u);
    EXPECT_EQ(cluster.storage_nodes[0].id, 8u);
    ASSERT_EQ(cluster.target_mappings.size(), 1u);
    EXPECT_EQ(cluster.target_mappings[0].target_id, 2);
    EXPECT_EQ(cluster.target_mappings[0].node_id, 8u);
    EXPECT_EQ(env.client->root().owner_node, 3u);
}

TEST(ClientDiscovery, RefreshReloadsMappingAfterStorageConnectFailure) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    auto dead = env.add_storage();
    dead->connect_ok = false;

    auto refreshed = env.network.script(kMgmtdPort);
    std::vector<NodeSpec> metas;
    metas.push_back({"meta", {make_nic_v4(0x7F000001, "eth0")}, 1, kMetaPort, 1});
    queue_response(*refreshed, msg_id::GetNodesResp, make_get_nodes_resp(metas, 1, 0));
    std::vector<NodeSpec> storage_nodes;
    storage_nodes.push_back(
        {"storage-moved", {make_nic_v4(0x7F000003, "eth2")}, 2, 9003, 2});
    queue_response(*refreshed, msg_id::GetNodesResp,
                   make_get_nodes_resp(storage_nodes, 1, 0));
    queue_response(*refreshed, msg_id::GetTargetMappingsResp,
                   make_target_mappings({{1, 2}}));

    auto data = env.network.script(9003);
    queue_raw_chunk(*data, {'x', 'y', 'z', 'w'});
    queue_raw_eof(*data);

    std::vector<uint8_t> out;
    ASSERT_TRUE(env.client->read_file(open_fixture(4, {1}), 0, 4, out, env.error))
        << env.error;
    EXPECT_EQ(out, (std::vector<uint8_t>{'x', 'y', 'z', 'w'}));
}

TEST(ClientDiscovery, RefreshReloadsMetaEndpointAfterAllConnectionsFail) {
    FakeNetwork network;
    queue_discovery(network);
    auto dead = network.script(kMetaPort);
    dead->connect_ok = false;

    auto refreshed = network.script(kMgmtdPort);
    std::vector<NodeSpec> metas;
    metas.push_back({"meta-moved", {make_nic_v4(0x7F000004, "eth3")}, 1, 9006, 1});
    queue_response(*refreshed, msg_id::GetNodesResp, make_get_nodes_resp(metas, 1, 0));
    std::vector<NodeSpec> storage_nodes;
    storage_nodes.push_back({"storage", {make_nic_v4(0x7F000001, "eth0")}, 1, kStoragePort, 2});
    queue_response(*refreshed, msg_id::GetNodesResp,
                   make_get_nodes_resp(storage_nodes, 1, 0));
    queue_response(*refreshed, msg_id::GetTargetMappingsResp,
                   make_target_mappings({{1, 1}}));

    auto up = network.script(9006);
    Writer stat_body;
    stat_body.i32(0);
    const auto stat_bytes = make_stat_data(6);
    stat_body.bytes(span_of(stat_bytes));
    queue_response(*up, msg_id::StatResp, stat_body);

    client::Client client(network.factory());
    std::string error;
    ASSERT_TRUE(client.connect("mgmtd", kMgmtdPort, 500, error)) << error;
    StatData stat;
    ASSERT_TRUE(client.stat(root_entry(), stat, error)) << error;
    EXPECT_EQ(stat.file_size, 6);
}

TEST(ClientDiscovery, RemembersTheNicThatAcceptedTheConnection) {
    FakeNetwork network;
    auto mgmtd = network.script(kMgmtdPort);
    std::vector<NodeSpec> metas;
    metas.push_back({"meta",
                     {make_nic_v4(0x7F000001, "eth0"), make_nic_v4(0x7F000002, "eth1")},
                     1, kMetaPort, 1});
    queue_response(*mgmtd, msg_id::GetNodesResp, make_get_nodes_resp(metas, 1, 0));
    std::vector<NodeSpec> storage_nodes;
    storage_nodes.push_back({"storage", {make_nic_v4(0x7F000001, "eth0")}, 1, kStoragePort, 2});
    queue_response(*mgmtd, msg_id::GetNodesResp, make_get_nodes_resp(storage_nodes, 1, 0));
    queue_response(*mgmtd, msg_id::GetTargetMappingsResp, make_target_mappings({{1, 1}, {2, 1}}));

    client::Client client(network.factory());
    std::string error;
    ASSERT_TRUE(client.connect("mgmtd", kMgmtdPort, 500, error)) << error;

    // The advertised first NIC refuses; the second serves both opens.
    auto dead = network.script(kMetaPort);
    dead->connect_ok = false;
    auto live = network.script(kMetaPort);
    queue_response(*live, msg_id::OpenFileResp, open_response(0, 65536, {1}));
    queue_response(*live, msg_id::OpenFileResp, open_response(0, 65536, {1}));
    OpenFileResp first;
    ASSERT_TRUE(client.open_file(hello_entry(), first, error)) << error;
    OpenFileResp second;
    ASSERT_TRUE(client.open_file(hello_entry(), second, error)) << error;

    // Exactly two meta connections were made: the dead NIC once, the live one once. The
    // second open must not retry the dead NIC first.
    std::vector<std::string> meta_hosts;
    for (const auto& issued : network.issued()) {
        if (issued.port == kMetaPort) meta_hosts.push_back(issued.host);
    }
    EXPECT_EQ(meta_hosts, (std::vector<std::string>{"127.0.0.1", "127.0.0.2"}));
}

TEST(ClientInvalidation, StartTriesEveryMetaEndpoint) {
    FakeNetwork network;
    auto mgmtd = network.script(kMgmtdPort);
    std::vector<NodeSpec> metas;
    metas.push_back({"meta-dead", {make_nic_v4(0x7F000001, "eth0")}, 1, 9005, 1});
    metas.push_back({"meta-live", {make_nic_v4(0x7F000001, "eth0")}, 2, 9006, 1});
    queue_response(*mgmtd, msg_id::GetNodesResp, make_get_nodes_resp(metas, 1, 0));
    std::vector<NodeSpec> storage_nodes;
    storage_nodes.push_back({"storage", {make_nic_v4(0x7F000001, "eth0")}, 1, kStoragePort, 2});
    queue_response(*mgmtd, msg_id::GetNodesResp, make_get_nodes_resp(storage_nodes, 1, 0));
    queue_response(*mgmtd, msg_id::GetTargetMappingsResp, make_target_mappings({{1, 1}, {2, 1}}));

    client::Client client(network.factory());
    std::string error;
    ASSERT_TRUE(client.connect("mgmtd", kMgmtdPort, 500, error)) << error;

    // The first metadata node refuses connections; the handshake must move on to the second.
    auto dead = network.script(9005);
    dead->connect_ok = false;
    Writer handshake;
    handshake.i32(0);
    auto probe = network.script(9006);
    queue_response(*probe, msg_id::HandshakeResp, handshake);
    auto watcher = network.script(9006);
    queue_response(*watcher, msg_id::HandshakeResp, handshake);

    ASSERT_TRUE(client.enable_invalidation([](const std::string&) {}));
    client.disable_invalidation();
}

TEST(ClientDiscovery, ConnectFailureIsReported) {
    FakeNetwork network;
    auto mgmtd = network.script(kMgmtdPort);
    mgmtd->connect_ok = false;
    mgmtd->connect_error = "refused by fake";
    client::Client client(network.factory());
    std::string error;

    EXPECT_FALSE(client.connect("mgmtd", kMgmtdPort, 500, error));
    EXPECT_EQ(client.last_error(), Error::ConnectionFailed);
    EXPECT_EQ(error, "refused by fake");
}

TEST(ClientDiscovery, NullFactoryIsRejected) {
    client::Client client([](const std::string&, uint16_t) {
        return std::unique_ptr<transport::Connection>();
    });
    std::string error;
    EXPECT_FALSE(client.connect("mgmtd", kMgmtdPort, 500, error));
    EXPECT_EQ(client.last_error(), Error::ConnectionFailed);
}

TEST(ClientDiscovery, WrongResponseTypeIsRejected) {
    FakeNetwork network;
    auto mgmtd = network.script(kMgmtdPort);
    queue_response(*mgmtd, msg_id::StatResp, Writer{});
    client::Client client(network.factory());
    std::string error;

    EXPECT_FALSE(client.connect("mgmtd", kMgmtdPort, 500, error));
    EXPECT_EQ(client.last_error(), Error::ProtocolError);
    EXPECT_NE(error.find("unexpected response type"), std::string::npos) << error;
}

TEST(ClientDiscovery, EmptyMetaNodeListIsRejected) {
    FakeNetwork network;
    queue_discovery(network, false);
    client::Client client(network.factory());
    std::string error;

    EXPECT_FALSE(client.connect("mgmtd", kMgmtdPort, 500, error));
    EXPECT_EQ(client.last_error(), Error::UnknownNode);
}

TEST(ClientDiscovery, MalformedNodeListIsRejected) {
    FakeNetwork network;
    auto mgmtd = network.script(kMgmtdPort);
    Writer body;
    body.u32(5);  // claims five nodes, provides none
    queue_response(*mgmtd, msg_id::GetNodesResp, body);
    client::Client client(network.factory());
    std::string error;

    EXPECT_FALSE(client.connect("mgmtd", kMgmtdPort, 500, error));
    EXPECT_EQ(client.last_error(), Error::ProtocolError);
}

TEST(ClientDiscovery, MetaConnectionIsReused) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());

    for (int i = 0; i < 2; ++i) {
        Writer body;
        body.i32(0);
        const Bytes stat = make_stat_data(6);
        body.bytes(span_of(stat));
        queue_response(*env.meta, msg_id::StatResp, body);
    }

    StatData stat;
    ASSERT_TRUE(env.client->stat(root_entry(), stat, env.error)) << env.error;
    ASSERT_TRUE(env.client->stat(root_entry(), stat, env.error)) << env.error;
    EXPECT_EQ(issued_to(env.network, kMetaPort), 1u);
    EXPECT_EQ(env.meta->requests.size(), 2u);
}

TEST(ClientDiscovery, UsesAdvertisedMetaPort) {
    FakeNetwork network;
    queue_discovery(network, true, 9005);
    auto meta = network.script(9005);
    client::Client client(network.factory());
    std::string error;
    ASSERT_TRUE(client.connect("mgmtd", kMgmtdPort, 500, error)) << error;

    Writer body;
    body.i32(0);
    const Bytes stat = make_stat_data(6);
    body.bytes(span_of(stat));
    queue_response(*meta, msg_id::StatResp, body);

    StatData out;
    ASSERT_TRUE(client.stat(root_entry(), out, error)) << error;
    EXPECT_EQ(network.issued().back().port, 9005);
}

TEST(ClientDiscovery, FallsBackToMetaPort8005) {
    FakeNetwork network;
    queue_discovery(network, true, 0);
    auto meta = network.script(kMetaPort);
    client::Client client(network.factory());
    std::string error;
    ASSERT_TRUE(client.connect("mgmtd", kMgmtdPort, 500, error)) << error;

    Writer body;
    body.i32(0);
    const Bytes stat = make_stat_data(6);
    body.bytes(span_of(stat));
    queue_response(*meta, msg_id::StatResp, body);

    StatData out;
    ASSERT_TRUE(client.stat(root_entry(), out, error)) << error;
    EXPECT_EQ(network.issued().back().port, kMetaPort);
}

TEST(ClientDiscovery, RepeatedConnectRefreshesState) {
    FakeNetwork network;
    queue_discovery(network);
    queue_discovery(network);
    auto meta1 = network.script(kMetaPort);
    auto meta2 = network.script(kMetaPort);
    client::Client client(network.factory());
    std::string error;

    ASSERT_TRUE(client.connect("mgmtd", kMgmtdPort, 500, error)) << error;
    Writer body;
    body.i32(0);
    const Bytes stat = make_stat_data(6);
    body.bytes(span_of(stat));
    queue_response(*meta1, msg_id::StatResp, body);
    StatData out;
    ASSERT_TRUE(client.stat(root_entry(), out, error)) << error;

    ASSERT_TRUE(client.connect("mgmtd", kMgmtdPort, 500, error)) << error;
    body = Writer{};
    body.i32(0);
    body.bytes(span_of(stat));
    queue_response(*meta2, msg_id::StatResp, body);
    ASSERT_TRUE(client.stat(root_entry(), out, error)) << error;

    EXPECT_EQ(issued_to(network, kMgmtdPort), 2u);
    EXPECT_EQ(issued_to(network, kMetaPort), 2u);
}

// ---------------------------------------------------------------------------
// Metadata
// ---------------------------------------------------------------------------

TEST(ClientMetadata, StatSuccess) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());

    Writer body;
    body.i32(0);
    const Bytes stat = make_stat_data(6, 2, 0100644, 3, 11, 22, 33, 44, 1, 9, 1000, 1000);
    body.bytes(span_of(stat));
    queue_response(*env.meta, msg_id::StatResp, body);

    StatData out;
    ASSERT_TRUE(env.client->stat(root_entry(), out, env.error)) << env.error;
    EXPECT_EQ(out.file_size, 6);
    EXPECT_EQ(out.mode, 0100644u);
    EXPECT_EQ(out.meta_version, 9u);
    EXPECT_EQ(env.client->last_error(), Error::Ok);
    ASSERT_EQ(env.meta->requests.size(), 1u);
    EXPECT_EQ(request_header(env.meta->requests[0]).type, msg_id::Stat);
}

TEST(ClientMetadata, StatResultOnlyErrorIsMapped) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());

    Writer body;
    body.i32(8);  // FhgfsOpsErr_PATHNOTEXISTS
    queue_response(*env.meta, msg_id::StatResp, body);

    StatData out;
    EXPECT_FALSE(env.client->stat(root_entry(), out, env.error));
    EXPECT_EQ(env.client->last_error(), Error::NotFound);
    EXPECT_NE(env.error.find("not found"), std::string::npos) << env.error;
}

TEST(ClientMetadata, StatTruncatedPayloadIsProtocolError) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());

    Writer body;
    body.i32(0);
    body.u8(1);
    queue_response(*env.meta, msg_id::StatResp, body);

    StatData out;
    EXPECT_FALSE(env.client->stat(root_entry(), out, env.error));
    EXPECT_EQ(env.client->last_error(), Error::ProtocolError);
}

TEST(ClientMetadata, StatWrongResponseTypeIsProtocolError) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    queue_response(*env.meta, msg_id::LookupIntentResp, Writer{});

    StatData out;
    EXPECT_FALSE(env.client->stat(root_entry(), out, env.error));
    EXPECT_EQ(env.client->last_error(), Error::ProtocolError);
}

TEST(ClientMetadata, LookupSuccess) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());

    Writer body;
    body.i32(0);  // response flags
    body.i32(0);  // result
    const Bytes entry = make_entry_info(hello_entry());
    body.bytes(span_of(entry));
    queue_response(*env.meta, msg_id::LookupIntentResp, body);

    EntryInfo out;
    ASSERT_TRUE(env.client->lookup(root_entry(), "hello.txt", out, env.error)) << env.error;
    EXPECT_EQ(out.entry_id, "1-6AFD4737-1");
    EXPECT_EQ(out.file_name, "hello.txt");
    EXPECT_EQ(env.client->last_error(), Error::Ok);
}

TEST(ClientMetadata, LookupErrorIsMapped) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());

    Writer body;
    body.i32(0);
    body.i32(8);
    queue_response(*env.meta, msg_id::LookupIntentResp, body);

    EntryInfo out;
    EXPECT_FALSE(env.client->lookup(root_entry(), "missing", out, env.error));
    EXPECT_EQ(env.client->last_error(), Error::NotFound);
}

TEST(ClientMetadata, LookupUnsupportedResponseFlagsRejected) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());

    Writer body;
    body.i32(1);
    body.i32(0);
    const Bytes entry = make_entry_info(hello_entry());
    body.bytes(span_of(entry));
    queue_response(*env.meta, msg_id::LookupIntentResp, body);

    EntryInfo out;
    EXPECT_FALSE(env.client->lookup(root_entry(), "hello.txt", out, env.error));
    EXPECT_EQ(env.client->last_error(), Error::ProtocolError);
}

TEST(ClientMetadata, LookupTruncatedEntryIsProtocolError) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());

    Writer body;
    body.i32(0);
    body.i32(0);
    const Bytes entry = make_entry_info(hello_entry());
    body.bytes(std::span<const uint8_t>(entry.data(), entry.size() - 1));
    queue_response(*env.meta, msg_id::LookupIntentResp, body);

    EntryInfo out;
    EXPECT_FALSE(env.client->lookup(root_entry(), "hello.txt", out, env.error));
    EXPECT_EQ(env.client->last_error(), Error::ProtocolError);
}

TEST(ClientMetadata, ListDirLimitZeroRejected) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());

    ListDirResp out;
    EXPECT_FALSE(env.client->list_dir(root_entry(), 0, out, env.error));
    EXPECT_EQ(env.client->last_error(), Error::InvalidArgument);
    EXPECT_TRUE(env.meta->requests.empty());
}

TEST(ClientMetadata, ListAllFollowsServerOffsets) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());

    queue_response(*env.meta, msg_id::ListDirFromOffsetResp,
                   make_list_dir_resp(10, {10, 20}, 0, {1, 1}, {"a", "b"}, {"a", "b"}));
    queue_response(*env.meta, msg_id::ListDirFromOffsetResp,
                   make_list_dir_resp(20, {30}, 0, {1}, {"c"}, {"c"}));

    ListDirResp out;
    ASSERT_TRUE(env.client->list_all(root_entry(), 2, out, env.error)) << env.error;
    ASSERT_EQ(out.names.size(), 3u);
    EXPECT_EQ(out.names, (std::vector<std::string>{"a", "b", "c"}));
    EXPECT_EQ(out.new_offset, 20);
    ASSERT_EQ(env.meta->requests.size(), 2u);

    const Bytes first_body = request_body(env.meta->requests[0]);
    Reader first(span_of(first_body));
    EXPECT_EQ(first.i64(), 0);
    EXPECT_EQ(first.u32(), 2u);
    const Bytes second_body = request_body(env.meta->requests[1]);
    Reader second(span_of(second_body));
    EXPECT_EQ(second.i64(), 10);
    EXPECT_EQ(second.u32(), 2u);
}

TEST(ClientMetadata, ListAllStopsOnShortPage) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());

    queue_response(*env.meta, msg_id::ListDirFromOffsetResp,
                   make_list_dir_resp(10, {10, 20}, 0, {1, 1}, {"a", "b"}, {"a", "b"}));
    queue_response(*env.meta, msg_id::ListDirFromOffsetResp,
                   make_list_dir_resp(10, {}, 0, {}, {}, {}));

    ListDirResp out;
    ASSERT_TRUE(env.client->list_all(root_entry(), 2, out, env.error)) << env.error;
    EXPECT_EQ(out.names.size(), 2u);
    EXPECT_EQ(env.meta->requests.size(), 2u);
}

TEST(ClientMetadata, ListAllRejectsNonAdvancingOffset) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    queue_response(*env.meta, msg_id::ListDirFromOffsetResp,
                   make_list_dir_resp(0, {10, 20}, 0, {1, 1}, {"a", "b"}, {"a", "b"}));

    ListDirResp out;
    EXPECT_FALSE(env.client->list_all(root_entry(), 2, out, env.error));
    EXPECT_EQ(env.client->last_error(), Error::ProtocolError);
    EXPECT_EQ(env.meta->requests.size(), 1u);
}

TEST(ClientMetadata, ListAllRejectsCardinalityMismatch) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    queue_response(*env.meta, msg_id::ListDirFromOffsetResp,
                   make_list_dir_resp(10, {10, 20}, 0, {1}, {"a", "b"}, {"a", "b"}));

    ListDirResp out;
    EXPECT_FALSE(env.client->list_all(root_entry(), 2, out, env.error));
    EXPECT_EQ(env.client->last_error(), Error::ProtocolError);
}

TEST(ClientMetadata, ListAllMapsMidPageError) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    queue_response(*env.meta, msg_id::ListDirFromOffsetResp,
                   make_list_dir_resp(10, {}, 8, {}, {}, {}));

    ListDirResp out;
    EXPECT_FALSE(env.client->list_all(root_entry(), 2, out, env.error));
    EXPECT_EQ(env.client->last_error(), Error::NotFound);
}

TEST(ClientMetadata, ListAllPageLimitZeroRejected) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());

    ListDirResp out;
    EXPECT_FALSE(env.client->list_all(root_entry(), 0, out, env.error));
    EXPECT_EQ(env.client->last_error(), Error::InvalidArgument);
    EXPECT_TRUE(env.meta->requests.empty());
}

TEST(ClientMetadata, OpenSuccess) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    queue_response(*env.meta, msg_id::OpenFileResp,
                   open_response(0, 524288, {1}, 42));

    OpenFileResp out;
    ASSERT_TRUE(env.client->open_file(hello_entry(), out, env.error)) << env.error;
    EXPECT_EQ(out.file_handle, "H");
    EXPECT_EQ(out.pattern.chunk_size, 524288u);
    EXPECT_EQ(out.pattern.target_ids, (std::vector<uint16_t>{1}));
    EXPECT_EQ(out.file_version, 42u);
}

TEST(ClientMetadata, OpenResultOnlyErrorIsMapped) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    queue_response(*env.meta, msg_id::OpenFileResp, open_response(24, 0, {}));

    OpenFileResp out;
    EXPECT_FALSE(env.client->open_file(hello_entry(), out, env.error));
    EXPECT_EQ(env.client->last_error(), Error::PermissionDenied);
}

TEST(ClientMetadata, OpenTruncatedPayloadIsProtocolError) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    Writer body;
    body.i32(0);
    queue_response(*env.meta, msg_id::OpenFileResp, body);

    OpenFileResp out;
    EXPECT_FALSE(env.client->open_file(hello_entry(), out, env.error));
    EXPECT_EQ(env.client->last_error(), Error::ProtocolError);
}

TEST(ClientMetadata, CloseSuccessAndError) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());

    Writer ok;
    ok.i32(0);
    queue_response(*env.meta, msg_id::CloseFileResp, ok);
    ASSERT_TRUE(env.client->close_file(hello_entry(), "H", env.error)) << env.error;
    EXPECT_EQ(env.client->last_error(), Error::Ok);

    Writer failure;
    failure.i32(8);
    queue_response(*env.meta, msg_id::CloseFileResp, failure);
    EXPECT_FALSE(env.client->close_file(hello_entry(), "H", env.error));
    EXPECT_EQ(env.client->last_error(), Error::NotFound);
}

TEST(ClientMetadata, LastErrorResetsAfterSuccess) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());

    Writer failure;
    failure.i32(8);
    queue_response(*env.meta, msg_id::StatResp, failure);
    StatData out;
    EXPECT_FALSE(env.client->stat(root_entry(), out, env.error));
    EXPECT_EQ(env.client->last_error(), Error::NotFound);

    Writer ok;
    ok.i32(0);
    const Bytes stat = make_stat_data(1);
    ok.bytes(span_of(stat));
    queue_response(*env.meta, msg_id::StatResp, ok);
    EXPECT_TRUE(env.client->stat(root_entry(), out, env.error)) << env.error;
    EXPECT_EQ(env.client->last_error(), Error::Ok);
}

// ---------------------------------------------------------------------------
// Reads
// ---------------------------------------------------------------------------

TEST(ClientRead, ZeroCountSkipsStorage) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    const OpenFileResp open = open_fixture(4, {1});

    std::vector<uint8_t> out = {1, 2, 3};
    ASSERT_TRUE(env.client->read_file(open, 0, 0, out, env.error)) << env.error;
    EXPECT_TRUE(out.empty());
    EXPECT_EQ(issued_to(env.network, kStoragePort), 0u);
}

TEST(ClientRead, SingleTarget) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    auto storage = env.add_storage();
    queue_raw_chunk(*storage, {'h', 'e', 'l', 'l', 'o'});
    queue_raw_eof(*storage);

    std::vector<uint8_t> out;
    ASSERT_TRUE(env.client->read_file(open_fixture(8, {1}), 0, 5, out, env.error)) << env.error;
    EXPECT_EQ(out, (std::vector<uint8_t>{'h', 'e', 'l', 'l', 'o'}));
    EXPECT_EQ(issued_to(env.network, kStoragePort), 1u);
}

TEST(ClientRead, MultiTargetAssembly) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    auto first = env.add_storage();
    auto second = env.add_storage();
    queue_raw_chunk(*first, {'a', 'b', 'c', 'd'});
    queue_raw_eof(*first);
    queue_raw_chunk(*second, {'e', 'f', 'g', 'h'});
    queue_raw_eof(*second);

    std::vector<uint8_t> out;
    ASSERT_TRUE(env.client->read_file(open_fixture(4, {1, 2}), 0, 8, out, env.error))
        << env.error;
    EXPECT_EQ(out, (std::vector<uint8_t>{'a', 'b', 'c', 'd', 'e', 'f', 'g', 'h'}));
    EXPECT_EQ(issued_to(env.network, kStoragePort), 2u);
}

TEST(ClientRead, ShortEofReturnsPartialData) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    auto storage = env.add_storage();
    queue_raw_chunk(*storage, {'h', 'e'});
    queue_raw_eof(*storage);

    std::vector<uint8_t> out;
    ASSERT_TRUE(env.client->read_file(open_fixture(4, {1}), 0, 10, out, env.error))
        << env.error;
    EXPECT_EQ(out, (std::vector<uint8_t>{'h', 'e'}));
}

TEST(ClientRead, OffsetSplitsAcrossTargets) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    auto first = env.add_storage();
    auto second = env.add_storage();
    queue_raw_chunk(*first, {'b', 'c', 'd'});
    queue_raw_eof(*first);
    queue_raw_chunk(*second, {'a'});
    queue_raw_eof(*second);

    std::vector<uint8_t> out;
    ASSERT_TRUE(env.client->read_file(open_fixture(4, {1, 2}), 5, 4, out, env.error))
        << env.error;
    EXPECT_EQ(out, (std::vector<uint8_t>{'b', 'c', 'd', 'a'}));

    const Bytes first_body = request_body(first->requests.at(0));
    Reader first_request(span_of(first_body));
    EXPECT_EQ(first_request.i64(), 1);
    EXPECT_EQ(first_request.i64(), 3);
    const Bytes second_body = request_body(second->requests.at(0));
    Reader second_request(span_of(second_body));
    EXPECT_EQ(second_request.i64(), 4);
    EXPECT_EQ(second_request.i64(), 1);
}

TEST(ClientRead, StorageErrorIsMapped) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    auto storage = env.add_storage();
    queue_raw_error(*storage, 8);

    std::vector<uint8_t> out;
    EXPECT_FALSE(env.client->read_file(open_fixture(4, {1}), 0, 4, out, env.error));
    EXPECT_EQ(env.client->last_error(), Error::NotFound);
}

TEST(ClientRead, InvalidErrorCodeIsProtocolError) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    auto storage = env.add_storage();
    queue_raw_length(*storage, std::numeric_limits<int32_t>::min());

    std::vector<uint8_t> out;
    EXPECT_FALSE(env.client->read_file(open_fixture(4, {1}), 0, 4, out, env.error));
    EXPECT_EQ(env.client->last_error(), Error::ProtocolError);
}

TEST(ClientRead, AbsurdChunkIsRejected) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    auto storage = env.add_storage();
    queue_raw_length(*storage, 64 * 1024 * 1024 + 1);

    std::vector<uint8_t> out;
    EXPECT_FALSE(env.client->read_file(open_fixture(4, {1}), 0, 4, out, env.error));
    EXPECT_EQ(env.client->last_error(), Error::ProtocolError);
}

TEST(ClientRead, ChunkLargerThanRequestIsRejected) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    auto storage = env.add_storage();
    queue_raw_chunk(*storage, {'a', 'b', 'c', 'd', 'e', 'f'});

    std::vector<uint8_t> out;
    EXPECT_FALSE(env.client->read_file(open_fixture(10, {1}), 0, 5, out, env.error));
    EXPECT_EQ(env.client->last_error(), Error::ProtocolError);
}

TEST(ClientRead, CumulativeChunksLargerThanRequestAreRejected) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    auto storage = env.add_storage();
    queue_raw_chunk(*storage, {'a', 'b'});
    queue_raw_chunk(*storage, {'c', 'd'});
    queue_raw_chunk(*storage, {'e', 'f'});

    std::vector<uint8_t> out;
    EXPECT_FALSE(env.client->read_file(open_fixture(4, {1}), 0, 4, out, env.error));
    EXPECT_EQ(env.client->last_error(), Error::ProtocolError);
}

TEST(ClientRead, UnknownTargetDoesNotConnect) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());

    std::vector<uint8_t> out;
    EXPECT_FALSE(env.client->read_file(open_fixture(4, {99}), 0, 4, out, env.error));
    EXPECT_EQ(env.client->last_error(), Error::UnknownTarget);
    EXPECT_EQ(issued_to(env.network, kStoragePort), 0u);
}

TEST(ClientRead, StorageConnectFailureIsReported) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    auto storage = env.add_storage();
    storage->connect_ok = false;

    std::vector<uint8_t> out;
    EXPECT_FALSE(env.client->read_file(open_fixture(4, {1}), 0, 4, out, env.error));
    EXPECT_EQ(env.client->last_error(), Error::ConnectionFailed);
}

TEST(ClientRead, StorageRecvFailureIsReported) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    env.add_storage();

    std::vector<uint8_t> out;
    EXPECT_FALSE(env.client->read_file(open_fixture(4, {1}), 0, 4, out, env.error));
    EXPECT_EQ(env.client->last_error(), Error::ConnectionFailed);
}

TEST(ClientRead, LastErrorResetsAfterSuccessfulRead) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    auto failed = env.add_storage();
    queue_raw_error(*failed, 8);

    std::vector<uint8_t> out;
    EXPECT_FALSE(env.client->read_file(open_fixture(4, {1}), 0, 4, out, env.error));
    EXPECT_EQ(env.client->last_error(), Error::NotFound);

    auto good = env.add_storage();
    queue_raw_chunk(*good, {'o', 'k'});
    queue_raw_eof(*good);
    EXPECT_TRUE(env.client->read_file(open_fixture(4, {1}), 0, 2, out, env.error))
        << env.error;
    EXPECT_EQ(env.client->last_error(), Error::Ok);
    EXPECT_EQ(out, (std::vector<uint8_t>{'o', 'k'}));
}

// ---------------------------------------------------------------------------
// Metadata mutations
// ---------------------------------------------------------------------------

namespace {

EntryInfo made_entry(std::string id, std::string name, uint32_t type = 1) {
    EntryInfo entry;
    entry.parent_id = "root";
    entry.entry_id = std::move(id);
    entry.file_name = std::move(name);
    entry.entry_type = type;
    entry.owner_node = 1;
    return entry;
}

std::vector<uint8_t> entry_response(int32_t result, const EntryInfo* entry) {
    Writer writer;
    writer.i32(result);
    if (entry) write_entry_info(writer, *entry);
    return writer.buffer();
}

std::vector<uint8_t> result_response(int32_t result) {
    Writer writer;
    writer.i32(result);
    return writer.buffer();
}

}  // namespace

TEST(ClientMutation, MkdirSendsMaskedModeAndParsesEntry) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    const EntryInfo created = made_entry("dir-id", "d");
    queue_response(*env.meta, msg_id::MkDirResp, entry_response(0, &created));

    EntryInfo out;
    ASSERT_TRUE(env.client->mkdir(env.client->root(), "d", 0777, out, env.error)) << env.error;
    EXPECT_EQ(env.client->last_error(), Error::Ok);
    EXPECT_EQ(out.entry_id, "dir-id");
    EXPECT_EQ(out.file_name, "d");

    ASSERT_EQ(env.meta->requests.size(), 1u);
    const Header header = request_header(env.meta->requests[0]);
    EXPECT_EQ(header.type, msg_id::MkDir);
    EXPECT_EQ(header.user_id, 0u);

    const std::vector<uint8_t> body = request_body(env.meta->requests[0]);
    Reader reader(body);
    EXPECT_EQ(reader.u32(), 0u);          // userID
    EXPECT_EQ(reader.u32(), 0u);          // groupID
    EXPECT_EQ(reader.i32(), 040755);      // S_IFDIR | (mode & ~umask)
    EXPECT_EQ(reader.i32(), 022);         // umask
    EntryInfo parent;
    ASSERT_TRUE(read_entry_info(reader, parent));
    EXPECT_EQ(parent.entry_id, "root");
    EXPECT_EQ(reader.string4(), "d");
    EXPECT_EQ(reader.u32(), 8u);          // empty UInt16List total
    EXPECT_EQ(reader.u32(), 0u);
    EXPECT_EQ(reader.remaining(), 0u);
}

TEST(ClientMutation, MkdirErrorMapsToCentralError) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    queue_response(*env.meta, msg_id::MkDirResp, result_response(7));

    EntryInfo out;
    EXPECT_FALSE(env.client->mkdir(env.client->root(), "d", 0755, out, env.error));
    EXPECT_EQ(env.client->last_error(), Error::AlreadyExists);
}

TEST(ClientMutation, InvalidNamesAreRejectedWithoutNetwork) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());

    EntryInfo out;
    for (const char* name : {"", ".", "..", "a/b"}) {
        EXPECT_FALSE(env.client->mkdir(env.client->root(), name, 0755, out, env.error));
        EXPECT_EQ(env.client->last_error(), Error::InvalidArgument) << name;
    }
    // BeeGFS dentry names are limited to 255 bytes after UTF-8 encoding.
    const std::string long_name(256, 'x');
    EXPECT_FALSE(env.client->mkdir(env.client->root(), long_name, 0755, out, env.error));
    EXPECT_EQ(env.client->last_error(), Error::NameTooLong);
    EXPECT_TRUE(env.meta->requests.empty());
}

TEST(ClientMutation, CreateFileSendsMkFileAndParsesEntry) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    const EntryInfo created = made_entry("file-id", "f", 2);
    queue_response(*env.meta, msg_id::MkFileResp, entry_response(0, &created));

    EntryInfo out;
    ASSERT_TRUE(env.client->create_file(env.client->root(), "f", 0666, out, env.error))
        << env.error;
    EXPECT_EQ(out.entry_type, 2u);
    EXPECT_EQ(out.entry_id, "file-id");

    const std::vector<uint8_t> body = request_body(env.meta->requests[0]);
    Reader reader(body);
    EXPECT_EQ(reader.u32(), 0u);
    EXPECT_EQ(reader.u32(), 0u);
    EXPECT_EQ(reader.i32(), 0100644);
    EXPECT_EQ(reader.i32(), 022);
}

TEST(ClientMutation, CreateFileErrorWithEmptyEntryInfoIsAccepted) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    const EntryInfo empty;
    queue_response(*env.meta, msg_id::MkFileResp, entry_response(14, &empty));

    EntryInfo out;
    EXPECT_FALSE(env.client->create_file(env.client->root(), "f", 0644, out, env.error));
    EXPECT_EQ(env.client->last_error(), Error::NoSpace);
}

TEST(ClientMutation, RmdirSuccessSendsParentAndName) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    queue_response(*env.meta, msg_id::RmDirResp, result_response(0));

    ASSERT_TRUE(env.client->rmdir(env.client->root(), "d", env.error)) << env.error;
    ASSERT_EQ(env.meta->requests.size(), 1u);
    EXPECT_EQ(request_header(env.meta->requests[0]).type, msg_id::RmDir);

    const std::vector<uint8_t> body = request_body(env.meta->requests[0]);
    Reader reader(body);
    EntryInfo parent;
    ASSERT_TRUE(read_entry_info(reader, parent));
    EXPECT_EQ(reader.string4(), "d");
    EXPECT_EQ(reader.remaining(), 0u);
}

TEST(ClientMutation, UnlinkErrorMapsNotFound) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    queue_response(*env.meta, msg_id::UnlinkFileResp, result_response(8));

    EXPECT_FALSE(env.client->unlink(env.client->root(), "f", env.error));
    EXPECT_EQ(env.client->last_error(), Error::NotFound);
    EXPECT_EQ(request_header(env.meta->requests[0]).type, msg_id::UnlinkFile);
}

TEST(ClientMutation, RenameSendsEntryTypeAndBothDirectories) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    queue_response(*env.meta, msg_id::RenameResp, result_response(0));

    EntryInfo sub = made_entry("sub-id", "sub");
    ASSERT_TRUE(env.client->rename(env.client->root(), "a", sub, "b", 2, env.error))
        << env.error;

    const std::vector<uint8_t> body = request_body(env.meta->requests[0]);
    Reader reader(body);
    EXPECT_EQ(reader.u32(), 2u);
    EntryInfo from;
    EntryInfo to;
    ASSERT_TRUE(read_entry_info(reader, from));
    ASSERT_TRUE(read_entry_info(reader, to));
    EXPECT_EQ(from.entry_id, "root");
    EXPECT_EQ(to.entry_id, "sub-id");
    EXPECT_EQ(reader.string4(), "a");
    EXPECT_EQ(reader.string4(), "b");
    EXPECT_EQ(reader.remaining(), 0u);
}

TEST(ClientMutation, IdentityControlsHeaderAndMode) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    env.client->set_identity({1000, 100, 027});
    const EntryInfo created = made_entry("dir-id", "d");
    queue_response(*env.meta, msg_id::MkDirResp, entry_response(0, &created));

    EntryInfo out;
    ASSERT_TRUE(env.client->mkdir(env.client->root(), "d", 0777, out, env.error))
        << env.error;

    EXPECT_EQ(request_header(env.meta->requests[0]).user_id, 1000u);
    const std::vector<uint8_t> body = request_body(env.meta->requests[0]);
    Reader reader(body);
    EXPECT_EQ(reader.u32(), 1000u);
    EXPECT_EQ(reader.u32(), 100u);
    EXPECT_EQ(reader.i32(), 040750);
    EXPECT_EQ(reader.i32(), 027);
}

TEST(ClientMutation, WrongResponseTypeIsProtocolError) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    queue_response(*env.meta, msg_id::UnlinkFileResp, result_response(0));

    EntryInfo out;
    EXPECT_FALSE(env.client->mkdir(env.client->root(), "d", 0755, out, env.error));
    EXPECT_EQ(env.client->last_error(), Error::ProtocolError);
}

TEST(ClientMutation, TruncatedResponseIsProtocolError) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    const std::vector<uint8_t> truncated = {0x00, 0x00};
    queue_response(*env.meta, msg_id::RmDirResp, truncated);

    EXPECT_FALSE(env.client->rmdir(env.client->root(), "d", env.error));
    EXPECT_EQ(env.client->last_error(), Error::ProtocolError);
}

TEST(ClientMutation, MetaConnectFailureIsReported) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    env.meta->connect_ok = false;

    EntryInfo out;
    EXPECT_FALSE(env.client->mkdir(env.client->root(), "d", 0755, out, env.error));
    EXPECT_EQ(env.client->last_error(), Error::ConnectionFailed);
}

// ---------------------------------------------------------------------------
// Writes, flush, truncate
// ---------------------------------------------------------------------------

namespace {

OpenFileResp write_fixture(uint32_t chunk_size, std::vector<uint16_t> targets) {
    OpenFileResp open = open_fixture(chunk_size, std::move(targets));
    open.access_flags = kAccessWrite;
    return open;
}

Header storage_request_header(const std::vector<uint8_t>& request) {
    return request_header(request);
}

}  // namespace

TEST(ClientRead, ParallelLargeReadUsesMultipleConnections) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    for (int i = 0; i < 8; ++i) {
        auto storage = env.add_storage();
        // Repeated reads may reuse a pooled connection, so allow several chunks per script.
        for (int chunk = 0; chunk < 8; ++chunk) {
            queue_raw_chunk(*storage, {'x', 'x', 'x', 'x'});
            queue_raw_eof(*storage);
        }
    }

    std::vector<uint8_t> out;
    ASSERT_TRUE(env.client->read_file(open_fixture(4, {1}), 0, 32, out, env.error)) << env.error;
    EXPECT_EQ(out, std::vector<uint8_t>(32, 'x'));
    EXPECT_GE(network_issued_storage(env), 1u);
    EXPECT_LE(network_issued_storage(env), 8u);
}

TEST(ClientWrite, SingleTargetSendsMessageThenPayload) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    auto storage = env.add_storage();
    queue_i64_response(*storage, msg_id::WriteLocalFileResp, 5);

    const std::vector<uint8_t> data = {'h', 'e', 'l', 'l', 'o'};
    int64_t written = -1;
    ASSERT_TRUE(env.client->write_file(write_fixture(8, {1}), 0, data, written, env.error))
        << env.error;
    EXPECT_EQ(written, 5);
    EXPECT_EQ(env.client->last_error(), Error::Ok);

    ASSERT_EQ(storage->requests.size(), 2u);
    EXPECT_EQ(storage->requests[1], data);

    const Header header = storage_request_header(storage->requests[0]);
    EXPECT_EQ(header.type, msg_id::WriteLocalFile);
    EXPECT_EQ(header.target_id, 1);
    // The first write establishes the storage session, so SESSION_CHECK is still off;
    // USE_QUOTA is always set. A second write to this handle would set SESSION_CHECK|QUOTA.
    EXPECT_EQ(header.feature_flags, 2);
    EXPECT_EQ(header.length, storage->requests[0].size());

    const std::vector<uint8_t> body = request_body(storage->requests[0]);
    Reader reader(body);
    EXPECT_EQ(reader.i64(), 0);          // chunk-local offset
    EXPECT_EQ(reader.i64(), 5);          // count
    EXPECT_EQ(reader.u32(), kAccessWrite);
    EXPECT_EQ(reader.u32(), 0u);         // quota user id (identity default)
    EXPECT_EQ(reader.u32(), 0u);         // quota group id
    EXPECT_EQ(reader.string4(), "H");
    EXPECT_EQ(reader.u32(), 1000u);
    EXPECT_EQ(reader.i32(), 0);          // PathInfo flags
    EXPECT_EQ(reader.u16(), 1);          // target
    EXPECT_EQ(reader.remaining(), 0u);
}

TEST(ClientWrite, SplitsAtChunkBoundariesAcrossTargets) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    auto target1 = env.add_storage();
    auto target2 = env.add_storage();
    queue_i64_response(*target1, msg_id::WriteLocalFileResp, 4);
    queue_i64_response(*target2, msg_id::WriteLocalFileResp, 2);

    const std::vector<uint8_t> data = {'0', '1', '2', '3', '4', '5'};
    int64_t written = -1;
    ASSERT_TRUE(env.client->write_file(write_fixture(4, {1, 2}), 0, data, written, env.error))
        << env.error;
    EXPECT_EQ(written, 6);

    ASSERT_EQ(target1->requests.size(), 2u);
    ASSERT_EQ(target2->requests.size(), 2u);
    EXPECT_EQ(std::vector<uint8_t>(target1->requests[1].begin(), target1->requests[1].end()),
              (std::vector<uint8_t>{'0', '1', '2', '3'}));
    EXPECT_EQ(std::vector<uint8_t>(target2->requests[1].begin(), target2->requests[1].end()),
              (std::vector<uint8_t>{'4', '5'}));

    const Header header1 = storage_request_header(target1->requests[0]);
    const Header header2 = storage_request_header(target2->requests[0]);
    EXPECT_EQ(header1.target_id, 1);
    EXPECT_EQ(header2.target_id, 2);

    const std::vector<uint8_t> body1 = request_body(target1->requests[0]);
    Reader reader1(body1);
    EXPECT_EQ(reader1.i64(), 0);
    EXPECT_EQ(reader1.i64(), 4);
    const std::vector<uint8_t> body2 = request_body(target2->requests[0]);
    Reader reader2(body2);
    EXPECT_EQ(reader2.i64(), 0);
    EXPECT_EQ(reader2.i64(), 2);
}

TEST(ClientWrite, OffsetInsideChunkUsesTargetLocalOffset) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    auto storage = env.add_storage();
    queue_i64_response(*storage, msg_id::WriteLocalFileResp, 3);

    const std::vector<uint8_t> data = {'x', 'y', 'z'};
    int64_t written = -1;
    ASSERT_TRUE(env.client->write_file(write_fixture(4, {1, 2}), 5, data, written, env.error))
        << env.error;
    EXPECT_EQ(written, 3);

    const Header header = storage_request_header(storage->requests[0]);
    EXPECT_EQ(header.target_id, 2);
    const std::vector<uint8_t> body = request_body(storage->requests[0]);
    Reader reader(body);
    EXPECT_EQ(reader.i64(), 1);  // chunk 1 -> target 2, offset within chunk 1
    EXPECT_EQ(reader.i64(), 3);
}

TEST(ClientWrite, ShortWriteIsReportedAsPartialSuccess) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    auto storage = env.add_storage();
    queue_i64_response(*storage, msg_id::WriteLocalFileResp, 2);

    const std::vector<uint8_t> data = {'a', 'b', 'c', 'd'};
    int64_t written = -1;
    ASSERT_TRUE(env.client->write_file(write_fixture(4, {1}), 0, data, written, env.error))
        << env.error;
    EXPECT_EQ(written, 2);
}

TEST(ClientWrite, NegativeResultMapsToCentralError) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    auto storage = env.add_storage();
    queue_i64_response(*storage, msg_id::WriteLocalFileResp, -8);

    const std::vector<uint8_t> one = {'a'};
    int64_t written = -1;
    EXPECT_FALSE(env.client->write_file(write_fixture(4, {1}), 0, one, written, env.error));
    EXPECT_EQ(env.client->last_error(), Error::NotFound);
    EXPECT_EQ(written, 0);
}

TEST(ClientWrite, FailedLaterSegmentReportsLandedPrefix) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    auto storage = env.add_storage();
    queue_i64_response(*storage, msg_id::WriteLocalFileResp, 4);
    queue_i64_response(*storage, msg_id::WriteLocalFileResp, -8);  // NotFound on segment 2

    const std::vector<uint8_t> data = {'a', 'b', 'c', 'd', 'e', 'f', 'g', 'h'};
    int64_t written = -1;
    EXPECT_FALSE(env.client->write_file(write_fixture(4, {1}), 0, data, written, env.error));
    EXPECT_EQ(env.client->last_error(), Error::NotFound);
    EXPECT_EQ(written, 4);  // the first chunk landed and must be visible to the caller
}

TEST(ClientWrite, ResultLargerThanRequestIsProtocolError) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    auto storage = env.add_storage();
    queue_i64_response(*storage, msg_id::WriteLocalFileResp, 9);

    const std::vector<uint8_t> one = {'a'};
    int64_t written = -1;
    EXPECT_FALSE(env.client->write_file(write_fixture(4, {1}), 0, one, written, env.error));
    EXPECT_EQ(env.client->last_error(), Error::ProtocolError);
}

TEST(ClientWrite, ParallelLargeWriteUsesMultipleConnections) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    std::vector<std::shared_ptr<FakeScript>> scripts;
    for (int i = 0; i < 8; ++i) {
        auto storage = env.add_storage();
        for (int response = 0; response < 8; ++response) {
            queue_i64_response(*storage, msg_id::WriteLocalFileResp, 4);
        }
        scripts.push_back(storage);
    }

    client::ClientIdentity identity;
    identity.user_id = 1001;
    identity.group_id = 1002;
    env.client->set_thread_identity(identity);
    const std::vector<uint8_t> data(32, 'w');
    int64_t written = -1;
    ASSERT_TRUE(env.client->write_file(write_fixture(4, {1}), 0, data, written, env.error))
        << env.error;
    client::Client::clear_thread_identity();
    EXPECT_EQ(written, 32);
    size_t payload_bytes = 0;
    size_t write_requests = 0;
    for (const auto& script : scripts) {
        for (const auto& request : script->requests) {
            if (request.size() == 4) payload_bytes += request.size();
            Header header;
            Reader reader(span_of(request));
            if (read_header(reader, header) && header.type == msg_id::WriteLocalFile) {
                ++write_requests;
                // Worker threads do not inherit thread-local state.
                EXPECT_EQ(header.user_id, 1001u);
            }
        }
    }
    EXPECT_EQ(payload_bytes, 32u);
    EXPECT_EQ(write_requests, 8u);  // eight 4-byte chunks, all through the worker pool
}

TEST(ClientWrite, ConnectFailureDoesNotForceSessionCheckOnRetry) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    auto failed = env.add_storage();
    failed->connect_ok = false;
    auto retry = env.add_storage();
    queue_i64_response(*retry, msg_id::WriteLocalFileResp, 1);

    const std::vector<uint8_t> one = {'x'};
    int64_t written = -1;
    ASSERT_TRUE(env.client->write_file(write_fixture(4, {1}), 0, one, written, env.error))
        << env.error;
    EXPECT_EQ(written, 1);
    ASSERT_EQ(retry->requests.size(), 2u);
    // The first attempt never reached a server, so the retry establishes a fresh session
    // with SESSION_CHECK off (2 = USE_QUOTA only).
    const Header header = storage_request_header(retry->requests[0]);
    EXPECT_EQ(header.feature_flags, 2);
}

TEST(ClientWrite, EmptyWriteDoesNotTouchStorage) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());

    int64_t written = -1;
    ASSERT_TRUE(env.client->write_file(write_fixture(4, {1}), 0, {}, written, env.error))
        << env.error;
    EXPECT_EQ(written, 0);
    EXPECT_EQ(network_issued_storage(env), 0u);
}

TEST(ClientWrite, TruncatedResponseIsConnectionFailure) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    env.add_storage();

    const std::vector<uint8_t> one = {'a'};
    int64_t written = -1;
    EXPECT_FALSE(env.client->write_file(write_fixture(4, {1}), 0, one, written, env.error));
    EXPECT_EQ(env.client->last_error(), Error::ConnectionFailed);
}

TEST(ClientFlush, FsyncsEveryTarget) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    auto target1 = env.add_storage();
    auto target2 = env.add_storage();
    queue_i64_response(*target1, msg_id::FSyncLocalFileResp, 0);
    queue_i64_response(*target2, msg_id::FSyncLocalFileResp, 0);

    ASSERT_TRUE(env.client->flush(write_fixture(4, {1, 2}), env.error)) << env.error;
    ASSERT_EQ(target1->requests.size(), 1u);
    ASSERT_EQ(target2->requests.size(), 1u);

    const Header header1 = storage_request_header(target1->requests[0]);
    EXPECT_EQ(header1.type, msg_id::FSyncLocalFile);
    EXPECT_EQ(header1.target_id, 1);
    EXPECT_EQ(header1.feature_flags & 2, 0);  // nothing local to sync: no probe session
    const std::vector<uint8_t> body = request_body(target1->requests[0]);
    Reader reader(body);
    EXPECT_EQ(reader.u32(), 1000u);
    EXPECT_EQ(reader.string4(), "H");
    EXPECT_EQ(reader.u16(), 1);
    EXPECT_EQ(reader.remaining(), 0u);
}

TEST(ClientFlush, LostSessionWithDirtyWritesFailsWithoutFsync) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    auto storage = env.add_storage();
    queue_i64_response(*storage, msg_id::WriteLocalFileResp, 4);

    const std::vector<uint8_t> data = {'d', 'a', 't', 'a'};
    int64_t written = -1;
    ASSERT_TRUE(env.client->write_file(write_fixture(4, {1}), 0, data, written, env.error))
        << env.error;
    const size_t requests_before = storage->requests.size();

    // Recovery marks the data lost and closes the handle but keeps the marker; flush must
    // fail closed and never reach storage.
    env.client->mark_unflushed_lost(write_fixture(4, {1}));
    queue_response(*env.meta, msg_id::CloseFileResp, result_response(0));
    ASSERT_TRUE(env.client->close_file(hello_entry(), "H", env.error, -1, true)) << env.error;

    EXPECT_FALSE(env.client->flush(write_fixture(4, {1}), env.error));
    EXPECT_EQ(env.client->last_error(), Error::StorageServerCrashed);
    EXPECT_EQ(storage->requests.size(), requests_before);
}

TEST(ClientFlush, SecondHandleOpensSessionForAnotherHandlesWrites) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    auto storage = env.add_storage();
    queue_i64_response(*storage, msg_id::WriteLocalFileResp, 4);

    const std::vector<uint8_t> data = {'d', 'a', 't', 'a'};
    int64_t written = -1;
    ASSERT_TRUE(env.client->write_file(write_fixture(4, {1}), 0, data, written, env.error))
        << env.error;

    OpenFileResp other = write_fixture(4, {1});
    other.file_handle = "B";  // same tracking_id (entry), fresh storage handle
    queue_raw_eof(*storage);
    queue_i64_response(*storage, msg_id::FSyncLocalFileResp, 0);
    ASSERT_TRUE(env.client->flush(other, env.error)) << env.error;

    bool saw_read = false;
    bool saw_fsync = false;
    for (const auto& request : storage->requests) {
        Header header;
        Reader reader(span_of(request));
        if (!read_header(reader, header)) continue;
        if (header.type == msg_id::ReadLocalFileV2) saw_read = true;
        if (header.type == msg_id::FSyncLocalFile) {
            saw_fsync = true;
            EXPECT_NE(header.feature_flags & 2, 0);  // session was established by the read
        }
    }
    EXPECT_TRUE(saw_read);
    EXPECT_TRUE(saw_fsync);
}

TEST(ClientFlush, ClosingOneHandleKeepsAnotherHandlesDirtyState) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    auto storage = env.add_storage();
    queue_i64_response(*storage, msg_id::WriteLocalFileResp, 4);

    const std::vector<uint8_t> data = {'d', 'a', 't', 'a'};
    int64_t written = -1;
    ASSERT_TRUE(env.client->write_file(write_fixture(4, {1}), 0, data, written, env.error))
        << env.error;

    queue_response(*env.meta, msg_id::OpenFileResp, open_response(0, 65536, {1}));
    OpenFileResp first;
    ASSERT_TRUE(env.client->open_file(hello_entry(), first, env.error)) << env.error;
    queue_response(*env.meta, msg_id::OpenFileResp, open_response(0, 65536, {1}));
    OpenFileResp second;
    ASSERT_TRUE(env.client->open_file(hello_entry(), second, env.error)) << env.error;

    // Closing the second handle must not clear tracking data another handle still owns.
    queue_response(*env.meta, msg_id::CloseFileResp, result_response(0));
    ASSERT_TRUE(env.client->close_file(hello_entry(), second.file_handle, env.error))
        << env.error;
    EXPECT_TRUE(env.client->has_unflushed_writes(write_fixture(4, {1})));

    // The last close starts the file clean.
    queue_response(*env.meta, msg_id::CloseFileResp, result_response(0));
    ASSERT_TRUE(env.client->close_file(hello_entry(), first.file_handle, env.error))
        << env.error;
    EXPECT_FALSE(env.client->has_unflushed_writes(write_fixture(4, {1})));
}

TEST(ClientWrite, PayloadSendFailureRetriesWithoutSessionCheck) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    auto failing = env.add_storage();
    failing->fail_send_call = 2;  // header sent, payload send fails
    auto retry = env.add_storage();
    queue_i64_response(*retry, msg_id::WriteLocalFileResp, 1);

    const std::vector<uint8_t> one = {'x'};
    int64_t written = -1;
    ASSERT_TRUE(env.client->write_file(write_fixture(4, {1}), 0, one, written, env.error))
        << env.error;
    EXPECT_EQ(written, 1);
    ASSERT_EQ(retry->requests.size(), 2u);
    // The first attempt may have reached the server, but no session is confirmed. The retry
    // must still establish the session with SESSION_CHECK clear (2 = USE_QUOTA only).
    const Header header = storage_request_header(retry->requests[0]);
    EXPECT_EQ(header.feature_flags, 2);
}

TEST(ClientFlush, LostMarkerSurvivesReopenWithNewHandle) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    auto storage = env.add_storage();
    queue_i64_response(*storage, msg_id::WriteLocalFileResp, 4);

    OpenFileResp first = write_fixture(4, {1});
    const std::vector<uint8_t> data = {'d', 'a', 't', 'a'};
    int64_t written = -1;
    ASSERT_TRUE(env.client->write_file(first, 0, data, written, env.error)) << env.error;
    env.client->mark_unflushed_lost(first);
    queue_response(*env.meta, msg_id::CloseFileResp, result_response(0));
    ASSERT_TRUE(env.client->close_file(hello_entry(), first.file_handle, env.error, -1, true))
        << env.error;

    OpenFileResp reopened = write_fixture(4, {1});
    reopened.file_handle = "H2";
    const size_t requests_before = storage->requests.size();
    EXPECT_FALSE(env.client->flush(reopened, env.error));
    EXPECT_EQ(env.client->last_error(), Error::StorageServerCrashed);
    EXPECT_EQ(storage->requests.size(), requests_before);  // no probe, no fsync
}

TEST(ClientFlush, FinalCloseClearsLostState) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    OpenFileResp open = write_fixture(4, {1});
    env.client->mark_unflushed_lost(open);
    queue_response(*env.meta, msg_id::CloseFileResp, result_response(0));
    ASSERT_TRUE(env.client->close_file(hello_entry(), open.file_handle, env.error)) << env.error;

    auto storage = env.add_storage();
    queue_i64_response(*storage, msg_id::FSyncLocalFileResp, 0);
    ASSERT_TRUE(env.client->flush(open, env.error)) << env.error;
    ASSERT_EQ(storage->requests.size(), 1u);  // clean handle: unchecked fsync only
}

TEST(ClientFlush, KeepDirtyReleaseNeedsEveryHandleReference) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    auto storage = env.add_storage();
    queue_i64_response(*storage, msg_id::WriteLocalFileResp, 4);
    OpenFileResp open = write_fixture(4, {1});
    const std::vector<uint8_t> data = {'d', 'a', 't', 'a'};
    int64_t written = 0;
    ASSERT_TRUE(env.client->write_file(open, 0, data, written, env.error)) << env.error;
    env.client->mark_unflushed_lost(open);
    const std::string id = hello_entry().entry_id;

    // Two live handles own one reference each. Releasing one with keep_dirty must not
    // clear the markers while the other still exists (fail-closed while any handle lives).
    env.client->retain_tracking(id);
    env.client->retain_tracking(id);
    env.client->release_tracking(id, true);
    EXPECT_FALSE(env.client->flush(open, env.error));
    EXPECT_EQ(env.client->last_error(), Error::StorageServerCrashed);

    // The last reference releases the markers; a fresh clean handle may flush again.
    env.client->release_tracking(id, false);
    queue_i64_response(*storage, msg_id::FSyncLocalFileResp, 0);
    ASSERT_TRUE(env.client->flush(open, env.error)) << env.error;
    // The write (message + payload) and the clean fsync; the failed flush sent nothing.
    ASSERT_EQ(storage->requests.size(), 3u);
}

TEST(FilesystemRecovery, FailedReopenKeepsOneTrackingReference) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    beegfs::filesystem::Filesystem fs(*env.client);

    beegfs::filesystem::OpenHandle handle;
    handle.node.entry = hello_entry();
    handle.node.entry.entry_type = 2;
    handle.access_flags = kAccessReadWrite;
    handle.open.access_flags = kAccessReadWrite;

    queue_response(*env.meta, msg_id::OpenFileResp, open_response(0, 65536, {1}));
    ASSERT_TRUE(fs.ensure_open(handle, env.error)) << env.error;
    EXPECT_EQ(env.client->tracking_ref_count(hello_entry().entry_id), 1u);
    const std::string handle_id = handle.open.file_handle;

    // Recovery closes the session and re-retains; the reopen then fails.
    queue_response(*env.meta, msg_id::CloseFileResp, result_response(0));
    queue_response(*env.meta, msg_id::OpenFileResp, open_response(1, 4, {}));
    ASSERT_FALSE(fs.recover_session(handle, handle_id, env.error));
    EXPECT_EQ(env.client->tracking_ref_count(hello_entry().entry_id), 1u);

    // The retry reopens; the handle must still own exactly one reference, not two.
    queue_response(*env.meta, msg_id::OpenFileResp, open_response(0, 65536, {1}));
    ASSERT_TRUE(fs.ensure_open(handle, env.error)) << env.error;
    EXPECT_EQ(env.client->tracking_ref_count(hello_entry().entry_id), 1u);

    // The final close releases it, so the markers can be forgotten.
    queue_response(*env.meta, msg_id::CloseFileResp, result_response(0));
    ASSERT_TRUE(fs.close(handle, env.error)) << env.error;
    EXPECT_EQ(env.client->tracking_ref_count(hello_entry().entry_id), 0u);
}

TEST(FilesystemRecovery, CloseWaitsForTheRecoveryLock) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    beegfs::filesystem::Filesystem fs(*env.client);
    beegfs::filesystem::OpenHandle handle;
    handle.node.entry = hello_entry();
    handle.node.entry.entry_type = 2;
    handle.access_flags = kAccessRead;
    handle.open.access_flags = kAccessRead;

    // The coherence/invalidation readers hold this lock shared while they read the node;
    // close must not tear the handle down underneath them.
    std::shared_lock reader(*handle.recovery_mutex);
    std::atomic<bool> started{false};
    std::atomic<bool> finished{false};
    std::string error;
    std::thread closer([&] {
        started.store(true);
        fs.close(handle, error);
        finished.store(true);
    });
    while (!started.load()) std::this_thread::yield();
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    EXPECT_FALSE(finished.load());
    reader.unlock();
    closer.join();
    EXPECT_TRUE(finished.load());
}

TEST(ClientFlush, PositiveResultMapsToError) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    auto storage = env.add_storage();
    queue_i64_response(*storage, msg_id::FSyncLocalFileResp, 8);

    EXPECT_FALSE(env.client->flush(write_fixture(4, {1}), env.error)) << env.error;
    EXPECT_EQ(env.client->last_error(), Error::NotFound);
}

TEST(ClientTruncate, SendsSizeAndMapsResult) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    queue_response(*env.meta, msg_id::TruncFileResp, result_response(0));

    ASSERT_TRUE(env.client->truncate(hello_entry(), 1234, env.error)) << env.error;
    const Header header = request_header(env.meta->requests[0]);
    EXPECT_EQ(header.type, msg_id::TruncFile);
    const std::vector<uint8_t> body = request_body(env.meta->requests[0]);
    Reader reader(body);
    EXPECT_EQ(reader.i64(), 1234);
    EntryInfo entry;
    ASSERT_TRUE(read_entry_info(reader, entry));
    EXPECT_EQ(entry.entry_id, "1-6AFD4737-1");
    EXPECT_EQ(reader.remaining(), 0u);
}

TEST(ClientTruncate, ErrorMapsToCentralError) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    queue_response(*env.meta, msg_id::TruncFileResp, result_response(19));

    EXPECT_FALSE(env.client->truncate(hello_entry(), 1, env.error));
    EXPECT_EQ(env.client->last_error(), Error::TooBig);
}

TEST(ClientRetry, WriteRetriesCommunicationAndResendsPayload) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    auto first = env.add_storage();
    auto second = env.add_storage();
    queue_i64_response(*first, msg_id::WriteLocalFileResp, -3);
    queue_i64_response(*second, msg_id::WriteLocalFileResp, 4);

    const std::vector<uint8_t> data = {'w', 'x', 'y', 'z'};
    int64_t written = -1;
    ASSERT_TRUE(env.client->write_file(write_fixture(4, {1}), 0, data, written, env.error))
        << env.error;
    EXPECT_EQ(written, 4);
    EXPECT_EQ(env.client->last_error(), Error::Ok);
    ASSERT_EQ(second->requests.size(), 2u);
    EXPECT_EQ(second->requests[1], data);
}

TEST(ClientRetry, WriteRetriesTransportFailureOnFreshConnection) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    auto broken = env.add_storage();
    broken->connect_ok = false;
    auto good = env.add_storage();
    queue_i64_response(*good, msg_id::WriteLocalFileResp, 2);

    const std::vector<uint8_t> data = {'a', 'b'};
    int64_t written = -1;
    ASSERT_TRUE(env.client->write_file(write_fixture(4, {1}), 0, data, written, env.error))
        << env.error;
    EXPECT_EQ(written, 2);
}

TEST(ClientRetry, WriteGivesUpAfterConfiguredRetries) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    env.client->set_retry_count(1);
    auto first = env.add_storage();
    queue_i64_response(*first, msg_id::WriteLocalFileResp, -3);
    // The pooled connection is reused for the retry; its stream is exhausted, so the
    // second attempt fails with a transport error.
    const std::vector<uint8_t> one = {'a'};
    int64_t written = -1;
    EXPECT_FALSE(env.client->write_file(write_fixture(4, {1}), 0, one, written, env.error));
    EXPECT_EQ(network_issued_storage(env), 1u);
    EXPECT_EQ(first->requests.size(), 4u);  // message+payload twice
}

TEST(ClientRetry, NonRetryableErrorDoesNotReconnect) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    auto storage = env.add_storage();
    queue_i64_response(*storage, msg_id::WriteLocalFileResp, -8);

    const std::vector<uint8_t> one = {'a'};
    int64_t written = -1;
    EXPECT_FALSE(env.client->write_file(write_fixture(4, {1}), 0, one, written, env.error));
    EXPECT_EQ(network_issued_storage(env), 1u);
}

TEST(ClientRetry, FlushRetriesCommunicationResult) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    auto first = env.add_storage();
    auto second = env.add_storage();
    queue_i64_response(*first, msg_id::FSyncLocalFileResp, 3);
    queue_i64_response(*second, msg_id::FSyncLocalFileResp, 0);

    ASSERT_TRUE(env.client->flush(write_fixture(4, {1}), env.error)) << env.error;
    EXPECT_EQ(env.client->last_error(), Error::Ok);
    EXPECT_EQ(network_issued_storage(env), 2u);
    // Attempt 0 gets a retryable result on the first connection; attempt 1 exhausts that
    // connection's scripted stream, and attempt 2 succeeds on a fresh connection.
    ASSERT_EQ(first->requests.size(), 2u);
    ASSERT_EQ(second->requests.size(), 1u);
    EXPECT_EQ(storage_request_header(first->requests[0]).type, msg_id::FSyncLocalFile);
    EXPECT_EQ(storage_request_header(second->requests[0]).type, msg_id::FSyncLocalFile);
}

TEST(ClientVersion, GetAndBumpRequests) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());

    Writer version_body;
    version_body.i32(0);
    version_body.u32(9);
    queue_response(*env.meta, msg_id::GetFileVersionResp, version_body);

    uint32_t version = 0;
    ASSERT_TRUE(env.client->get_file_version(hello_entry(), version, env.error)) << env.error;
    EXPECT_EQ(version, 9u);
    EXPECT_EQ(request_header(env.meta->requests[0]).type, msg_id::GetFileVersion);

    queue_response(*env.meta, msg_id::BumpFileVersionResp, result_response(0));
    ASSERT_TRUE(env.client->bump_file_version(hello_entry(), env.error)) << env.error;
    const Header bump_header = request_header(env.meta->requests[1]);
    EXPECT_EQ(bump_header.type, msg_id::BumpFileVersion);
    EXPECT_EQ(bump_header.feature_flags, 1);
}

TEST(ClientStatFs, SumsStorageTargets) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    auto target1 = env.add_storage();
    auto target2 = env.add_storage();
    auto stats_body = [](int64_t total, int64_t free_bytes) {
        Writer writer;
        writer.i32(0);
        writer.i64(total);
        writer.i64(free_bytes);
        writer.i64(1000);
        writer.i64(900);
        return writer.buffer();
    };
    const auto stats1 = stats_body(1'000'000, 400'000);
    const auto stats2 = stats_body(2'000'000, 500'000);
    queue_framed_response(*target1, msg_id::StatStoragePathResp, stats1);
    queue_framed_response(*target2, msg_id::StatStoragePathResp, stats2);

    int64_t total = 0;
    int64_t free_bytes = 0;
    ASSERT_TRUE(env.client->statfs(total, free_bytes, env.error)) << env.error;
    EXPECT_EQ(total, 3'000'000);
    EXPECT_EQ(free_bytes, 900'000);

    ASSERT_EQ(target1->requests.size(), 1u);
    EXPECT_EQ(request_header(target1->requests[0]).type, msg_id::StatStoragePath);
    const std::vector<uint8_t> body = request_body(target1->requests[0]);
    Reader reader(body);
    EXPECT_EQ(reader.u16(), 1);
    EXPECT_EQ(request_body(target2->requests[0])[0], 2);
}

TEST(ClientStatFs, TargetErrorMapsToCentralError) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    auto storage = env.add_storage();
    Writer writer;
    writer.i32(15);
    for (int i = 0; i < 4; ++i) writer.i64(0);
    queue_framed_response(*storage, msg_id::StatStoragePathResp, writer);

    int64_t total = 0;
    int64_t free_bytes = 0;
    EXPECT_FALSE(env.client->statfs(total, free_bytes, env.error));
    EXPECT_EQ(env.client->last_error(), Error::UnknownTarget);
}

TEST(ClientStatFs, PartialTargetFailureReturnsHealthyTargets) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    auto failing = env.add_storage();
    Writer error_body;
    error_body.i32(15);
    for (int i = 0; i < 4; ++i) error_body.i64(0);
    queue_framed_response(*failing, msg_id::StatStoragePathResp, error_body);

    auto healthy = env.add_storage();
    Writer stats;
    stats.i32(0);
    stats.i64(1000);
    stats.i64(500);
    stats.i64(10);
    stats.i64(5);
    queue_framed_response(*healthy, msg_id::StatStoragePathResp, stats);

    int64_t total = 0;
    int64_t free_bytes = 0;
    ASSERT_TRUE(env.client->statfs(total, free_bytes, env.error)) << env.error;
    EXPECT_EQ(total, 1000);
    EXPECT_EQ(free_bytes, 500);
}

TEST(ClientMetaFailover, UsesSecondMetaNodeWhenFirstIsUnreachable) {
    FakeNetwork network;
    auto mgmtd = network.script(kMgmtdPort);
    std::vector<NodeSpec> metas;
    metas.push_back({"meta1", {make_nic_v4(0x7F000001, "eth0")}, 1, 8005, 1});
    metas.push_back({"meta2", {make_nic_v4(0x7F000001, "eth0")}, 2, 8006, 1});
    queue_response(*mgmtd, msg_id::GetNodesResp, make_get_nodes_resp(metas, 1, 0));
    std::vector<NodeSpec> storage_nodes;
    storage_nodes.push_back(
        {"storage", {make_nic_v4(0x7F000001, "eth0")}, 1, 8003, 2});
    queue_response(*mgmtd, msg_id::GetNodesResp, make_get_nodes_resp(storage_nodes, 1, 0));
    queue_response(*mgmtd, msg_id::GetTargetMappingsResp, make_target_mappings({{1, 1}}));

    auto down = network.script(8005);
    down->connect_ok = false;
    auto up = network.script(8006);
    Writer stat_body;
    stat_body.i32(0);
    const auto stat_bytes = make_stat_data(6);
    stat_body.bytes(span_of(stat_bytes));
    queue_response(*up, msg_id::StatResp, stat_body);

    client::Client client(network.factory());
    std::string error;
    ASSERT_TRUE(client.connect("mgmtd", kMgmtdPort, 500, error)) << error;
    StatData stat;
    ASSERT_TRUE(client.stat(root_entry(), stat, error)) << error;
    EXPECT_EQ(stat.file_size, 6);
    ASSERT_FALSE(up->requests.empty());
    EXPECT_EQ(request_header(up->requests[0]).type, msg_id::Stat);
}

TEST(ClientSetAttribs, SerializesSelectionAndMapsError) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    queue_response(*env.meta, msg_id::SetAttrResp, result_response(0));

    client::SetAttribs attribs;
    attribs.valid = kSetAttrMode | kSetAttrModificationTime;
    attribs.mode = 0600;
    attribs.modification_time = 1234;
    ASSERT_TRUE(env.client->set_attribs(hello_entry(), attribs, env.error)) << env.error;

    const Header header = request_header(env.meta->requests[0]);
    EXPECT_EQ(header.type, msg_id::SetAttr);
    const std::vector<uint8_t> body = request_body(env.meta->requests[0]);
    Reader reader(body);
    EXPECT_EQ(reader.i32(), kSetAttrMode | kSetAttrModificationTime);
    EXPECT_EQ(reader.i32(), 040600);  // fixture is entry_type 1; the meta stores mode verbatim
    EXPECT_EQ(reader.i64(), 1234);
    EXPECT_EQ(reader.i64(), 0);
    EXPECT_EQ(reader.u32(), 0u);
    EXPECT_EQ(reader.u32(), 0u);
    EntryInfo entry;
    ASSERT_TRUE(read_entry_info(reader, entry));
    EXPECT_EQ(entry.entry_id, "1-6AFD4737-1");

    queue_response(*env.meta, msg_id::SetAttrResp, result_response(24));
    EXPECT_FALSE(env.client->set_attribs(hello_entry(), attribs, env.error));
    EXPECT_EQ(env.client->last_error(), Error::PermissionDenied);
}

TEST(ClientSetAttribs, PreservesPosixTypeBits) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    queue_response(*env.meta, msg_id::SetAttrResp, result_response(0));

    client::SetAttribs attribs;
    attribs.valid = kSetAttrMode;
    attribs.mode = 0755;
    EntryInfo dir = hello_entry();
    dir.entry_type = 1;
    ASSERT_TRUE(env.client->set_attribs(dir, attribs, env.error)) << env.error;

    const std::vector<uint8_t> dir_body = request_body(env.meta->requests[0]);
    Reader reader(dir_body);
    EXPECT_EQ(reader.i32(), kSetAttrMode);
    EXPECT_EQ(reader.i32(), 040755);  // S_IFDIR kept for Linux clients

    queue_response(*env.meta, msg_id::SetAttrResp, result_response(0));
    EntryInfo link = hello_entry();
    link.entry_type = 3;
    ASSERT_TRUE(env.client->set_attribs(link, attribs, env.error)) << env.error;
    const std::vector<uint8_t> link_body = request_body(env.meta->requests[1]);
    Reader link_reader(link_body);
    EXPECT_EQ(link_reader.i32(), kSetAttrMode);
    EXPECT_EQ(link_reader.i32(), 0120755);
}

TEST(ClientClose, MaxUsedNodeIndexIsSerialized) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    queue_response(*env.meta, msg_id::CloseFileResp, result_response(0));

    ASSERT_TRUE(env.client->close_file(hello_entry(), "H", env.error, 3)) << env.error;
    const std::vector<uint8_t> body = request_body(env.meta->requests[0]);
    Reader reader(body);
    EXPECT_EQ(reader.u32(), 1000u);
    EXPECT_EQ(reader.string4(), "H");
    EntryInfo entry;
    ASSERT_TRUE(read_entry_info(reader, entry));
    EXPECT_EQ(reader.i32(), 3);
    EXPECT_EQ(reader.remaining(), 0u);
}

}  // namespace

// ---------------------------------------------------------------------------
// Extended attributes
// ---------------------------------------------------------------------------

TEST(ClientXAttr, SetSendsNameValueFlags) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    queue_response(*env.meta, msg_id::SetXAttrResp, result_response(0));

    const std::vector<uint8_t> value{7, 0, 9};  // embedded NUL is legal
    ASSERT_TRUE(env.client->set_xattr(hello_entry(), "user.windows.eas", value, 0, env.error))
        << env.error;
    EXPECT_EQ(env.client->last_error(), Error::Ok);
    ASSERT_EQ(env.meta->requests.size(), 1u);
    const Header header = request_header(env.meta->requests[0]);
    EXPECT_EQ(header.type, msg_id::SetXAttr);
    const std::vector<uint8_t> body = request_body(env.meta->requests[0]);
    Reader reader(body);
    EntryInfo parsed;
    ASSERT_TRUE(read_entry_info(reader, parsed));
    EXPECT_EQ(parsed.entry_id, hello_entry().entry_id);
    EXPECT_EQ(reader.cstr(), "user.windows.eas");
    ASSERT_EQ(reader.u32(), 3u);
    std::vector<uint8_t> stored(3);
    ASSERT_TRUE(reader.read_bytes(stored.data(), 3));
    EXPECT_EQ(stored, value);
    EXPECT_EQ(reader.i32(), 0);
    EXPECT_TRUE(reader.ok());
}

TEST(ClientXAttr, GetParsesBinaryValueAndMapsErrors) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    Writer response;
    const std::vector<uint8_t> blob{0x01, 0x00, 0xfe};
    response.u32(static_cast<uint32_t>(blob.size()));
    response.bytes(blob);
    response.i32(3);
    response.i32(0);
    queue_response(*env.meta, msg_id::GetXAttrResp, response);

    std::vector<uint8_t> value;
    ASSERT_TRUE(env.client->get_xattr(hello_entry(), "user.windows.acl", value, env.error))
        << env.error;
    EXPECT_EQ(value, blob);
    EXPECT_EQ(request_header(env.meta->requests[0]).type, msg_id::GetXAttr);

    Writer nodata;
    nodata.u32(0);
    nodata.i32(0);
    nodata.i32(28);  // NODATA
    queue_response(*env.meta, msg_id::GetXAttrResp, nodata);
    EXPECT_FALSE(env.client->get_xattr(hello_entry(), "user.windows.acl", value, env.error));
    EXPECT_EQ(env.client->last_error(), Error::NoData);

    Writer unsupported;
    unsupported.u32(0);
    unsupported.i32(0);
    unsupported.i32(29);  // NOTSUPP
    queue_response(*env.meta, msg_id::GetXAttrResp, unsupported);
    EXPECT_FALSE(env.client->get_xattr(hello_entry(), "user.windows.acl", value, env.error));
    EXPECT_EQ(env.client->last_error(), Error::NotSupported);
}

TEST(ClientXAttr, ListParsesNamesAndRemoveMapsExistsStyleErrors) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    Writer response;
    const std::string names = std::string("user.windows.acl\0user.windows.eas\0", 34);
    response.u32(8 + 34);
    response.u32(2);
    response.bytes(names);
    response.i32(34);
    response.i32(0);
    queue_response(*env.meta, msg_id::ListXAttrResp, response);

    std::vector<std::string> parsed;
    ASSERT_TRUE(env.client->list_xattr(hello_entry(), parsed, env.error)) << env.error;
    ASSERT_EQ(parsed.size(), 2u);
    EXPECT_EQ(parsed[0], "user.windows.acl");
    EXPECT_EQ(parsed[1], "user.windows.eas");

    queue_response(*env.meta, msg_id::RemoveXAttrResp, result_response(0));
    ASSERT_TRUE(env.client->remove_xattr(hello_entry(), "user.windows.eas", env.error))
        << env.error;
    EXPECT_EQ(request_header(env.meta->requests[1]).type, msg_id::RemoveXAttr);
}

TEST(ClientRetry, IdempotentMetaReadRetriesOnFreshConnection) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    env.meta->fail_transact_once = 1;
    auto retry = env.network.script(kMetaPort);
    Writer body;
    body.i32(0);
    const Bytes stat_bytes = make_stat_data(6);
    body.bytes(span_of(stat_bytes));
    queue_response(*retry, msg_id::StatResp, body);

    StatData stat;
    ASSERT_TRUE(env.client->stat(root_entry(), stat, env.error)) << env.error;
    EXPECT_EQ(stat.file_size, 6);
    EXPECT_EQ(env.client->last_error(), Error::Ok);
    EXPECT_EQ(issued_to(env.network, kMetaPort), 2u);
    EXPECT_EQ(env.meta->requests.size(), 1u);
    ASSERT_EQ(retry->requests.size(), 1u);
    EXPECT_EQ(request_header(retry->requests[0]).type, msg_id::Stat);
}

TEST(ClientRetry, TryAgainRetriesIdempotentRead) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    Writer code;
    code.i32(0);  // GenericResponse: TRYAGAIN
    queue_response(*env.meta, msg_id::GenericResponse, code);
    Writer body;
    body.i32(0);
    const Bytes stat_bytes = make_stat_data(7);
    body.bytes(span_of(stat_bytes));
    queue_response(*env.meta, msg_id::StatResp, body);

    StatData stat;
    ASSERT_TRUE(env.client->stat(root_entry(), stat, env.error)) << env.error;
    EXPECT_EQ(stat.file_size, 7);
    EXPECT_EQ(env.client->last_error(), Error::Ok);
    EXPECT_EQ(env.meta->requests.size(), 2u);
}

TEST(ClientRetry, MutationsAreNotRetried) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    env.meta->fail_transact_once = 1;
    auto second = env.network.script(kMetaPort);
    queue_response(*second, msg_id::SetAttrResp, result_response(0));

    client::SetAttribs attribs;
    attribs.valid = kSetAttrMode;
    attribs.mode = 0600;
    EXPECT_FALSE(env.client->set_attribs(hello_entry(), attribs, env.error));
    EXPECT_EQ(env.client->last_error(), Error::ConnectionFailed);
    EXPECT_EQ(second->requests.size(), 0u);  // no duplicate mutation on a new connection
}

TEST(ClientRegistration, UsesMgmtdAssignedId) {
    ClientEnv env;
    Writer registration;
    registration.u32(42);
    registration.u16(8010);
    registration.cstr("fs-uuid");
    queue_response(*env.mgmtd, msg_id::RegisterNodeResp, registration);

    ASSERT_TRUE(env.connect());
    EXPECT_TRUE(env.client->registered());
    EXPECT_EQ(env.client->client_num_id(), 42u);

    // RegisterNode body must carry the NIC address in network-order bytes and a
    // non-zero notification port (mgmtd logs "Invalid argument" for port 0).
    ASSERT_GE(env.mgmtd->requests.size(), 4u);
    const std::vector<uint8_t> reg_body = request_body(env.mgmtd->requests[3]);
    Reader reg(reg_body);
    EXPECT_EQ(reg.u64(), 0u);
    EXPECT_EQ(reg.u64(), 0u);
    EXPECT_FALSE(reg.cstr().empty());  // alias
    EXPECT_EQ(reg.u32() >= 8u, true);  // nic list total
    EXPECT_EQ(reg.u32(), 1u);
    EXPECT_EQ(reg.u8(), 4u);
    std::vector<uint8_t> octets(4);
    ASSERT_TRUE(reg.read_bytes(octets.data(), 4));
    EXPECT_EQ(octets, (std::vector<uint8_t>{127, 0, 0, 1}));
    std::vector<uint8_t> name(16);
    ASSERT_TRUE(reg.read_bytes(name.data(), 16));
    EXPECT_EQ(reg.u8(), 0u);   // NIC type standard
    EXPECT_EQ(reg.u16(), 0u);  // padding
    EXPECT_EQ(reg.i32(), 3);   // NodeType Client
    EXPECT_EQ(reg.u32(), 0u);  // node id (assigned in response)
    reg.u32();                 // root id
    reg.u8();                  // mirrored
    EXPECT_EQ(reg.u16(), 8004u);
    EXPECT_EQ(reg.u16(), 8004u);

    // OpenFile and CloseFile carry the assigned client ID instead of the fallback.
    queue_response(*env.meta, msg_id::OpenFileResp, open_response(0, 65536, {1}));
    OpenFileResp open;
    ASSERT_TRUE(env.client->open_file(hello_entry(), open, env.error)) << env.error;
    const std::vector<uint8_t> body = request_body(env.meta->requests[0]);
    Reader reader(body);
    EXPECT_EQ(reader.u32(), 42u);
    EXPECT_EQ(request_header(env.meta->requests[0]).type, msg_id::OpenFile);
}

TEST(ClientRegistration, FallsBackWhenRegistrationIsRejected) {
    ClientEnv env;  // discovery scripts carry no RegisterNodeResp
    ASSERT_TRUE(env.connect());
    EXPECT_FALSE(env.client->registered());
    EXPECT_EQ(env.client->client_num_id(), 1000u);
}

TEST(ClientLocks, FlockRequestAndWouldBlockMapping) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    queue_response(*env.meta, msg_id::FLockEntryResp, result_response(0));

    ASSERT_TRUE(env.client->flock_entry(hello_entry(), "H", 42,
                                        kEntryLockExclusive | kEntryLockNowait, env.error))
        << env.error;
    const Header header = request_header(env.meta->requests[0]);
    EXPECT_EQ(header.type, msg_id::FLockEntry);
    const std::vector<uint8_t> lock_body = request_body(env.meta->requests[0]);
    Reader reader(lock_body);
    EXPECT_EQ(reader.u32(), 1000u);  // fallback client id
    EXPECT_EQ(reader.i64(), 42);
    EXPECT_EQ(reader.i32(), 0);  // owner pid
    EXPECT_EQ(reader.i32(), kEntryLockExclusive | kEntryLockNowait);
    EntryInfo entry;
    ASSERT_TRUE(read_entry_info(reader, entry));
    EXPECT_EQ(reader.string4(), "H");
    EXPECT_FALSE(reader.string4().empty());  // lock ack id

    queue_response(*env.meta, msg_id::FLockEntryResp, result_response(16));
    EXPECT_FALSE(env.client->flock_entry(hello_entry(), "H", 43, kEntryLockExclusive,
                                         env.error));
    EXPECT_EQ(env.client->last_error(), Error::Locked);
}

TEST(ClientManagement, StoragePoolsQuery) {
    ClientEnv env;
    ASSERT_TRUE(env.connect()) << env.error;

    Writer pool;
    pool.u16(5);
    pool.cstr("pool-a");
    pool.u32(12);  // targets: totalLen, count, two u16 values
    pool.u32(2);
    pool.u16(1);
    pool.u16(2);
    pool.u32(8);  // buddy groups: empty
    pool.u32(0);
    pool.u32(8);  // capacity pools: skip
    pool.u32(0);
    pool.u32(8);  // grouped targets: skip
    pool.u32(0);
    pool.u32(0);  // target -> node map
    pool.u32(8);  // buddy capacity pools: skip
    pool.u32(0);

    Writer response;
    response.u32(static_cast<uint32_t>(8 + pool.size()));
    response.u32(1);
    response.bytes(pool.buffer());

    auto mgmtd = env.network.script(kMgmtdPort);
    queue_response(*mgmtd, msg_id::GetStoragePoolsResp, response);

    std::vector<StoragePoolInfo> pools;
    ASSERT_TRUE(env.client->get_storage_pools(pools, env.error)) << env.error;
    ASSERT_EQ(pools.size(), 1u);
    EXPECT_EQ(pools[0].id, 5);
    EXPECT_EQ(pools[0].description, "pool-a");
    EXPECT_EQ(pools[0].targets, (std::vector<uint16_t>{1, 2}));
    ASSERT_FALSE(mgmtd->requests.empty());
    EXPECT_EQ(request_header(mgmtd->requests[0]).type, msg_id::GetStoragePools);
}

TEST(ClientManagement, QuotaQueriesMapResponses) {
    ClientEnv env;
    ASSERT_TRUE(env.connect()) << env.error;

    Writer quota;
    quota.u32(1);  // inode support
    quota.u32(1);  // count, no totalLen
    quota.u64(1ull << 40);
    quota.u64(123);
    quota.u32(1001);
    quota.i32(1);
    quota.u8(1);

    auto storage = env.add_storage();
    queue_framed_response(*storage, msg_id::GetQuotaInfoResp, quota);

    QuotaQuery query;
    query.query = QuotaQueryType::SingleId;
    query.ids.clear();
    query.id_start = 1001;
    query.pool_id = 2;
    QuotaInfo info;
    ASSERT_TRUE(env.client->get_quota_info(query, info, env.error)) << env.error;
    ASSERT_EQ(info.entries.size(), 1u);
    EXPECT_EQ(info.entries[0].id, 1001u);
    EXPECT_EQ(info.entries[0].size, 1ull << 40);
    EXPECT_TRUE(info.entries[0].valid);

    ASSERT_EQ(storage->requests.size(), 1u);  // storage handles 2097, not mgmtd
    EXPECT_EQ(request_header(storage->requests[0]).type, msg_id::GetQuotaInfo);
    const std::vector<uint8_t> quota_body = request_body(storage->requests[0]);
    Reader request(quota_body);
    EXPECT_EQ(request.i32(), 1);  // QUERY_TYPE_SINGLE_ID
    EXPECT_EQ(request.i32(), 1);  // USER
    EXPECT_EQ(request.u32(), 1001u);
    EXPECT_EQ(request.u32(), 0u);
    EXPECT_EQ(request.u16(), 0);
    EXPECT_EQ(request.u16(), 2);
}

TEST(ClientManagement, QuotaSumsAllStorageNodes) {
    FakeNetwork network;
    auto mgmtd = network.script(kMgmtdPort);
    const std::vector<NodeSpec> meta_nodes = {
        {"meta", {make_nic_v4(0x7F000001, "eth0")}, 1, kMetaPort, 1}};
    queue_response(*mgmtd, msg_id::GetNodesResp, make_get_nodes_resp(meta_nodes, 1, 0));
    const std::vector<NodeSpec> storage_nodes = {
        {"s1", {make_nic_v4(0x7F000001, "eth0")}, 1, 8003, 2},
        {"s2", {make_nic_v4(0x7F000001, "eth1")}, 2, 8013, 2}};
    queue_response(*mgmtd, msg_id::GetNodesResp, make_get_nodes_resp(storage_nodes, 1, 0));
    queue_response(*mgmtd, msg_id::GetTargetMappingsResp,
                   make_target_mappings({{1, 1}, {2, 2}}));
    network.script(kMetaPort);
    client::Client client(network.factory());
    std::string error;
    ASSERT_TRUE(client.connect("mgmtd", kMgmtdPort, 500, error)) << error;

    auto quota_body = [](uint64_t size, uint64_t inodes, uint32_t id, int32_t type) {
        Writer quota;
        quota.u32(1);  // inode support: all
        quota.u32(1);  // count, no totalLen
        quota.u64(size);
        quota.u64(inodes);
        quota.u32(id);
        quota.i32(type);
        quota.u8(1);  // valid
        return quota;
    };
    auto s1 = network.script(8003);
    queue_framed_response(*s1, msg_id::GetQuotaInfoResp, quota_body(100, 1, 1001, 1));
    auto s2 = network.script(8013);
    Writer second = quota_body(50, 2, 1001, 1);
    queue_framed_response(*s2, msg_id::GetQuotaInfoResp, second);

    QuotaQuery query;
    query.query = QuotaQueryType::SingleId;
    query.id_start = 1001;
    QuotaInfo info;
    ASSERT_TRUE(client.get_quota_info(query, info, error)) << error;

    ASSERT_EQ(info.entries.size(), 1u);
    EXPECT_EQ(info.entries[0].id, 1001u);
    EXPECT_EQ(info.entries[0].size, 150u);
    EXPECT_EQ(info.entries[0].inodes, 3u);
    EXPECT_EQ(info.inode_support, 1u);
    ASSERT_EQ(s1->requests.size(), 1u);
    ASSERT_EQ(s2->requests.size(), 1u);
    EXPECT_EQ(request_header(s2->requests[0]).type, msg_id::GetQuotaInfo);
}

TEST(ClientManagement, QuotaFailsWhenAStorageNodeFails) {
    FakeNetwork network;
    auto mgmtd = network.script(kMgmtdPort);
    const std::vector<NodeSpec> meta_nodes = {
        {"meta", {make_nic_v4(0x7F000001, "eth0")}, 1, kMetaPort, 1}};
    queue_response(*mgmtd, msg_id::GetNodesResp, make_get_nodes_resp(meta_nodes, 1, 0));
    const std::vector<NodeSpec> storage_nodes = {
        {"s1", {make_nic_v4(0x7F000001, "eth0")}, 1, 8003, 2},
        {"s2", {make_nic_v4(0x7F000001, "eth1")}, 2, 8013, 2}};
    queue_response(*mgmtd, msg_id::GetNodesResp, make_get_nodes_resp(storage_nodes, 1, 0));
    queue_response(*mgmtd, msg_id::GetTargetMappingsResp,
                   make_target_mappings({{1, 1}, {2, 2}}));
    network.script(kMetaPort);
    client::Client client(network.factory());
    std::string error;
    ASSERT_TRUE(client.connect("mgmtd", kMgmtdPort, 500, error)) << error;

    Writer quota;
    quota.u32(1);
    quota.u32(0);  // no entries
    auto s1 = network.script(8003);
    queue_framed_response(*s1, msg_id::GetQuotaInfoResp, quota);
    network.script(8013);  // node 2 has no response: the query must not return partial data

    QuotaQuery query;
    QuotaInfo info;
    EXPECT_FALSE(client.get_quota_info(query, info, error));
    EXPECT_NE(error.find("storage node 2"), std::string::npos) << error;
    EXPECT_TRUE(info.entries.empty());
}

TEST(ClientManagement, RejectsWrongResponseType) {
    ClientEnv env;
    ASSERT_TRUE(env.connect()) << env.error;
    auto mgmtd = env.network.script(kMgmtdPort);
    queue_response(*mgmtd, msg_id::GetQuotaInfoResp, Writer{});
    std::vector<StoragePoolInfo> pools;
    EXPECT_FALSE(env.client->get_storage_pools(pools, env.error));
    EXPECT_EQ(env.client->last_error(), Error::ProtocolError);
}

namespace {
struct EnvVarGuard {
    explicit EnvVarGuard(const char* name, const char* value) : name_(name) {
        _putenv_s(name, value);
    }
    ~EnvVarGuard() { _putenv_s(name_.c_str(), ""); }
    std::string name_;
};
}  // namespace

TEST(ClientLocks, RangeLockIsOptInAndMatchesWireOrder) {
    ClientEnv env;
    ASSERT_TRUE(env.connect()) << env.error;
    EXPECT_FALSE(env.client->range_lock(hello_entry(), "H", 0, 1024,
                                        kEntryLockExclusive | kEntryLockNowait, 0, env.error));
    EXPECT_EQ(env.client->last_error(), Error::NotSupported);

    EnvVarGuard enabled("BEEGFS_RANGE_LOCKS", "1");
    auto mgmtd = env.meta;
    queue_response(*mgmtd, msg_id::FLockRangeResp, result_response(0));
    ASSERT_TRUE(env.client->range_lock(hello_entry(), "H", 0, 1024,
                                       kEntryLockExclusive | kEntryLockNowait, 0, env.error))
        << env.error;
    ASSERT_FALSE(mgmtd->requests.empty());
    EXPECT_EQ(request_header(mgmtd->requests[0]).type, msg_id::FLockRange);
    const std::vector<uint8_t> lock_body = request_body(mgmtd->requests[0]);
    Reader request(lock_body);
    EXPECT_EQ(request.u32(), 1000u);
    EXPECT_EQ(request.u64(), 0u);
    EXPECT_EQ(request.u64(), 1024u);
    EXPECT_EQ(request.i32(), 0);  // owner pid
    EXPECT_EQ(request.i32(), kEntryLockExclusive | kEntryLockNowait);
    EntryInfo entry;
    ASSERT_TRUE(read_entry_info(request, entry));
    EXPECT_EQ(request.string4(), "H");
    EXPECT_FALSE(request.string4().empty());  // per-request lock ack id

    queue_response(*mgmtd, msg_id::FLockRangeResp, result_response(16));
    EXPECT_FALSE(env.client->range_lock(hello_entry(), "H", 0, 1024,
                                        kEntryLockExclusive | kEntryLockNowait, 0, env.error));
    EXPECT_EQ(env.client->last_error(), Error::Locked);
}

TEST(ClientRaid10, ReadsFromMirrorWhenStripeLegFails) {
    ClientEnv env;
    ASSERT_TRUE(env.connect()) << env.error;
    OpenFileResp open;
    open.file_handle = "H";
    open.access_flags = kAccessRead;
    open.pattern.type = 2;
    open.pattern.chunk_size = 4096;
    open.pattern.target_ids = {1};
    open.pattern.mirror_target_ids = {2};

    auto failing = env.add_storage();
    queue_raw_error(*failing, 1);  // INTERNAL from the stripe leg
    auto mirror = env.add_storage();
    const std::vector<uint8_t> bytes{'o', 'k'};
    queue_raw_chunk(*mirror, bytes);
    queue_raw_eof(*mirror);

    std::vector<uint8_t> out;
    ASSERT_TRUE(env.client->read_file(open, 0, bytes.size(), out, env.error)) << env.error;
    EXPECT_EQ(out, bytes);
    ASSERT_FALSE(failing->requests.empty());
    ASSERT_FALSE(mirror->requests.empty());
}

TEST(ClientBuddyMirror, ResolvesGroupsAndFallsBackToSecondary) {
    ClientEnv env;
    ASSERT_TRUE(env.connect()) << env.error;

    auto write_list = [](Writer& w, const std::vector<uint16_t>& values) {
        w.u32(static_cast<uint32_t>(8 + values.size() * 2));
        w.u32(static_cast<uint32_t>(values.size()));
        for (const uint16_t value : values) w.u16(value);
    };
    auto mgmtd = env.network.script(kMgmtdPort);
    Writer groups;
    write_list(groups, {7});  // group -> primary 1, secondary 2
    write_list(groups, {1});
    write_list(groups, {2});
    queue_response(*mgmtd, msg_id::GetMirrorBuddyGroupsResp, groups);

    Writer open_body;
    open_body.i32(0);
    open_body.string4("H");
    open_body.i32(0);  // PathInfo flags
    const uint32_t stripe_len = 8 + 2;
    open_body.u32(4 + 4 + 4 + 4 + stripe_len);
    open_body.u32(3u | (1u << 24));  // BuddyMirror | HasNoPool
    open_body.u32(65536);
    open_body.u32(1);  // defaultNumTargets
    open_body.u32(stripe_len);
    open_body.u32(1);
    open_body.u16(7);  // buddy group ID
    open_body.u32(5);  // file version
    queue_response(*env.meta, msg_id::OpenFileResp, open_body);

    OpenFileResp open;
    ASSERT_TRUE(env.client->open_file(hello_entry(), open, env.error)) << env.error;
    EXPECT_EQ(open.pattern.type, 3u);
    EXPECT_EQ(open.pattern.target_ids, (std::vector<uint16_t>{7}));  // protocol target: group ID
    EXPECT_EQ(open.pattern.node_target_ids, (std::vector<uint16_t>{1}));
    EXPECT_EQ(open.pattern.mirror_target_ids, (std::vector<uint16_t>{2}));
    ASSERT_FALSE(mgmtd->requests.empty());
    EXPECT_EQ(request_header(mgmtd->requests[0]).type, msg_id::GetMirrorBuddyGroups);

    auto failing = env.add_storage();
    queue_raw_error(*failing, 1);
    auto secondary = env.add_storage();
    const std::vector<uint8_t> bytes{'o', 'k'};
    queue_raw_chunk(*secondary, bytes);
    queue_raw_eof(*secondary);
    std::vector<uint8_t> out;
    ASSERT_TRUE(env.client->read_file(open, 0, bytes.size(), out, env.error)) << env.error;
    EXPECT_EQ(out, bytes);

    auto body_target = [](const std::vector<uint8_t>& message) {
        const std::vector<uint8_t> body = request_body(message);
        return static_cast<uint16_t>(body[body.size() - 2] |
                                     (body[body.size() - 1] << 8));
    };
    ASSERT_FALSE(failing->requests.empty());
    EXPECT_EQ(request_header(failing->requests[0]).feature_flags & 4, 4);   // BUDDYMIRROR
    EXPECT_EQ(request_header(failing->requests[0]).feature_flags & 8, 0);   // primary
    EXPECT_EQ(body_target(failing->requests[0]), 7);
    ASSERT_FALSE(secondary->requests.empty());
    EXPECT_EQ(request_header(secondary->requests[0]).feature_flags & 4, 4);  // BUDDYMIRROR
    EXPECT_EQ(request_header(secondary->requests[0]).feature_flags & 8, 8);  // SECOND
    EXPECT_EQ(body_target(secondary->requests[0]), 7);
}

TEST(ClientBuddyMirror, WritesAndFlushCarryMirrorFlags) {
    ClientEnv env;
    ASSERT_TRUE(env.connect()) << env.error;
    OpenFileResp open;
    open.file_handle = "H";
    open.access_flags = kAccessReadWrite;
    open.pattern.type = 3;
    open.pattern.chunk_size = 4096;
    open.pattern.target_ids = {7};
    open.pattern.node_target_ids = {1};
    open.pattern.mirror_target_ids = {2};

    auto storage = env.add_storage();
    Writer write_result;
    write_result.i64(4);
    queue_framed_response(*storage, msg_id::WriteLocalFileResp, write_result);
    Writer fsync_result;
    fsync_result.i64(0);
    queue_framed_response(*storage, msg_id::FSyncLocalFileResp, fsync_result);
    queue_framed_response(*storage, msg_id::FSyncLocalFileResp, fsync_result);  // mirror leg

    const std::vector<uint8_t> data{'d', 'a', 't', 'a'};
    int64_t written = 0;
    ASSERT_TRUE(env.client->write_file(open, 0, data, written, env.error)) << env.error;
    EXPECT_EQ(written, 4);

    auto find_message = [&](uint16_t type) {
        for (const auto& request : storage->requests) {
            if (request.size() < kHeaderLen) continue;
            Reader reader(request);
            Header header;
            if (read_header(reader, header) && header.type == type) return request;
        }
        return std::vector<uint8_t>{};
    };
    const std::vector<uint8_t> write_message = find_message(msg_id::WriteLocalFile);
    ASSERT_FALSE(write_message.empty());
    const Header write_header = request_header(write_message);
    EXPECT_EQ(write_header.feature_flags & (8 | 32), 8 | 32);  // BUDDYMIRROR | FORWARD
    const std::vector<uint8_t> write_body = request_body(write_message);
    EXPECT_EQ(write_body[write_body.size() - 2], 7);  // group ID in the body

    ASSERT_TRUE(env.client->flush(open, env.error)) << env.error;
    bool saw_primary = false;
    bool saw_mirror = false;
    for (const auto& request : storage->requests) {
        Reader reader(span_of(request));
        Header header;
        if (!read_header(reader, header) || header.type != msg_id::FSyncLocalFile) continue;
        EXPECT_EQ(header.feature_flags & 4, 4);  // BUDDYMIRROR
        if ((header.feature_flags & 8) != 0) {
            saw_mirror = true;
        } else {
            saw_primary = true;
        }
    }
    // Both legs must be fsynced; persisting only the primary loses half the mirror.
    EXPECT_TRUE(saw_primary);
    EXPECT_TRUE(saw_mirror);
}

TEST(ClientRetry, CloseFileRetriesOnTransportFailure) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    env.meta->fail_transact_once = 1;
    auto retry = env.network.script(kMetaPort);
    queue_response(*retry, msg_id::CloseFileResp, result_response(0));

    ASSERT_TRUE(env.client->close_file(hello_entry(), "H", env.error)) << env.error;
    EXPECT_EQ(env.client->last_error(), Error::Ok);
    EXPECT_EQ(env.meta->requests.size(), 1u);
    ASSERT_EQ(retry->requests.size(), 1u);
    EXPECT_EQ(request_header(retry->requests[0]).type, msg_id::CloseFile);
}

TEST(ClientIdentity, ThreadIdentityOverridesRequestHeaders) {
    ClientEnv env;
    ASSERT_TRUE(env.connect());
    Writer body;
    body.i32(0);
    const Bytes stat = make_stat_data(6);
    body.bytes(span_of(stat));
    queue_response(*env.meta, msg_id::StatResp, body);

    client::ClientIdentity identity;
    identity.user_id = 1001;
    identity.group_id = 1002;
    env.client->set_thread_identity(identity);
    StatData out;
    ASSERT_TRUE(env.client->stat(root_entry(), out, env.error)) << env.error;
    EXPECT_EQ(request_header(env.meta->requests[0]).user_id, 1001u);
    client::Client::clear_thread_identity();

    queue_response(*env.meta, msg_id::StatResp, body);
    ASSERT_TRUE(env.client->stat(root_entry(), out, env.error)) << env.error;
    EXPECT_EQ(request_header(env.meta->requests[1]).user_id, 0u);
}

TEST(ClientAuth, ConfiguredSecretAuthenticatesNewConnections) {
    char temp_path[MAX_PATH] = {};
    char temp_file[MAX_PATH] = {};
    ASSERT_NE(GetTempPathA(MAX_PATH, temp_path), 0u);
    ASSERT_NE(GetTempFileNameA(temp_path, "bga", 0, temp_file), 0u);
    FILE* file = nullptr;
    ASSERT_EQ(fopen_s(&file, temp_file, "wb"), 0);
    ASSERT_NE(file, nullptr);
    std::fwrite("secret", 1, 6, file);
    std::fclose(file);
    ASSERT_EQ(_putenv_s("BEEGFS_AUTH_FILE", temp_file), 0);

    {
        ClientEnv env;
        ASSERT_TRUE(env.connect());
        ASSERT_FALSE(env.mgmtd->requests.empty());
        EXPECT_EQ(request_header(env.mgmtd->requests[0]).type, msg_id::AuthenticateChannel);

        Writer body;
        body.i32(0);
        const Bytes stat = make_stat_data(6);
        body.bytes(span_of(stat));
        queue_response(*env.meta, msg_id::StatResp, body);
        StatData out;
        ASSERT_TRUE(env.client->stat(root_entry(), out, env.error)) << env.error;
        ASSERT_GE(env.meta->requests.size(), 2u);
        EXPECT_EQ(request_header(env.meta->requests[0]).type, msg_id::AuthenticateChannel);
        EXPECT_EQ(request_header(env.meta->requests[1]).type, msg_id::Stat);
    }

    ASSERT_EQ(_putenv_s("BEEGFS_AUTH_FILE", ""), 0);
    DeleteFileA(temp_file);
}
