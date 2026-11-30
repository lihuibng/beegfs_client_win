// Removes stale client nodes (aliases with a given prefix) from mgmtd.
// Intended for cleaning up winclient-* entries left by test processes.
// Usage: live_clean_clients [host] [alias-prefix]
#include "beegfs/protocol/messages.h"
#include "beegfs/transport/tcp_connection.h"

#include <cstdio>
#include <string>
#include <vector>

using namespace beegfs;
using namespace beegfs::protocol;

int main(int argc, char** argv) {
    const char* host = argc > 1 ? argv[1] : "192.0.2.10";
    const std::string prefix = argc > 2 ? argv[2] : "winclient-";
    transport::TcpConnection connection;
    std::string error;
    if (!connection.connect(host, 8008, 5000, error)) {
        std::fprintf(stderr, "connect: %s\n", error.c_str());
        return 1;
    }

    Writer list_body;
    write_get_nodes(list_body, 3);
    Header header;
    std::vector<uint8_t> response;
    if (!connection.transact(make_message(msg_id::GetNodes, list_body), header, response, error) ||
        header.type != msg_id::GetNodesResp) {
        std::fprintf(stderr, "GetNodes: %s\n", error.c_str());
        return 1;
    }
    Reader reader(response);
    GetNodesResp nodes;
    if (!parse_get_nodes_resp(reader, nodes)) {
        std::fprintf(stderr, "GetNodesResp parse failed\n");
        return 1;
    }

    int removed = 0;
    for (const auto& node : nodes.nodes) {
        if (node.alias.rfind(prefix, 0) != 0) continue;
        Writer body;
        write_remove_node(body, node.id, "");
        if (!connection.transact(make_message(msg_id::RemoveNode, body), header, response,
                                  error) ||
            header.type != msg_id::RemoveNodeResp) {
            std::fprintf(stderr, "RemoveNode(%u): %s\n", node.id, error.c_str());
            return 1;
        }
        Reader result_reader(response);
        int32_t result = 1;
        if (!parse_result_resp(result_reader, result) || result != 0) {
            std::fprintf(stderr, "RemoveNode(%u) result=%d\n", node.id, result);
            return 1;
        }
        std::printf("removed client id=%u alias=%s\n", node.id, node.alias.c_str());
        ++removed;
    }
    std::printf("removed %d stale client node(s) with prefix '%s'\n", removed, prefix.c_str());
    return 0;
}
