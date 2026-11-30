#include "beegfs/protocol/messages.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <bcrypt.h>
#include <intrin.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <span>

namespace beegfs::protocol {
namespace {

constexpr uint32_t kStripePatternHasNoPoolFlag = 1u << 24;

// BeeSerde sequence header: u32 total length (including this field), u32 element count.
// The minimal block is the 8-byte header, so end >= offset after the count is read.
bool read_seq_header(Reader& r, uint32_t& count, size_t& end) {
    size_t start = r.offset();
    uint32_t total = r.u32();
    if (!r.ok() || total < 8 || start + total > r.size()) return false;
    end = start + total;
    count = r.u32();
    return r.ok();
}

// Upstream requires the declared total to equal the consumed bytes exactly; slack means the
// count and the payload disagree, so the response is malformed and must not be accepted.
bool finish_seq(Reader& r, size_t end) { return r.ok() && r.offset() == end; }

// Fixed-size element list: reject a count that cannot fit the declared block before looping,
// and require every element to stay inside it.
bool read_i64_list(Reader& r, std::vector<int64_t>& out) {
    uint32_t count = 0;
    size_t end = 0;
    if (!read_seq_header(r, count, end) || count > (end - r.offset()) / 8) return false;
    for (uint32_t i = 0; i < count; ++i) out.push_back(r.i64());
    return finish_seq(r, end);
}

bool read_u8_list(Reader& r, std::vector<uint8_t>& out) {
    uint32_t count = 0;
    size_t end = 0;
    if (!read_seq_header(r, count, end) || count > end - r.offset()) return false;
    for (uint32_t i = 0; i < count; ++i) out.push_back(r.u8());
    return finish_seq(r, end);
}

bool read_u16_list(Reader& r, std::vector<uint16_t>& out) {
    uint32_t count = 0;
    size_t end = 0;
    if (!read_seq_header(r, count, end) || count > (end - r.offset()) / 2) return false;
    for (uint32_t i = 0; i < count; ++i) out.push_back(r.u16());
    return finish_seq(r, end);
}

bool read_string_list(Reader& r, std::vector<std::string>& out) {
    uint32_t count = 0;
    size_t end = 0;
    // Each NUL-terminated string consumes at least one byte.
    if (!read_seq_header(r, count, end) || count > end - r.offset()) return false;
    for (uint32_t i = 0; i < count; ++i) {
        out.push_back(r.raw_cstr());
        if (!r.ok() || r.offset() > end) return false;
    }
    return finish_seq(r, end);
}

// BeeSerde sequence: u32 total size (including itself), u32 count, elements.
void write_u16_list(Writer& w, const std::vector<uint16_t>& values) {
    w.u32(static_cast<uint32_t>(8 + values.size() * 2));
    w.u32(static_cast<uint32_t>(values.size()));
    for (uint16_t value : values) w.u16(value);
}

bool parse_nic(Reader& r, Nic& nic) {
    nic.protocol = r.u8();
    if (nic.protocol == 4) {
        // BeeGFS carries the in_addr_t bytes in network order; store the host-order value
        // so NicEntry means the same thing for parsed and self-registered nodes.
        nic.ipv4 = _byteswap_ulong(r.u32());
    } else if (nic.protocol == 6) {
        if (!r.read_bytes(nic.ipv6.data(), nic.ipv6.size())) return false;
    } else {
        return false;
    }
    uint8_t name[16] = {};
    if (!r.read_bytes(name, 15)) return false;
    r.u8();  // 16th name byte, ignored by BeeGFS
    nic.name.assign(reinterpret_cast<const char*>(name));
    nic.type = r.u8();
    r.skip(2);
    return r.ok();
}

}  // namespace

void write_header(Writer& w, uint16_t type, uint32_t body_len, uint16_t feature_flags,
                  uint8_t compat_flags, uint8_t flags, uint32_t user_id, uint16_t target_id) {
    w.u32(static_cast<uint32_t>(kHeaderLen) + body_len);
    w.u16(feature_flags);
    w.u8(compat_flags);
    w.u8(flags);
    w.u64(kMsgPrefix);
    w.u16(type);
    w.u16(target_id);
    w.u32(user_id);
    w.u64(0);  // sequence
    w.u64(0);  // sequence done
}

bool read_header(Reader& r, Header& out) {
    out.length = r.u32();
    out.feature_flags = r.u16();
    out.compat_flags = r.u8();
    out.flags = r.u8();
    uint64_t prefix = r.u64();
    out.type = r.u16();
    out.target_id = r.u16();
    out.user_id = r.u32();
    out.sequence = r.u64();
    out.sequence_done = r.u64();
    if (!r.ok() || prefix != kMsgPrefix || out.length < kHeaderLen) return false;
    return true;
}

std::vector<uint8_t> make_message(uint16_t type, const Writer& body, uint16_t feature_flags,
                                  uint8_t compat_flags, uint8_t flags, uint32_t user_id,
                                  uint16_t target_id) {
    Writer w;
    write_header(w, type, static_cast<uint32_t>(body.size()), feature_flags, compat_flags, flags,
                 user_id, target_id);
    w.bytes(std::span<const uint8_t>(body.buffer().data(), body.buffer().size()));
    return w.buffer();
}

void write_get_nodes(Writer& w, uint32_t node_type) { w.u32(node_type); }

bool parse_get_nodes_resp(Reader& r, GetNodesResp& out) {
    uint32_t node_count = r.u32();
    // A minimal node is an empty alias (5), an empty NIC sequence (8) and 9 bytes of
    // ids/ports/type, so this bounds the object count before allocating anything.
    if (!r.ok() || node_count > r.remaining() / 22) return false;
    out.nodes.clear();
    for (uint32_t i = 0; i < node_count && r.ok(); ++i) {
        Node node;
        node.alias = r.cstr();
        uint32_t nic_count = 0;
        size_t nic_end = 0;
        if (!read_seq_header(r, nic_count, nic_end) || nic_count > nic_end - r.offset()) {
            return false;
        }
        for (uint32_t n = 0; n < nic_count && r.ok(); ++n) {
            Nic nic;
            if (!parse_nic(r, nic)) return false;
            if (r.offset() > nic_end) return false;
            node.nics.push_back(std::move(nic));
        }
        if (!finish_seq(r, nic_end)) return false;
        node.id = r.u32();
        node.port_udp = r.u16();  // wire order: portUDP, then portTCP
        node.port = r.u16();
        if (node.port == 0) node.port = node.port_udp;  // legacy servers
        node.node_type = r.u8();
        if (!r.ok()) return false;
        out.nodes.push_back(std::move(node));
    }
    out.root_num_id = r.u32();
    out.root_is_mirrored = r.u8();
    return r.ok();
}

bool parse_target_mappings_resp(Reader& r, std::vector<TargetMapping>& out) {
    uint32_t count = r.u32();
    if (!r.ok() || count > r.remaining() / 6) return false;  // u16 target + u32 node
    out.clear();
    for (uint32_t i = 0; i < count && r.ok(); ++i) {
        TargetMapping m;
        m.target_id = r.u16();
        m.node_id = r.u32();
        out.push_back(m);
    }
    return r.ok();
}

void write_entry_info(Writer& w, const EntryInfo& e) {
    w.u32(e.entry_type);
    w.i32(e.feature_flags);
    w.string4(e.parent_id);
    w.string4(e.entry_id);
    w.string4(e.file_name);
    w.u32(e.owner_node);
    w.u16(0);  // padding
}

bool read_entry_info(Reader& r, EntryInfo& out) {
    out.entry_type = r.u32();
    out.feature_flags = r.i32();
    out.parent_id = r.string4();
    out.entry_id = r.string4();
    out.file_name = r.string4();
    out.owner_node = r.u32();
    r.u16();
    return r.ok();
}

bool read_stat_data_net(Reader& r, StatData& out) {
    out.flags = r.u32();
    out.mode = r.u32();
    out.num_blocks = r.u64();
    out.creation_time = r.i64();
    out.last_access_time = r.i64();
    out.modification_time = r.i64();
    out.attrib_change_time = r.i64();
    out.file_size = r.i64();
    out.nlink = r.u32();
    out.meta_version = r.u32();
    out.user_id = r.u32();
    out.group_id = r.u32();
    return r.ok();
}

void write_stat(Writer& w, const EntryInfo& entry) { write_entry_info(w, entry); }

bool parse_stat_resp(Reader& r, int32_t& result, StatData& out, bool has_parent_info) {
    result = r.i32();
    if (!r.ok()) return false;
    // Error responses may omit the success payload; success responses always carry StatData.
    if (result != 0 && r.remaining() == 0) return true;
    if (!read_stat_data_net(r, out)) return false;
    if (has_parent_info) {
        r.string4();  // parent entry ID
        r.u32();      // parent node ID
    }
    return r.ok();
}

void write_mk_dir(Writer& w, const MkDirRequest& q) {
    w.u32(q.user_id);
    w.u32(q.group_id);
    w.i32(q.mode);
    w.i32(q.umask);
    write_entry_info(w, q.parent);
    w.string4(q.name);
    write_u16_list(w, q.preferred_nodes);
}

void write_raid0_pattern(Writer& w, uint32_t chunk_size,
                         const std::vector<uint16_t>& targets, uint32_t storage_pool_id) {
    const bool has_pool = storage_pool_id != 0;
    const uint32_t list_size = 8 + static_cast<uint32_t>(targets.size()) * 2;
    const uint32_t total =
        24 + static_cast<uint32_t>(targets.size()) * 2 + (has_pool ? 2 : 0);
    w.u32(total);  // total incl. this field
    w.u32(1u | (has_pool ? 0u : (1u << 24)));  // Raid0 | HasNoPoolFlag
    w.u32(chunk_size);
    if (has_pool) w.u16(static_cast<uint16_t>(storage_pool_id));  // StoragePoolId is u16
    // Four targets by default; only used when the list is empty (meta chooses).
    w.u32(static_cast<uint32_t>(targets.empty() ? 4 : targets.size()));
    w.u32(list_size);
    w.u32(static_cast<uint32_t>(targets.size()));
    for (uint16_t target : targets) w.u16(target);
}

void write_mk_file_with_pattern(Writer& w, const MkFileWithPatternRequest& q) {
    w.u32(q.user_id);
    w.u32(q.group_id);
    w.i32(q.mode);
    w.i32(q.umask);
    write_entry_info(w, q.parent);
    w.string4(q.name);
    write_raid0_pattern(w, q.chunk_size != 0 ? q.chunk_size : 524288, q.target_ids,
                        q.storage_pool_id);
    // RemoteStorageTarget: zero versions = no remote storage; empty id vector.
    w.u8(0);
    w.u8(0);
    w.u16(0);
    w.u16(0);
    w.u16(0);
    w.u32(8);  // empty u32 vector (total includes itself)
    w.u32(0);
}

void write_mk_file(Writer& w, const MkFileRequest& q) {
    w.u32(q.user_id);
    w.u32(q.group_id);
    w.i32(q.mode);
    w.i32(q.umask);
    write_entry_info(w, q.parent);
    w.string4(q.name);
    write_u16_list(w, q.preferred_targets);
}

void write_rm_dir(Writer& w, const RmDirRequest& q) {
    write_entry_info(w, q.parent);
    w.string4(q.name);
}

void write_unlink_file(Writer& w, const UnlinkFileRequest& q) {
    write_entry_info(w, q.parent);
    w.string4(q.name);
}

void write_trunc_file(Writer& w, const TruncFileRequest& q) {
    w.i64(q.size);
    write_entry_info(w, q.entry);
}

void write_rename(Writer& w, const RenameRequest& q) {
    w.u32(q.entry_type);
    write_entry_info(w, q.from_dir);
    write_entry_info(w, q.to_dir);
    w.string4(q.old_name);
    w.string4(q.new_name);
}

void write_set_attr(Writer& w, const SetAttrRequest& q) {
    w.i32(q.valid_attribs);
    w.i32(q.mode);
    w.i64(q.modification_time);
    w.i64(q.last_access_time);
    w.u32(q.user_id);
    w.u32(q.group_id);
    write_entry_info(w, q.entry);
}

void write_stat_storage_path(Writer& w, uint16_t target_id) { w.u16(target_id); }

void write_entry_only(Writer& w, const EntryInfo& entry) { write_entry_info(w, entry); }

bool parse_get_file_version_resp(Reader& r, int32_t& result, uint32_t& version) {
    result = r.i32();
    version = r.u32();
    return r.ok();
}

bool parse_stat_storage_path_resp(Reader& r, StatStoragePathResp& out) {
    out.result = r.i32();
    out.size_total = r.i64();
    out.size_free = r.i64();
    out.inodes_total = r.i64();
    out.inodes_free = r.i64();
    return r.ok();
}

bool parse_result_resp(Reader& r, int32_t& result) {
    result = r.i32();
    return r.ok();
}

bool parse_entry_resp(Reader& r, int32_t& result, EntryInfo& out) {
    result = r.i32();
    if (!r.ok()) return false;
    if (result != 0) {
        // Servers append an empty EntryInfo on error; it is meaningless to callers, but a
        // truncated one still makes the frame invalid (upstream rejects it).
        if (r.remaining() > 0 && !read_entry_info(r, out)) return false;
        return true;
    }
    return read_entry_info(r, out);
}

void write_lookup_intent(Writer& w, const LookupIntentRequest& q) {
    w.i32(q.intent_flags);
    write_entry_info(w, q.parent);
    w.string4(q.name);
}

bool parse_lookup_intent_resp(Reader& r, LookupIntentResp& out) {
    out.response_flags = r.i32();
    // This client only issues plain lookups (intentFlags 0); any response section beyond that
    // would shift the EntryInfo and must be rejected rather than misparsed.
    if (!r.ok() || out.response_flags != 0) return false;
    out.result = r.i32();
    out.has_entry = out.result == 0;
    if (out.has_entry && !read_entry_info(r, out.entry)) return false;
    return r.ok();
}

void write_list_dir(Writer& w, const ListDirRequest& q) {
    w.i64(q.server_offset);
    w.u32(q.limit);
    write_entry_info(w, q.dir);
    w.u8(q.filter_dots ? 1 : 0);
}

bool parse_list_dir_resp(Reader& r, ListDirResp& out) {
    out.new_offset = r.i64();
    if (!read_i64_list(r, out.offsets)) return false;
    out.result = r.i32();
    if (!read_u8_list(r, out.types)) return false;
    if (!read_string_list(r, out.ids)) return false;
    if (!read_string_list(r, out.names)) return false;
    if (!r.ok()) return false;
    // The parallel arrays describe the same entries; the upstream deserializer rejects mismatches.
    return out.offsets.size() == out.types.size() && out.types.size() == out.ids.size() &&
           out.ids.size() == out.names.size();
}

bool read_stripe_pattern(Reader& r, StripePattern& out) {
    size_t start = r.offset();
    uint32_t total = r.u32();
    if (!r.ok() || total < 4 || start + total > r.size()) return false;
    size_t end = start + total;

    uint32_t type_with_flags = r.u32();
    out.type = type_with_flags & ~kStripePatternHasNoPoolFlag;
    // Fail closed on a type this client does not know how to address.
    if (out.type != 1 && out.type != 2 && out.type != 3) return false;
    out.chunk_size = r.u32();
    out.pool_id = 0;
    if ((type_with_flags & kStripePatternHasNoPoolFlag) == 0) out.pool_id = r.u16();
    // BeeGFS enforces 64 KiB (STRIPEPATTERN_MIN_CHUNKSIZE). A tiny server-supplied chunk
    // would turn one read into millions of storage transactions.
    if (out.chunk_size < 65536) return false;

    out.default_num_targets = 0;
    out.target_ids.clear();
    out.mirror_target_ids.clear();
    if (out.type == 1) {  // Raid0
        out.default_num_targets = r.u32();
        if (!read_u16_list(r, out.target_ids)) return false;
    } else if (out.type == 2) {  // Raid10: stripe leg + mirror leg
        out.default_num_targets = r.u32();
        if (!read_u16_list(r, out.target_ids)) return false;
        if (!read_u16_list(r, out.mirror_target_ids)) return false;
    } else if (out.type == 3) {  // BuddyMirror: buddy group IDs, not storage targets
        out.default_num_targets = r.u32();
        if (!read_u16_list(r, out.target_ids)) return false;
    }
    return finish_seq(r, end);
}

bool read_path_info(Reader& r, PathInfo& out) {
    out.flags = r.i32();
    out.orig_uid = 0;
    out.orig_parent_id.clear();
    if (out.flags & 1) {
        out.orig_uid = r.u32();
        out.orig_parent_id = r.string4();
    }
    return r.ok();
}

void write_open_file(Writer& w, const OpenFileRequest& q) {
    w.u32(q.client_id);
    w.u32(q.access_flags);
    write_entry_info(w, q.file);
}

bool parse_open_file_resp(Reader& r, uint8_t compat_flags, OpenFileResp& out) {
    out.result = r.i32();
    if (!r.ok()) return false;
    // Error responses may omit the success payload; success responses always carry it.
    if (out.result != 0 && r.remaining() == 0) return true;
    out.file_handle = r.string4();
    if (!read_path_info(r, out.path)) return false;
    if (!read_stripe_pattern(r, out.pattern)) return false;
    out.file_version = r.u32();
    out.file_state = (compat_flags & 1) ? r.u8() : 0;
    return r.ok();
}

void write_close_file(Writer& w, const CloseFileRequest& q) {
    w.u32(q.client_id);
    w.string4(q.file_handle);
    write_entry_info(w, q.file);
    w.i32(q.max_used_node_index);
}

bool parse_close_file_resp(Reader& r, int32_t& result) {
    result = r.i32();
    return r.ok();
}

void write_read_local_file(Writer& w, const ReadLocalFileRequest& q) {
    w.i64(q.offset);
    w.i64(q.count);
    w.u32(q.access_flags);
    w.string4(q.file_handle);
    w.u32(q.client_id);
    w.i32(q.path.flags);
    if (q.path.flags & 1) {
        w.u32(q.path.orig_uid);
        w.string4(q.path.orig_parent_id);
    }
    w.u16(q.target_id);
}

void write_write_local_file(Writer& w, const WriteLocalFileRequest& q) {
    w.i64(q.offset);
    w.i64(q.count);
    w.u32(q.access_flags);
    if (q.use_quota) {
        w.u32(q.user_id);
        w.u32(q.group_id);
    }
    w.string4(q.file_handle);
    w.u32(q.client_id);
    w.i32(q.path.flags);
    if (q.path.flags & 1) {
        w.u32(q.path.orig_uid);
        w.string4(q.path.orig_parent_id);
    }
    w.u16(q.target_id);
}

void write_fsync_local_file(Writer& w, const FSyncLocalFileRequest& q) {
    w.u32(q.session_id);
    w.string4(q.file_handle);
    w.u16(q.target_id);
}

bool parse_i64_result(Reader& r, int64_t& result) {
    result = r.i64();
    return r.ok();
}

void write_set_xattr(Writer& w, const EntryInfo& entry, std::string_view name,
                     std::span<const uint8_t> value, int32_t flags) {
    write_entry_info(w, entry);
    w.cstr(name);
    w.u32(static_cast<uint32_t>(value.size()));
    w.bytes(value);
    w.i32(flags);
}

void write_get_xattr(Writer& w, const EntryInfo& entry, std::string_view name, int32_t size) {
    write_entry_info(w, entry);
    w.cstr(name);
    w.i32(size);
}

void write_list_xattr(Writer& w, const EntryInfo& entry, int32_t size) {
    write_entry_info(w, entry);
    w.i32(size);
}

void write_remove_xattr(Writer& w, const EntryInfo& entry, std::string_view name) {
    write_entry_info(w, entry);
    w.cstr(name);
}

bool parse_xattr_value_resp(Reader& r, XAttrValueResp& out) {
    const uint32_t count = r.u32();
    if (!r.ok() || count > r.remaining()) return false;
    out.value.resize(count);
    if (count > 0 && !r.read_bytes(out.value.data(), count)) return false;
    out.size = r.i32();
    out.result = r.i32();
    return r.ok();
}

bool parse_list_xattr_resp(Reader& r, ListXAttrResp& out) {
    out.names.clear();
    const uint32_t total_len = r.u32();
    const uint32_t count = r.u32();
    if (!r.ok() || total_len < 8 || total_len - 8 > r.remaining()) return false;
    const size_t list_end = r.offset() + (total_len - 8);
    for (uint32_t i = 0; i < count && r.ok() && r.offset() < list_end; ++i) {
        out.names.push_back(r.raw_cstr());
    }
    if (!r.ok() || out.names.size() != count || r.offset() != list_end) return false;
    out.size = r.i32();
    out.result = r.i32();
    return r.ok();
}

namespace {

void write_nic_list(Writer& w, const NicEntry& nic) {
    w.u32(4 + 4 + 24);  // total length includes itself
    w.u32(1);           // count
    w.u8(4);            // protocol IPv4
    // BeeGFS stores an in_addr_t; the wire carries its network-order bytes. Emit the
    // dotted octets directly (host-order value 0xC0A80066 -> C0 A8 00 66).
    w.u8(static_cast<uint8_t>(nic.ipv4 >> 24));
    w.u8(static_cast<uint8_t>(nic.ipv4 >> 16));
    w.u8(static_cast<uint8_t>(nic.ipv4 >> 8));
    w.u8(static_cast<uint8_t>(nic.ipv4));
    std::array<char, 16> name{};
    const size_t copied = std::min<size_t>(nic.name.size(), 15);
    std::memcpy(name.data(), nic.name.data(), copied);
    w.bytes(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(name.data()), name.size()));
    w.u8(nic.nic_type);  // NICADDRTYPE_STANDARD
    w.u16(0);            // padding
}

}  // namespace

