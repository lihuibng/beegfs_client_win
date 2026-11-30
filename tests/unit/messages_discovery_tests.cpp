#include "support/wire_builders.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace beegfs::protocol;
using namespace beegfs::test;

GetNodesResp parse_nodes(const Bytes& bytes) {
    Reader reader(span_of(bytes));
    GetNodesResp response;
    EXPECT_TRUE(parse_get_nodes_resp(reader, response));
    return response;
}

}  // namespace

TEST(GetNodes, EmptyNodeList) {
    const Bytes bytes = make_get_nodes_resp({}, 1, 0);
    Reader reader(span_of(bytes));
    GetNodesResp response;
    ASSERT_TRUE(parse_get_nodes_resp(reader, response));
    EXPECT_TRUE(reader.ok());
    EXPECT_TRUE(response.nodes.empty());
    EXPECT_EQ(response.root_num_id, 1u);
    EXPECT_EQ(response.root_is_mirrored, 0);
}

TEST(GetNodes, SingleIpv4Node) {
    NodeSpec node;
    node.alias = "m";
    node.nics.push_back(make_nic_v4(0x01020304, "eth0"));
    node.id = 7;
    node.port = 8005;      // TCP
    node.port_udp = 8004;  // UDP
    node.type = static_cast<uint8_t>(NodeType::Meta);

    const Bytes bytes = make_get_nodes_resp({node}, 1, 0);
    Reader reader(span_of(bytes));
    GetNodesResp response;
    ASSERT_TRUE(parse_get_nodes_resp(reader, response));
    ASSERT_EQ(response.nodes.size(), 1u);
    EXPECT_EQ(response.nodes[0].alias, "m");
    EXPECT_EQ(response.nodes[0].id, 7u);
    EXPECT_EQ(response.nodes[0].port, 8005);      // wire order: UDP then TCP
    EXPECT_EQ(response.nodes[0].port_udp, 8004);
    EXPECT_EQ(response.nodes[0].node_type, 1);
    ASSERT_EQ(response.nodes[0].nics.size(), 1u);
    EXPECT_EQ(response.nodes[0].nics[0].protocol, 4);
    EXPECT_EQ(response.nodes[0].nics[0].ipv4, 0x01020304u);
    EXPECT_EQ(response.nodes[0].nics[0].name, "eth0");
    EXPECT_EQ(response.nodes[0].nics[0].type, 0);
    EXPECT_EQ(response.root_num_id, 1u);
}

TEST(GetNodes, MultipleNodesAndNics) {
    NodeSpec meta;
    meta.alias = "meta";
    meta.nics = {make_nic_v4(0x01020304, "eth0"), make_nic_v4(0x05060708, "eth1", 2)};
    meta.id = 1;
    meta.port = 8005;
    meta.type = 1;

    NodeSpec storage;
    storage.alias = "storage";
    storage.nics = {make_nic_v4(0x6400A8C0, "eno1")};
    storage.id = 2;
    storage.port = 8003;
    storage.type = 2;

    const Bytes bytes = make_get_nodes_resp({meta, storage}, 1, 0);
    GetNodesResp response = parse_nodes(bytes);
    ASSERT_EQ(response.nodes.size(), 2u);
    EXPECT_EQ(response.nodes[0].alias, "meta");
    EXPECT_EQ(response.nodes[0].nics.size(), 2u);
    EXPECT_EQ(response.nodes[1].alias, "storage");
    EXPECT_EQ(response.nodes[1].id, 2u);
    EXPECT_EQ(response.nodes[1].node_type, 2);
}

TEST(GetNodes, Ipv6Nic) {
    NodeSpec node;
    node.alias = "v6";
    std::array<uint8_t, 16> address = {0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
                                       0, 0, 0, 0, 0, 0, 0, 1};
    node.nics.push_back(make_nic(6, 0, address, "eth0"));
    node.id = 3;
    node.port = 8005;
    node.type = 1;

    GetNodesResp response = parse_nodes(make_get_nodes_resp({node}, 1, 0));
    ASSERT_EQ(response.nodes.size(), 1u);
    ASSERT_EQ(response.nodes[0].nics.size(), 1u);
    EXPECT_EQ(response.nodes[0].nics[0].protocol, 6);
    EXPECT_TRUE(response.nodes[0].nics[0].ipv6 == address);
}

TEST(GetNodes, FifteenByteNameAndIgnoredSixteenthByte) {
    beegfs::protocol::Writer nic;
    nic.u8(4);
    nic.u32(0x01020304);
    const char name[15] = {'a', 'b', 'c', 'd', 'e', 'f', 'g', 'h',
                           'i', 'j', 'k', 'l', 'm', 'n', 'o'};
    nic.bytes(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(name), 15));
    nic.u8(0xFF);  // ignored 16th name byte
    nic.u8(0);
    nic.u16(0);

    beegfs::protocol::Writer writer;
    writer.u32(1);
    writer.cstr("m");
    writer.u32(8 + static_cast<uint32_t>(nic.size()));
    writer.u32(1);
    writer.bytes(span_of(nic.buffer()));
    writer.u32(1);
    writer.u16(8005);
    writer.u16(8005);
    writer.u8(1);
    writer.u32(1);
    writer.u8(0);

    Reader reader(span_of(writer.buffer()));
    GetNodesResp response;
    ASSERT_TRUE(parse_get_nodes_resp(reader, response));
    ASSERT_EQ(response.nodes.size(), 1u);
    ASSERT_EQ(response.nodes[0].nics.size(), 1u);
    EXPECT_EQ(response.nodes[0].nics[0].name.size(), 15u);
    EXPECT_EQ(response.nodes[0].nics[0].name, "abcdefghijklmno");
}

