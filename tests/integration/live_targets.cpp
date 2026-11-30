// Reads storage/meta target reachability and consistency states from mgmtd.
// Usage: live_targets [host] [--meta]
#include "beegfs/protocol/messages.h"
#include "beegfs/transport/tcp_connection.h"

#include <cstdio>
#include <string>
#include <vector>

namespace {

using namespace beegfs;
using namespace beegfs::protocol;

const char* consistency_name(uint8_t value) {
    return value == 0 ? "good" : value == 1 ? "needs_resync" : value == 2 ? "bad" : "unknown";
}

const char* reachability_name(uint8_t value) {
    return value == 0 ? "online" : value == 1 ? "probably_offline" : value == 2 ? "offline"
                                                                                : "unknown";
}

bool read_u16_seq(Reader& r, std::vector<uint16_t>& out) {
    const uint32_t total = r.u32();
    const uint32_t count = r.u32();
    if (!r.ok() || total < 8) return false;
    out.resize(count);
    for (uint32_t i = 0; i < count && r.ok(); ++i) out[i] = r.u16();
    return r.ok();
}

bool read_u8_seq(Reader& r, std::vector<uint8_t>& out) {
    const uint32_t total = r.u32();
    const uint32_t count = r.u32();
    if (!r.ok() || total < 8) return false;
    out.resize(count);
    for (uint32_t i = 0; i < count && r.ok(); ++i) out[i] = r.u8();
    return r.ok();
}

}  // namespace

int main(int argc, char** argv) {
    const char* host = argc > 1 ? argv[1] : "192.0.2.10";
    const std::string mode = argc > 2 ? argv[2] : "";
    const bool meta = mode == "--meta";
    const bool clients = mode == "--clients";
    transport::TcpConnection connection;
    std::string error;
    if (!connection.connect(host, 8008, 5000, error)) {
        std::fprintf(stderr, "connect: %s\n", error.c_str());
        return 1;
    }
    Writer body;
    if (clients) {
        write_get_nodes(body, 3);  // NodeType Client
    } else {
        body.i32(meta ? 1 : 2);  // NodeType Meta / Storage
    }
    auto message = make_message(clients ? msg_id::GetNodes : msg_id::GetTargetStates, body);
    Header header;
    std::vector<uint8_t> response;
    if (!connection.transact(message, header, response, error)) {
        std::fprintf(stderr, "target/nodes query: %s\n", error.c_str());
        return 1;
    }
    if (clients) {
        if (header.type != msg_id::GetNodesResp) {
            std::fprintf(stderr, "unexpected response type %u\n", header.type);
            return 1;
        }
        Reader reader(response);
        GetNodesResp nodes;
        if (!parse_get_nodes_resp(reader, nodes)) {
            std::fprintf(stderr, "GetNodesResp parse failed\n");
            return 1;
        }
        std::printf("registered clients: %zu\n", nodes.nodes.size());
        for (const auto& node : nodes.nodes) {
            std::string ip = "-";
            for (const auto& nic : node.nics) {
                if (nic.protocol != 4) continue;
                ip = std::to_string(nic.ipv4 & 0xff) + "." +
                     std::to_string((nic.ipv4 >> 8) & 0xff) + "." +
                     std::to_string((nic.ipv4 >> 16) & 0xff) + "." +
                     std::to_string((nic.ipv4 >> 24) & 0xff);
                break;
            }
            std::printf("  client id=%u alias=%s ip=%s port=%u\n", node.id, node.alias.c_str(),
                        ip.c_str(), node.port);
        }
        return 0;
    }
    if (header.type != msg_id::GetTargetStatesResp) {
        std::fprintf(stderr, "unexpected response type %u\n", header.type);
        return 1;
    }
    Reader reader(response);
    std::vector<uint16_t> targets;
    std::vector<uint8_t> reachability;
    std::vector<uint8_t> consistency;
    if (!read_u16_seq(reader, targets) || !read_u8_seq(reader, reachability) ||
        !read_u8_seq(reader, consistency)) {
        std::fprintf(stderr, "GetTargetStatesResp parse failed\n");
        return 1;
    }
    std::printf("%s targets: %zu\n", meta ? "meta" : "storage", targets.size());
    for (size_t i = 0; i < targets.size(); ++i) {
        std::printf("  target=%u reachability=%s consistency=%s\n", targets[i],
                    reachability_name(reachability[i]), consistency_name(consistency[i]));
    }
    return 0;
}