void write_register_node(Writer& w, std::string_view alias, const NicEntry& nic, uint32_t node_id,
                         uint32_t root_num_id, bool root_mirrored) {
    w.u64(0);  // instanceVersion (unused)
    w.u64(0);  // nicListVersion (unused)
    w.cstr(alias);
    write_nic_list(w, nic);
    w.i32(static_cast<int32_t>(NodeType::Client));
    w.u32(node_id);
    w.u32(root_num_id);
    w.u8(root_mirrored ? 1 : 0);
    w.u16(kClientNotificationPort);
    w.u16(kClientNotificationPort);
    w.cstr("");  // machineUUID
}

bool parse_register_node_resp(Reader& r, RegisterNodeResp& out) {
    out.node_num_id = r.u32();
    out.grpc_port = r.u16();
    out.fs_uuid = r.cstr();
    return r.ok();
}

void write_heartbeat(Writer& w, std::string_view alias, std::string_view ack_id,
                     const NicEntry& nic, uint32_t node_id, uint32_t root_num_id,
                     bool root_mirrored) {
    w.u64(0);
    w.u64(0);
    w.i32(static_cast<int32_t>(NodeType::Client));
    w.cstr(alias);
    w.string4(ack_id);
    w.u32(node_id);
    w.u32(root_num_id);
    w.u8(root_mirrored ? 1 : 0);
    w.u16(kClientNotificationPort);
    w.u16(kClientNotificationPort);
    write_nic_list(w, nic);
    w.cstr("");  // machineUUID
}