TEST(GetNodes, InvalidNicProtocol) {
    beegfs::protocol::Writer nic;
    nic.u8(5);
    nic.u32(0);
    nic.bytes(std::span<const uint8_t>());
    nic.u8(0);
    nic.u8(0);
    nic.u16(0);

    beegfs::protocol::Writer writer;
    writer.u32(1);
    writer.cstr("m");
    writer.u32(8 + static_cast<uint32_t>(nic.size()));
    writer.u32(1);
    writer.bytes(span_of(nic.buffer()));
    writer.u32(1);
    writer.u16(8005);
    writer.u16(8005);
    writer.u8(1);
    writer.u32(1);
    writer.u8(0);

    Reader reader(span_of(writer.buffer()));
    GetNodesResp response;
    EXPECT_FALSE(parse_get_nodes_resp(reader, response));
}

TEST(GetNodes, NicListTotalTooSmall) {
    beegfs::protocol::Writer writer;
    writer.u32(1);
    writer.cstr("m");
    writer.u32(3);
    writer.u32(0);
    writer.u32(1);
    writer.u16(8005);
    writer.u16(8005);
    writer.u8(1);
    writer.u32(1);
    writer.u8(0);

    Reader reader(span_of(writer.buffer()));
    GetNodesResp response;
    EXPECT_FALSE(parse_get_nodes_resp(reader, response));
}

TEST(GetNodes, CountBeyondData) {
    NodeSpec node;
    node.alias = "m";
    node.nics.push_back(make_nic_v4(0x01020304, "eth0"));
    node.id = 1;
    node.port = 8005;
    node.type = 1;

    beegfs::protocol::Writer writer;
    writer.u32(2);
    write_node(writer, node);
    writer.u32(1);
    writer.u8(0);

    Reader reader(span_of(writer.buffer()));
    GetNodesResp response;
    EXPECT_FALSE(parse_get_nodes_resp(reader, response));
}

TEST(GetNodes, HugeCountFailsFast) {
    beegfs::protocol::Writer writer;
    writer.u32(0xFFFFFFFFu);
    Reader reader(span_of(writer.buffer()));
    GetNodesResp response;
    EXPECT_FALSE(parse_get_nodes_resp(reader, response));
}

TEST(GetNodes, TruncatedPrefixes) {
    NodeSpec node;
    node.alias = "m";
    node.nics.push_back(make_nic_v4(0x01020304, "eth0"));
    node.id = 1;
    node.port = 8005;
    node.type = 1;
    const Bytes bytes = make_get_nodes_resp({node}, 1, 0);

    for (size_t n = 0; n < bytes.size(); ++n) {
        Reader reader(bytes.data(), n);
        GetNodesResp response;
        EXPECT_FALSE(parse_get_nodes_resp(reader, response)) << "prefix=" << n;
    }
}

TEST(GetNodes, TrailingBytesLeftUnconsumed) {
    NodeSpec node;
    node.alias = "m";
    node.nics.push_back(make_nic_v4(0x01020304, "eth0"));
    node.id = 1;
    node.port = 8005;
    node.type = 1;
    Bytes bytes = make_get_nodes_resp({node}, 1, 0);
    bytes.push_back(0xAA);

    Reader reader(span_of(bytes));
    GetNodesResp response;
    ASSERT_TRUE(parse_get_nodes_resp(reader, response));
    EXPECT_EQ(reader.remaining(), 1u);
}

TEST(TargetMappings, Empty) {
    const Bytes bytes = make_target_mappings({});
    Reader reader(span_of(bytes));
    std::vector<TargetMapping> mappings;
    EXPECT_TRUE(parse_target_mappings_resp(reader, mappings));
    EXPECT_TRUE(mappings.empty());
}

TEST(TargetMappings, Multiple) {
    const Bytes bytes = make_target_mappings({{1, 1}, {2, 3}});
    Reader reader(span_of(bytes));
    std::vector<TargetMapping> mappings;
    ASSERT_TRUE(parse_target_mappings_resp(reader, mappings));
    ASSERT_EQ(mappings.size(), 2u);
    EXPECT_EQ(mappings[0].target_id, 1);
    EXPECT_EQ(mappings[0].node_id, 1u);
    EXPECT_EQ(mappings[1].target_id, 2);
    EXPECT_EQ(mappings[1].node_id, 3u);
}

TEST(TargetMappings, TruncatedPrefixes) {
    const Bytes bytes = make_target_mappings({{1, 1}, {2, 3}});
    for (size_t n = 0; n < bytes.size(); ++n) {
        Reader reader(bytes.data(), n);
        std::vector<TargetMapping> mappings;
        EXPECT_FALSE(parse_target_mappings_resp(reader, mappings)) << "prefix=" << n;
    }
}

TEST(TargetMappings, CountBeyondData) {
    beegfs::protocol::Writer writer;
    writer.u32(2);
    writer.u16(1);
    writer.u32(1);
    Reader reader(span_of(writer.buffer()));
    std::vector<TargetMapping> mappings;
    EXPECT_FALSE(parse_target_mappings_resp(reader, mappings));
}

TEST(TargetMappings, HugeCountFailsFast) {
    beegfs::protocol::Writer writer;
    writer.u32(0xFFFFFFFFu);
    Reader reader(span_of(writer.buffer()));
    std::vector<TargetMapping> mappings;
    EXPECT_FALSE(parse_target_mappings_resp(reader, mappings));
}
