#pragma once

#include "beegfs/protocol/messages.h"

#include <array>
#include <cstdint>
#include <intrin.h>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace beegfs::test {

using Bytes = std::vector<uint8_t>;

inline std::span<const uint8_t> span_of(const Bytes& bytes) {
    return std::span<const uint8_t>(bytes.data(), bytes.size());
}

inline Bytes bytes_of(const beegfs::protocol::Writer& writer) {
    return writer.buffer();
}

inline Bytes make_nic(uint8_t protocol, uint32_t ipv4,
                      const std::array<uint8_t, 16>& ipv6, std::string_view name,
                      uint8_t nic_type = 0) {
    beegfs::protocol::Writer writer;
    writer.u8(protocol);
    if (protocol == 4) {
        // The wire carries the in_addr_t bytes in network order; ipv4 is host order.
        writer.u32(_byteswap_ulong(ipv4));
    } else if (protocol == 6) {
        writer.bytes(std::span<const uint8_t>(ipv6.data(), ipv6.size()));
    }
    uint8_t fixed_name[16] = {};
    const size_t name_length = name.size() < 15 ? name.size() : 15;
    for (size_t i = 0; i < name_length; ++i) {
        fixed_name[i] = static_cast<uint8_t>(name[i]);
    }
    writer.bytes(std::span<const uint8_t>(fixed_name, 15));
    writer.u8(0);  // 16th name byte
    writer.u8(nic_type);
    writer.u16(0);
    return writer.buffer();
}

inline Bytes make_nic_v4(uint32_t address, std::string_view name, uint8_t nic_type = 0) {
    return make_nic(4, address, {}, name, nic_type);
}

struct NodeSpec {
    std::string alias;
    std::vector<Bytes> nics;
    uint32_t id = 0;
    uint16_t port = 0;      // TCP (4th positional field, so existing initializers keep working)
    uint8_t type = 1;
    uint16_t port_udp = 0;  // UDP; wire order is UDP first, then TCP
};

inline void write_node(beegfs::protocol::Writer& writer, const NodeSpec& node) {
    writer.cstr(node.alias);
    uint32_t nic_total = 8;
    for (const auto& nic : node.nics) nic_total += static_cast<uint32_t>(nic.size());
    writer.u32(nic_total);
    writer.u32(static_cast<uint32_t>(node.nics.size()));
    for (const auto& nic : node.nics) writer.bytes(span_of(nic));
    writer.u32(node.id);
    writer.u16(node.port_udp);
    writer.u16(node.port);
    writer.u8(node.type);
}

inline Bytes make_get_nodes_resp(const std::vector<NodeSpec>& nodes, uint32_t root_id,
                                 uint8_t root_mirrored) {
    beegfs::protocol::Writer writer;
    writer.u32(static_cast<uint32_t>(nodes.size()));
    for (const auto& node : nodes) write_node(writer, node);
    writer.u32(root_id);
    writer.u8(root_mirrored);
    return writer.buffer();
}

inline Bytes make_target_mappings(const std::vector<std::pair<uint16_t, uint32_t>>& mappings) {
    beegfs::protocol::Writer writer;
    writer.u32(static_cast<uint32_t>(mappings.size()));
    for (const auto& [target, node] : mappings) {
        writer.u16(target);
        writer.u32(node);
    }
    return writer.buffer();
}

inline Bytes make_stat_data(int64_t file_size, uint32_t flags = 0, uint32_t mode = 0644,
                            uint64_t blocks = 1, int64_t creation = 11, int64_t access = 22,
                            int64_t modification = 33, int64_t change = 44, uint32_t nlink = 1,
                            uint32_t meta_version = 7, uint32_t uid = 1000,
                            uint32_t gid = 1000) {
    beegfs::protocol::Writer writer;
    writer.u32(flags);
    writer.u32(mode);
    writer.u64(blocks);
    writer.i64(creation);
    writer.i64(access);
    writer.i64(modification);
    writer.i64(change);
    writer.i64(file_size);
    writer.u32(nlink);
    writer.u32(meta_version);
    writer.u32(uid);
    writer.u32(gid);
    return writer.buffer();
}

inline Bytes make_entry_info(const beegfs::protocol::EntryInfo& entry) {
    beegfs::protocol::Writer writer;
    beegfs::protocol::write_entry_info(writer, entry);
    return writer.buffer();
}

inline Bytes make_raid0_pattern(uint32_t chunk_size, const std::vector<uint16_t>& targets,
                                uint32_t default_targets = 4, uint16_t pool_id = 1,
                                bool has_pool = true, uint32_t type = 1) {
    beegfs::protocol::Writer writer;
    const uint32_t target_list_total = 8 + static_cast<uint32_t>(targets.size() * 2);
    const uint32_t total = 4 + 4 + 4 + (has_pool ? 2 : 0) + 4 + target_list_total;
    writer.u32(total);
    writer.u32(type | (has_pool ? 0u : (1u << 24)));
    writer.u32(chunk_size);
    if (has_pool) writer.u16(pool_id);
    writer.u32(default_targets);
    writer.u32(target_list_total);
    writer.u32(static_cast<uint32_t>(targets.size()));
    for (uint16_t target : targets) writer.u16(target);
    return writer.buffer();
}

inline Bytes make_path_info(int32_t flags, uint32_t orig_uid = 0,
                            std::string_view orig_parent = "") {
    beegfs::protocol::Writer writer;
    writer.i32(flags);
    if (flags & 1) {
        writer.u32(orig_uid);
        writer.string4(orig_parent);
    }
    return writer.buffer();
}

inline Bytes make_list_dir_resp(int64_t new_offset, const std::vector<int64_t>& offsets,
                                int32_t result, const std::vector<uint8_t>& types,
                                const std::vector<std::string>& ids,
                                const std::vector<std::string>& names) {
    beegfs::protocol::Writer writer;
    writer.i64(new_offset);

    writer.u32(static_cast<uint32_t>(8 + offsets.size() * 8));
    writer.u32(static_cast<uint32_t>(offsets.size()));
    for (int64_t offset : offsets) writer.i64(offset);

    writer.i32(result);

    writer.u32(static_cast<uint32_t>(8 + types.size()));
    writer.u32(static_cast<uint32_t>(types.size()));
    for (uint8_t type : types) writer.u8(type);

    auto write_strings = [&writer](const std::vector<std::string>& values) {
        uint32_t total = 8;
        for (const auto& value : values) total += static_cast<uint32_t>(value.size() + 1);
        writer.u32(total);
        writer.u32(static_cast<uint32_t>(values.size()));
        for (const auto& value : values) {
            writer.bytes(value);
            writer.u8(0);
        }
    };
    write_strings(ids);
    write_strings(names);
    return writer.buffer();
}

}  // namespace beegfs::test