uint64_t auth_hash_bytes(std::span<const uint8_t> secret) {
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    unsigned char digest[32] = {};
    uint64_t result = 0;
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) {
        return 0;
    }
    if (BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0) < 0) {
        BCryptCloseAlgorithmProvider(algorithm, 0);
        return 0;
    }
    const bool ok =
        BCryptHashData(hash, const_cast<PUCHAR>(secret.data()),
                       static_cast<ULONG>(secret.size()), 0) >= 0 &&
        BCryptFinishHash(hash, digest, sizeof digest, 0) >= 0;
    BCryptDestroyHash(hash);
    BCryptCloseAlgorithmProvider(algorithm, 0);
    if (!ok) return 0;
    for (int i = 7; i >= 0; --i) result = (result << 8) | digest[i];
    return result;
}

void write_authenticate_channel(Writer& w, uint64_t auth_hash) { w.u64(auth_hash); }

void write_handshake(Writer& w, uint32_t client_id) { w.u32(client_id); }

bool parse_handshake_resp(Reader& r, int32_t& result) {
    result = r.i32();
    return r.ok();
}

void write_read_invalidations(Writer& w, uint32_t read_pos, bool resync) {
    w.u32(read_pos);
    w.u8(resync ? 1 : 0);
}

namespace {

std::string inode_id_to_entry_id(const uint8_t* bytes) {
    uint32_t values[3] = {};
    for (int i = 0; i < 3; ++i) {
        values[i] = static_cast<uint32_t>(bytes[i * 4]) |
                    (static_cast<uint32_t>(bytes[i * 4 + 1]) << 8) |
                    (static_cast<uint32_t>(bytes[i * 4 + 2]) << 16) |
                    (static_cast<uint32_t>(bytes[i * 4 + 3]) << 24);
    }
    if (values[0] == 0 && values[1] == 0 && values[2] == 0) return "root";
    char buffer[32];
    std::snprintf(buffer, sizeof buffer, "%X-%X-%X", values[0], values[1], values[2]);
    return buffer;
}

}  // namespace

