// Live M2 smoke test: product protocol/transport libraries against 192.0.2.10.
// Requires the lab server; not registered with CTest.

#include "beegfs/protocol/messages.h"
#include "beegfs/transport/tcp_connection.h"

#include <cstdio>
#include <string>

using namespace beegfs;

int main(int argc, char** argv) {
    const char* host = argc > 1 ? argv[1] : "192.0.2.10";
    transport::TcpConnection conn;
    std::string error;
    if (!conn.connect(host, 8008, 5000, error)) {
        std::fprintf(stderr, "connect failed: %s\n", error.c_str());
        return 1;
    }

    // GetNodes(meta)
    protocol::Writer node_body;
    protocol::write_get_nodes(node_body, static_cast<uint32_t>(protocol::NodeType::Meta));
    auto node_req = protocol::make_message(protocol::msg_id::GetNodes, node_body);

    protocol::Header header;
    std::vector<uint8_t> response;
    if (!conn.transact(node_req, header, response, error)) {
        std::fprintf(stderr, "GetNodes failed: %s\n", error.c_str());
        return 1;
    }
    if (header.type != protocol::msg_id::GetNodesResp) {
        std::fprintf(stderr, "unexpected response type %u\n", header.type);
        return 1;
    }

    protocol::Reader node_reader(response);
    protocol::GetNodesResp nodes;
    if (!protocol::parse_get_nodes_resp(node_reader, nodes)) {
        std::fprintf(stderr, "GetNodes parse failed\n");
        return 1;
    }
    std::printf("meta nodes: %zu (root id %u)\n", nodes.nodes.size(), nodes.root_num_id);
    for (const auto& node : nodes.nodes) {
        std::printf("  %s id=%u port=%u type=%u nics=%zu\n", node.alias.c_str(), node.id,
                    node.port, node.node_type, node.nics.size());
    }

    // GetTargetMappings
    protocol::Writer empty;
    auto map_req = protocol::make_message(protocol::msg_id::GetTargetMappings, empty);
    if (!conn.transact(map_req, header, response, error)) {
        std::fprintf(stderr, "GetTargetMappings failed: %s\n", error.c_str());
        return 1;
    }
    if (header.type != protocol::msg_id::GetTargetMappingsResp) {
        std::fprintf(stderr, "unexpected mapping response type %u\n", header.type);
        return 1;
    }
    protocol::Reader map_reader(response);
    std::vector<protocol::TargetMapping> mappings;
    if (!protocol::parse_target_mappings_resp(map_reader, mappings)) {
        std::fprintf(stderr, "GetTargetMappings parse failed\n");
        return 1;
    }
    std::printf("target mappings: %zu\n", mappings.size());
    for (const auto& mapping : mappings) {
        std::printf("  target=%u -> node=%u\n", mapping.target_id, mapping.node_id);
    }
    return 0;
}
