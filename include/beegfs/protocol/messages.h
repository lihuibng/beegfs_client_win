#pragma once

// BeeMsg message shapes verified against the live BeeGFS 8.4.1 server.
// Source of truth: 3rd/beegfs/common/source/common/net/message/ and
// 3rd/beegfs-rust/shared/src/bee_msg/.

#include "beegfs/protocol/byte_io.h"

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace beegfs::protocol {

constexpr uint64_t kMsgPrefix = 0x4247465300000000ull;
constexpr size_t kHeaderLen = 40;

namespace msg_id {
constexpr uint16_t Heartbeat = 1020;
constexpr uint16_t RemoveNode = 1013;
constexpr uint16_t RemoveNodeResp = 1014;
constexpr uint16_t Ack = 4003;
constexpr uint16_t RegisterNode = 1039;
constexpr uint16_t RegisterNodeResp = 1040;
constexpr uint16_t GetNodes = 1017;
constexpr uint16_t GetNodesResp = 1018;
constexpr uint16_t GetTargetMappings = 1025;
constexpr uint16_t GetTargetMappingsResp = 1026;
constexpr uint16_t GetStoragePools = 1066;
constexpr uint16_t GetStoragePoolsResp = 1067;
constexpr uint16_t GetMirrorBuddyGroups = 1047;
constexpr uint16_t GetMirrorBuddyGroupsResp = 1048;
constexpr uint16_t Handshake = 1073;
constexpr uint16_t HandshakeResp = 1074;
constexpr uint16_t ReadInvalidations = 1075;
constexpr uint16_t ReadInvalidationsResp = 1076;
constexpr uint16_t GetTargetStates = 1049;
constexpr uint16_t GetTargetStatesResp = 1050;
constexpr uint16_t MkDir = 2001;
constexpr uint16_t MkDirResp = 2002;
constexpr uint16_t RmDir = 2003;
constexpr uint16_t RmDirResp = 2004;
constexpr uint16_t MkFile = 2005;
constexpr uint16_t MkFileWithPattern = 2053;
constexpr uint16_t MkFileWithPatternResp = 2054;
constexpr uint16_t MkFileResp = 2006;
constexpr uint16_t UnlinkFile = 2007;
constexpr uint16_t UnlinkFileResp = 2008;
constexpr uint16_t TruncFile = 2019;
constexpr uint16_t TruncFileResp = 2020;
constexpr uint16_t Rename = 2023;
constexpr uint16_t RenameResp = 2024;
constexpr uint16_t SetAttr = 2025;
constexpr uint16_t SetAttrResp = 2026;
constexpr uint16_t ListDirFromOffset = 2029;
constexpr uint16_t ListDirFromOffsetResp = 2030;
constexpr uint16_t StatStoragePath = 2031;
constexpr uint16_t StatStoragePathResp = 2032;
constexpr uint16_t Stat = 2015;
constexpr uint16_t StatResp = 2016;
constexpr uint16_t GetEntryInfo = 2045;
constexpr uint16_t GetEntryInfoResp = 2046;
constexpr uint16_t LookupIntent = 2059;
constexpr uint16_t LookupIntentResp = 2060;
constexpr uint16_t OpenFile = 3001;
constexpr uint16_t OpenFileResp = 3002;
constexpr uint16_t CloseFile = 3003;
constexpr uint16_t CloseFileResp = 3004;
constexpr uint16_t WriteLocalFile = 3009;
constexpr uint16_t WriteLocalFileResp = 3010;
constexpr uint16_t FSyncLocalFile = 3013;
constexpr uint16_t FSyncLocalFileResp = 3014;
constexpr uint16_t BumpFileVersion = 3033;
constexpr uint16_t BumpFileVersionResp = 3034;
constexpr uint16_t GetFileVersion = 3035;
constexpr uint16_t GetFileVersionResp = 3036;
constexpr uint16_t ListXAttr = 2101;
constexpr uint16_t ListXAttrResp = 2102;
constexpr uint16_t GetXAttr = 2103;
constexpr uint16_t GetXAttrResp = 2104;
constexpr uint16_t RemoveXAttr = 2105;
constexpr uint16_t RemoveXAttrResp = 2106;
constexpr uint16_t SetXAttr = 2107;
constexpr uint16_t SetXAttrResp = 2108;
constexpr uint16_t GetQuotaInfo = 2097;
constexpr uint16_t GetQuotaInfoResp = 2098;
constexpr uint16_t ReadLocalFileV2 = 3019;
constexpr uint16_t LockGranted = 3023;
constexpr uint16_t FLockEntry = 3025;
constexpr uint16_t FLockEntryResp = 3026;
constexpr uint16_t FLockRange = 3027;
constexpr uint16_t FLockRangeResp = 3028;
constexpr uint16_t FLockAppend = 3029;
constexpr uint16_t FLockAppendResp = 3030;
constexpr uint16_t AuthenticateChannel = 4007;  // request only, no response
constexpr uint16_t GenericResponse = 4009;  // GenericRespMsgCode: 0 TRYAGAIN, 1 INDIRECTCOMMERR
}  // namespace msg_id

// sha256(secret) first 8 bytes as a little-endian integer (HashTk::authHash).
uint64_t auth_hash_bytes(std::span<const uint8_t> secret);
void write_authenticate_channel(Writer& w, uint64_t auth_hash);

enum class NodeType : uint8_t { Invalid = 0, Meta = 1, Storage = 2, Client = 3, Mgmt = 4 };

constexpr uint32_t kAccessRead = 1;
constexpr uint32_t kAccessWrite = 2;
constexpr uint32_t kAccessReadWrite = 4;
constexpr uint32_t kAccessAppend = 8;
constexpr uint32_t kAccessTrunc = 16;
constexpr uint32_t kAccessDirect = 32;
constexpr uint32_t kAccessSync = 64;

// POSIX file type bits. The server derives the entry type from MkFile's mode.
constexpr int32_t kPosixModeDirectory = 0040000;
constexpr int32_t kPosixModeRegularFile = 0100000;
constexpr int32_t kPosixModeSymlink = 0120000;
constexpr int32_t kPosixModeTypeMask = 0170000;

// The meta stores SetAttr's mode verbatim and Linux clients derive the file type from
// S_IFMT, so every mode sent to the server must carry the entry type's bits.
inline int32_t posix_mode_with_type(int32_t mode, uint8_t entry_type) {
    int32_t type = kPosixModeRegularFile;
    if (entry_type == 1) type = kPosixModeDirectory;
    else if (entry_type == 3) type = kPosixModeSymlink;
    return (mode & ~kPosixModeTypeMask) | type;
}

struct Header {
    uint32_t length = 0;
    uint16_t feature_flags = 0;
    uint8_t compat_flags = 0;
    uint8_t flags = 0;
    uint16_t type = 0;
    uint16_t target_id = 0;
    uint32_t user_id = 0;
    uint64_t sequence = 0;
    uint64_t sequence_done = 0;
};

void write_header(Writer& w, uint16_t type, uint32_t body_len, uint16_t feature_flags = 0,
                  uint8_t compat_flags = 0, uint8_t flags = 0, uint32_t user_id = 0,
                  uint16_t target_id = 0);
bool read_header(Reader& r, Header& out);

std::vector<uint8_t> make_message(uint16_t type, const Writer& body, uint16_t feature_flags = 0,
                                  uint8_t compat_flags = 0, uint8_t flags = 0,
                                  uint32_t user_id = 0, uint16_t target_id = 0);

struct Nic {
    uint8_t protocol = 0;  // 4 or 6
    uint32_t ipv4 = 0;
    std::array<uint8_t, 16> ipv6{};
    std::string name;
    uint8_t type = 0;
};

struct Node {
    std::string alias;
    std::vector<Nic> nics;
    uint32_t id = 0;
    uint16_t port = 0;       // TCP (stream) port, used for all connections
    uint16_t port_udp = 0;   // UDP port (registration/heartbeat only)
    uint8_t node_type = 0;
};

struct GetNodesResp {
    std::vector<Node> nodes;
    uint32_t root_num_id = 0;
    uint8_t root_is_mirrored = 0;
};

void write_get_nodes(Writer& w, uint32_t node_type);
bool parse_get_nodes_resp(Reader& r, GetNodesResp& out);

struct TargetMapping {
    uint16_t target_id = 0;
    uint32_t node_id = 0;
};

bool parse_target_mappings_resp(Reader& r, std::vector<TargetMapping>& out);

struct EntryInfo {
    uint32_t entry_type = 1;  // DIRECTORY
    int32_t feature_flags = 0;
    std::string parent_id;
    std::string entry_id;
    std::string file_name;
    uint32_t owner_node = 1;
};

void write_entry_info(Writer& w, const EntryInfo& e);
bool read_entry_info(Reader& r, EntryInfo& out);

struct StatData {
    uint32_t flags = 0;
    uint32_t mode = 0;
    uint64_t num_blocks = 0;
    int64_t creation_time = 0;
    int64_t last_access_time = 0;
    int64_t modification_time = 0;
    int64_t attrib_change_time = 0;
    int64_t file_size = 0;
    uint32_t nlink = 0;
    uint32_t meta_version = 0;
    uint32_t user_id = 0;
    uint32_t group_id = 0;
};

// StatDataFormat_NET (0x011): flags/mode/numBlocks + timestamps + size/links/owner.
bool read_stat_data_net(Reader& r, StatData& out);

void write_stat(Writer& w, const EntryInfo& entry);
bool parse_stat_resp(Reader& r, int32_t& result, StatData& out, bool has_parent_info = false);

// Metadata mutations. Header feature flags are 0 (no event logging, no buddy-secondary).
struct MkDirRequest {
    uint32_t user_id = 0;
    uint32_t group_id = 0;
    int32_t mode = 0755;
    int32_t umask = 022;
    EntryInfo parent;
    std::string name;
    std::vector<uint16_t> preferred_nodes;
};

void write_mk_dir(Writer& w, const MkDirRequest& q);

struct MkFileRequest {
    uint32_t user_id = 0;
    uint32_t group_id = 0;
    int32_t mode = 0644;
    int32_t umask = 022;
    EntryInfo parent;
    std::string name;
    std::vector<uint16_t> preferred_targets;
};

void write_mk_file(Writer& w, const MkFileRequest& q);

struct MkFileWithPatternRequest {
    uint32_t user_id = 0;
    uint32_t group_id = 0;
    int32_t mode = 0644;
    int32_t umask = 022;
    EntryInfo parent;
    std::string name;
    uint32_t chunk_size = 0;                // 0 = server default
    std::vector<uint16_t> target_ids;       // empty = server-chosen targets
    uint32_t storage_pool_id = 0;           // 0 = no pool (legacy no-pool flag)
};
void write_mk_file_with_pattern(Writer& w, const MkFileWithPatternRequest& q);
// Raid0 pattern; a nonzero pool lets the meta choose healthy targets from that pool.
void write_raid0_pattern(Writer& w, uint32_t chunk_size,
                         const std::vector<uint16_t>& targets, uint32_t storage_pool_id = 0);

struct RmDirRequest {
    EntryInfo parent;
    std::string name;
};

void write_rm_dir(Writer& w, const RmDirRequest& q);

struct UnlinkFileRequest {
    EntryInfo parent;
    std::string name;
};

void write_unlink_file(Writer& w, const UnlinkFileRequest& q);

struct TruncFileRequest {
    int64_t size = 0;
    EntryInfo entry;
};

void write_trunc_file(Writer& w, const TruncFileRequest& q);

struct RenameRequest {
    uint32_t entry_type = 2;  // DirEntryType of the entry being renamed
    EntryInfo from_dir;
    EntryInfo to_dir;
    std::string old_name;
    std::string new_name;
};

void write_rename(Writer& w, const RenameRequest& q);

constexpr int32_t kSetAttrMode = 1;
constexpr int32_t kSetAttrUserId = 2;
constexpr int32_t kSetAttrGroupId = 4;
constexpr int32_t kSetAttrModificationTime = 8;
constexpr int32_t kSetAttrLastAccessTime = 16;

// Wire order is mode, mtime, atime, uid, gid (SetAttrMsg serializer), not declaration order.
struct SetAttrRequest {
    int32_t valid_attribs = 0;
    int32_t mode = 0;
    int64_t modification_time = 0;
    int64_t last_access_time = 0;
    uint32_t user_id = 0;
    uint32_t group_id = 0;
    EntryInfo entry;
};

void write_set_attr(Writer& w, const SetAttrRequest& q);

struct StatStoragePathResp {
    int32_t result = 1;
    int64_t size_total = 0;
    int64_t size_free = 0;
    int64_t inodes_total = 0;
    int64_t inodes_free = 0;
};

void write_stat_storage_path(Writer& w, uint16_t target_id);

void write_entry_only(Writer& w, const EntryInfo& entry);
bool parse_get_file_version_resp(Reader& r, int32_t& result, uint32_t& version);
bool parse_stat_storage_path_resp(Reader& r, StatStoragePathResp& out);

// Result-only responses (RmDir, UnlinkFile, TruncFile, Rename, SetAttr).
bool parse_result_resp(Reader& r, int32_t& result);

// MkDir/MkFile responses: result followed by EntryInfo. Servers send an empty
// EntryInfo even on error; callers must only use it when result == 0.
bool parse_entry_resp(Reader& r, int32_t& result, EntryInfo& out);

struct LookupIntentRequest {
    int32_t intent_flags = 0;
    EntryInfo parent;
    std::string name;
};

void write_lookup_intent(Writer& w, const LookupIntentRequest& q);

struct LookupIntentResp {
    int32_t response_flags = 0;
    int32_t result = 1;  // FhgfsOpsErr_INTERNAL
    bool has_entry = false;
    EntryInfo entry;
};

bool parse_lookup_intent_resp(Reader& r, LookupIntentResp& out);

struct ListDirRequest {
    int64_t server_offset = 0;
    uint32_t limit = 100;
    EntryInfo dir;
    bool filter_dots = true;
};

void write_list_dir(Writer& w, const ListDirRequest& q);

struct ListDirResp {
    int64_t new_offset = 0;
    std::vector<int64_t> offsets;
    int32_t result = 1;  // FhgfsOpsErr_INTERNAL
    std::vector<uint8_t> types;
    std::vector<std::string> ids;
    std::vector<std::string> names;
};

bool parse_list_dir_resp(Reader& r, ListDirResp& out);

struct StripePattern {
    uint32_t type = 0;  // 1=Raid0, 2=Raid10, 3=BuddyMirror
    uint32_t chunk_size = 0;
    uint16_t pool_id = 0;
    uint32_t default_num_targets = 0;
    std::vector<uint16_t> target_ids;         // Raid0/Raid10 stripe targets; BuddyMirror group IDs
    std::vector<uint16_t> mirror_target_ids;  // mirrored leg per stripe target (targets; for
                                              // BuddyMirror resolved secondary target IDs)
    std::vector<uint16_t> node_target_ids;    // actual targets used to find storage nodes when
                                              // target_ids are BuddyMirror group IDs
};

// Consumes the length-prefixed pattern. Raid0 and Raid10 content is decoded; BuddyMirror
// content is decoded into target_ids as buddy group IDs. Client::open_file resolves those
// through GetMirrorBuddyGroups (1047/1048) before using the pattern.
bool read_stripe_pattern(Reader& r, StripePattern& out);

struct PathInfo {
    int32_t flags = 0;
    uint32_t orig_uid = 0;
    std::string orig_parent_id;
};

bool read_path_info(Reader& r, PathInfo& out);

struct OpenFileRequest {
    uint32_t client_id = 1000;
    uint32_t access_flags = kAccessRead;
    EntryInfo file;
};

void write_open_file(Writer& w, const OpenFileRequest& q);

struct OpenFileResp {
    int32_t result = 1;
    std::string file_handle;
    PathInfo path;
    StripePattern pattern;
    uint32_t file_version = 0;
    uint8_t file_state = 0;
    // Echo of the open request; not serialized. Storage requests reuse these flags.
    uint32_t access_flags = kAccessRead;
    // Stable identity for client-side dirty tracking; survives a reopen with a new file
    // handle. Not serialized.
    std::string tracking_id;
};

bool parse_open_file_resp(Reader& r, uint8_t compat_flags, OpenFileResp& out);

struct CloseFileRequest {
    uint32_t client_id = 1000;
    std::string file_handle;
    EntryInfo file;
    int32_t max_used_node_index = 0;
};

void write_close_file(Writer& w, const CloseFileRequest& q);
bool parse_close_file_resp(Reader& r, int32_t& result);

struct ReadLocalFileRequest {
    int64_t offset = 0;
    int64_t count = 0;
    uint32_t access_flags = kAccessRead;
    std::string file_handle;
    uint32_t client_id = 1000;
    PathInfo path;
    uint16_t target_id = 0;
};

void write_read_local_file(Writer& w, const ReadLocalFileRequest& q);

// WriteLocalFile payload is followed by exactly `count` raw data bytes, outside the
// framed message (msgLength excludes them).
struct WriteLocalFileRequest {
    int64_t offset = 0;  // chunk-file-local offset
    int64_t count = 0;
    uint32_t access_flags = kAccessWrite;
    // When true the caller must also set WRITELOCALFILEMSG_FLAG_USE_QUOTA (2) in the
    // header feature flags; the user/group fields then follow accessFlags on the wire.
    bool use_quota = false;
    uint32_t user_id = 0;
    uint32_t group_id = 0;
    std::string file_handle;
    uint32_t client_id = 1000;
    PathInfo path;
    uint16_t target_id = 0;
};

void write_write_local_file(Writer& w, const WriteLocalFileRequest& q);

struct FSyncLocalFileRequest {
    uint32_t session_id = 1000;
    std::string file_handle;
    uint16_t target_id = 0;
};

void write_fsync_local_file(Writer& w, const FSyncLocalFileRequest& q);

// Write response is signed bytes-written; FSync response is a positive FhgfsOpsErr.
bool parse_i64_result(Reader& r, int64_t& result);

// Extended attributes. Wire names carry the Linux namespace prefix ("user.", ...).
// Values are opaque bytes; the server caps them at 61440 bytes and names at 245.
void write_set_xattr(Writer& w, const EntryInfo& entry, std::string_view name,
                     std::span<const uint8_t> value, int32_t flags);
void write_get_xattr(Writer& w, const EntryInfo& entry, std::string_view name, int32_t size);
void write_list_xattr(Writer& w, const EntryInfo& entry, int32_t size);
void write_remove_xattr(Writer& w, const EntryInfo& entry, std::string_view name);

struct XAttrValueResp {
    std::vector<uint8_t> value;
    int32_t size = 0;    // stored value length (useful for size probes)
    int32_t result = 1;  // FhgfsOpsErr
};

bool parse_xattr_value_resp(Reader& r, XAttrValueResp& out);

struct ListXAttrResp {
    std::vector<std::string> names;
    int32_t size = 0;
    int32_t result = 1;
};

bool parse_list_xattr_resp(Reader& r, ListXAttrResp& out);

// Node registration with mgmtd (BeeMsg 1039/1040) and heartbeats (1020).
// Port advertised to mgmtd for asynchronous notifications (BeeGFS client default).
// The client does not listen on it yet, but a zero port makes mgmtd fail datagram sends.
constexpr uint16_t kClientNotificationPort = 8004;

struct NicEntry {
    uint32_t ipv4 = 0;  // host byte order
    std::string name;
    uint8_t nic_type = 0;
};

void write_register_node(Writer& w, std::string_view alias, const NicEntry& nic, uint32_t node_id,
                         uint32_t root_num_id, bool root_mirrored);
struct RegisterNodeResp {
    uint32_t node_num_id = 0;
    uint16_t grpc_port = 0;
    std::string fs_uuid;
};
bool parse_register_node_resp(Reader& r, RegisterNodeResp& out);
// ack_id may be empty; mgmtd answers an Ack (4003) datagram, which the client ignores.
void write_heartbeat(Writer& w, std::string_view alias, std::string_view ack_id,
                     const NicEntry& nic, uint32_t node_id, uint32_t root_num_id,
                     bool root_mirrored);
// Removes this client node from mgmtd (type Client = 3); ack_id may be empty.
void write_remove_node(Writer& w, uint32_t node_id, std::string_view ack_id);

// Invalidation watcher (meta). The handshake binds a connection to the client's Watcher;
// entry watches are registered by Stat/Lookup requests served on handshaken connections.
constexpr uint32_t kInvalidationInvalidReadPos = 1u << 0;
constexpr uint32_t kInvalidationQueueOverflow = 1u << 1;
constexpr uint32_t kInvalidationDisabled = 1u << 2;
constexpr uint32_t kInvalidationUnavailable = 1u << 3;
constexpr uint32_t kInvalidationResyncNeeded = 1u << 4;

void write_handshake(Writer& w, uint32_t client_id);
bool parse_handshake_resp(Reader& r, int32_t& result);
void write_read_invalidations(Writer& w, uint32_t read_pos, bool resync);
struct InvalidationBatch {
    uint32_t error_flags = 0;
    uint32_t end_pos = 0;
    std::vector<std::string> entry_ids;
};
bool parse_read_invalidations_resp(Reader& r, InvalidationBatch& out);

// BeeGFS entry locks (FLockEntry). Flags mirror ENTRYLOCKTYPE_*.
constexpr int32_t kEntryLockUnlock = 1;
constexpr int32_t kEntryLockExclusive = 2;
constexpr int32_t kEntryLockShared = 4;
constexpr int32_t kEntryLockNowait = 8;
void write_flock_entry(Writer& w, uint32_t client_num_id, int64_t client_fd, int32_t owner_pid,
                       int32_t flags, const EntryInfo& entry, std::string_view file_handle,
                       std::string_view ack_id);
constexpr int32_t kEntryLockCancel = 16;

// FLockRange (3027) and FLockAppend (3029): blocking byte-range locks. The request payloads add
// the range/append fields the entry-lock message lacks; the grant arrives as a UDP LockGranted
// (3023) notification, and the client replies Ack (4003). The mirroring suffix
// (u8 requestorNodeType, u32 requestorNodeID) is only present when header flag 0x01 is set.
void write_flock_range(Writer& w, uint32_t client_num_id, uint64_t start, uint64_t end,
                       int32_t owner_pid, int32_t flags, const EntryInfo& entry,
                       std::string_view file_handle, std::string_view ack_id);
void write_flock_append(Writer& w, uint32_t client_num_id, int64_t client_fd, int32_t owner_pid,
                        int32_t flags, const EntryInfo& entry, std::string_view file_handle,
                        std::string_view ack_id);
struct LockGranted {
    std::string lock_ack_id;
    std::string ack_id;
    uint32_t granter_node_id = 0;
};
bool parse_lock_granted(Reader& r, LockGranted& out);
// AckMsg (4003) payload: one plain string (u32 len, bytes, NUL, no padding).
void write_ack(Writer& w, std::string_view ack_id);

// Storage pools (GetStoragePools 1066, empty request / 1067 response). The response also carries
// capacity-pool details; they are validated and skipped, only pool membership is exposed.
struct StoragePoolInfo {
    uint16_t id = 0;
    std::string description;
    std::vector<uint16_t> targets;
    std::vector<uint16_t> buddy_groups;
};
bool parse_storage_pools_resp(Reader& r, std::vector<StoragePoolInfo>& out);

// Mirror buddy groups (GetMirrorBuddyGroups 1047/1048, mgmtd): request is an i32 NodeType
// (1 Meta, 2 Storage); the response is three equal-length u16 lists (group, primary, secondary).
struct BuddyGroup {
    uint16_t group_id = 0;
    uint16_t primary_target = 0;
    uint16_t secondary_target = 0;
};
void write_get_mirror_buddy_groups(Writer& w, uint32_t node_type);
bool parse_mirror_buddy_groups_resp(Reader& r, std::vector<BuddyGroup>& out);

// Quota (GetQuotaInfo 2097/2098, handled by storage). QuotaDataList omits the usual list totalLen:
// it is u32 count followed by entries (ListSerializationHasLength<QuotaData> = false).
enum class QuotaDataType : int32_t { None = 0, User = 1, Group = 2 };
enum class QuotaQueryType : int32_t {
    None = 0,
    SingleId = 1,
    IdRange = 2,
    IdList = 3,
    AllId = 4,
};
enum class QuotaTargetSelection : uint32_t {
    AllTargetsOneRequest = 0,
    AllTargetsOneRequestPerTarget = 1,
    SingleTarget = 2,
};
struct QuotaQuery {
    QuotaQueryType query = QuotaQueryType::AllId;
    QuotaDataType type = QuotaDataType::User;
    uint32_t id_start = 0;
    uint32_t id_end = 0;
    std::vector<uint32_t> ids;  // IdList only
    QuotaTargetSelection target_selection = QuotaTargetSelection::AllTargetsOneRequest;
    uint16_t target_id = 0;
    uint16_t pool_id = 0;
};
void write_get_quota_info(Writer& w, const QuotaQuery& query);
struct QuotaData {
    uint64_t size = 0;
    uint64_t inodes = 0;
    uint32_t id = 0;
    QuotaDataType type = QuotaDataType::None;
    bool valid = false;
};
struct QuotaInfo {
    uint32_t inode_support = 0;  // 0 UNKNOWN, 1 ALL_BLOCKDEVICES, 2 SOME, 3 NONE
    std::vector<QuotaData> entries;
};
bool parse_get_quota_info_resp(Reader& r, QuotaInfo& out);

}  // namespace beegfs::protocol