bool parse_read_invalidations_resp(Reader& r, InvalidationBatch& out) {
    out.entry_ids.clear();
    out.error_flags = r.u32();
    const uint32_t count = r.u32();
    out.end_pos = r.u32();
    // The response is exactly count 12-byte inode ids; extra bytes would hide invalidations.
    if (!r.ok() || r.remaining() != static_cast<size_t>(count) * 12) return false;
    std::array<uint8_t, 12> bytes{};
    for (uint32_t i = 0; i < count; ++i) {
        if (!r.read_bytes(bytes.data(), bytes.size())) return false;
        out.entry_ids.push_back(inode_id_to_entry_id(bytes.data()));
    }
    return r.ok();
}

void write_flock_entry(Writer& w, uint32_t client_num_id, int64_t client_fd, int32_t owner_pid,
                       int32_t flags, const EntryInfo& entry, std::string_view file_handle,
                       std::string_view ack_id) {
    w.u32(client_num_id);
    w.i64(client_fd);
    w.i32(owner_pid);
    w.i32(flags);
    write_entry_info(w, entry);
    w.string4(file_handle);
    w.string4(ack_id);
}

void write_flock_range(Writer& w, uint32_t client_num_id, uint64_t start, uint64_t end,
                       int32_t owner_pid, int32_t flags, const EntryInfo& entry,
                       std::string_view file_handle, std::string_view ack_id) {
    w.u32(client_num_id);
    w.u64(start);
    w.u64(end);
    w.i32(owner_pid);
    w.i32(flags);
    write_entry_info(w, entry);
    w.string4(file_handle);
    w.string4(ack_id);
}

void write_flock_append(Writer& w, uint32_t client_num_id, int64_t client_fd, int32_t owner_pid,
                        int32_t flags, const EntryInfo& entry, std::string_view file_handle,
                        std::string_view ack_id) {
    w.u32(client_num_id);
    w.i64(client_fd);
    w.i32(owner_pid);
    w.i32(flags);
    write_entry_info(w, entry);
    w.string4(file_handle);
    w.string4(ack_id);
}

bool parse_lock_granted(Reader& r, LockGranted& out) {
    out.lock_ack_id = r.string4();
    out.ack_id = r.string4();
    out.granter_node_id = r.u32();
    return r.ok();
}

void write_ack(Writer& w, std::string_view ack_id) { w.cstr(ack_id); }

namespace {
// The length-prefixed collections in a StoragePool response include their own 4-byte length, so
// an untouched block can be skipped exactly; maps carry only a count.
bool skip_len_block(Reader& r) {
    const uint32_t total = r.u32();
    if (!r.ok() || total < 4) return false;
    r.skip(total - 4);
    return r.ok();
}

bool read_u16_set(Reader& r, std::vector<uint16_t>* out) {
    const size_t start = r.offset();
    const uint32_t total = r.u32();
    const uint32_t count = r.u32();
    if (!r.ok() || count > r.remaining() / 2) return false;
    if (out) out->reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        const uint16_t value = r.u16();
        if (!r.ok()) return false;
        if (out) out->push_back(value);
    }
    return total == r.offset() - start;
}

bool skip_target_capacity_pools(Reader& r) {
    if (!skip_len_block(r)) return false;  // capacity pools (vector<set<u16>>)
    if (!skip_len_block(r)) return false;  // targets grouped by node
    const uint32_t count = r.u32();        // target -> node map has no totalLen
    if (!r.ok() || count > r.remaining() / 6) return false;
    r.skip(static_cast<size_t>(count) * 6);
    return r.ok();
}
}  // namespace

bool parse_storage_pools_resp(Reader& r, std::vector<StoragePoolInfo>& out) {
    out.clear();
    const size_t start = r.offset();
    const uint32_t total = r.u32();
    const uint32_t count = r.u32();
    if (!r.ok()) return false;
    for (uint32_t i = 0; i < count; ++i) {
        StoragePoolInfo pool;
        pool.id = r.u16();
        pool.description = r.cstr();
        if (!read_u16_set(r, &pool.targets)) return false;
        if (!read_u16_set(r, &pool.buddy_groups)) return false;
        if (!skip_target_capacity_pools(r)) return false;
        if (!skip_len_block(r)) return false;  // buddy capacity pools
        if (!r.ok()) return false;
        out.push_back(pool);
    }
    return r.ok() && total == r.offset() - start;
}

void write_get_mirror_buddy_groups(Writer& w, uint32_t node_type) {
    w.i32(static_cast<int32_t>(node_type));
}

bool parse_mirror_buddy_groups_resp(Reader& r, std::vector<BuddyGroup>& out) {
    out.clear();
    std::vector<uint16_t> groups;
    std::vector<uint16_t> primaries;
    std::vector<uint16_t> secondaries;
    if (!read_u16_set(r, &groups) || !read_u16_set(r, &primaries) ||
        !read_u16_set(r, &secondaries)) {
        return false;
    }
    if (groups.size() != primaries.size() || groups.size() != secondaries.size()) return false;
    out.reserve(groups.size());
    for (size_t i = 0; i < groups.size(); ++i) {
        out.push_back(BuddyGroup{groups[i], primaries[i], secondaries[i]});
    }
    return r.ok();
}

void write_get_quota_info(Writer& w, const QuotaQuery& query) {
    w.i32(static_cast<int32_t>(query.query));
    w.i32(static_cast<int32_t>(query.type));
    switch (query.query) {
        case QuotaQueryType::IdRange:
            w.u32(query.id_start);
            w.u32(query.id_end);
            break;
        case QuotaQueryType::IdList:
            // list<unsigned> carries totalLen, unlike QuotaData lists.
            w.u32(static_cast<uint32_t>(8 + query.ids.size() * 4));
            w.u32(static_cast<uint32_t>(query.ids.size()));
            for (const uint32_t id : query.ids) w.u32(id);
            break;
        case QuotaQueryType::SingleId:
            w.u32(query.id_start);
            break;
        default:
            break;
    }
    w.u32(static_cast<uint32_t>(query.target_selection));
    w.u16(query.target_id);
    w.u16(query.pool_id);
}

bool parse_get_quota_info_resp(Reader& r, QuotaInfo& out) {
    out = QuotaInfo{};
    out.inode_support = r.u32();
    const uint32_t count = r.u32();
    if (!r.ok() || count > r.remaining() / 25) return false;
    out.entries.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        QuotaData entry;
        entry.size = r.u64();
        entry.inodes = r.u64();
        entry.id = r.u32();
        entry.type = static_cast<QuotaDataType>(r.i32());
        entry.valid = r.u8() != 0;
        if (!r.ok()) return false;
        out.entries.push_back(entry);
    }
    return r.ok();
}


void write_remove_node(Writer& w, uint32_t node_id, std::string_view ack_id) {
    w.u16(static_cast<uint16_t>(NodeType::Client));
    w.u32(node_id);
    w.cstr(ack_id);
}

}  // namespace beegfs::protocol
