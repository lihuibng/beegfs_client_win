# BeeGFS 8.4 Protocol Compatibility Matrix

Status date: 2026-11-19. Server: BeeGFS 8.4.1 at `192.0.2.10`, auth and TLS disabled.

Status vocabulary: **CONFIRMED** = exercised against the live server and parsed; **DECODED** =
request bytes verified but response body not fully decoded; **UNKNOWN** = not yet implemented or
not determinable from the pinned source without further work.

## Wire primitives

Byte order is little-endian throughout. The 40-byte BeeMsg header is:

| Offset | Size | Field |
|---:|---:|---|
| 0 | 4 | `msgLength` (total, including header) |
| 4 | 2 | `msgFeatureFlags` (message-specific) |
| 6 | 1 | `msgCompatFeatureFlags` (backward-compatible hints) |
| 7 | 1 | `msgFlags` (mirroring flags: 0x01 buddy-second, 0x02 selective ack, 0x04 sequence) |
| 8 | 8 | `msgPrefix` = `0x42474653 << 32` (`BEEGFS_DATA_VERSION` is 0) |
| 16 | 2 | `msgType` (opcode) |
| 18 | 2 | `msgTargetID` |
| 20 | 4 | `msgUserID` (default `0xFFFFFFFF`, 0 means root) |
| 24 | 8 | `msgSequence` |
| 32 | 8 | `msgSequenceDone` |

Composite encodings (`3rd/beegfs/common/source/common/toolkit/serialization/Serialization.h`,
`SerializeStr.cpp`, and `client_module/source/common/toolkit/Serialization.c`):

| Type | Encoding |
|---|---|
| `stringAlign4` | `u32 len`, `len` bytes, `NUL`, then pad **after** the field until the field size is a multiple of 4 |
| Plain string (CStr) | `u32 len`, `len` bytes, `NUL`; no padding |
| List / vector | `u32 totalLen` (includes this 4-byte field), `u32 count`, elements |
| String list | `u32 totalLen` (includes this field), `u32 count`, then each string as a bare NUL-terminated string |
| Map | `u32 count`, then key/value pairs with the declared key/value types |
| `bool` | 1 byte (0 or 1) |
| `EntryInfo` | `u32 entryType`, `i32 featureFlags`, stringAlign4 parentEntryID, stringAlign4 entryID, stringAlign4 fileName, `u32 ownerNodeID`, `u16` padding |

`DirEntryType`: INVALID 0, DIRECTORY 1, REGULARFILE 2, SYMLINK 3, BLOCKDEV 4, CHARDEV 5, FIFO 6,
SOCKET 7. `NodeType`: Invalid 0, Meta 1, Storage 2, Client 3, Mgmt 4.

Root `EntryInfo` (meta node `1`, non-mirrored): parentEntryID `""`, entryID `"root"`, fileName
`""`, entryType `DIRECTORY`, featureFlags `0`, ownerNodeID `1`.

## Implemented and verified

| Operation | ID (req/resp) | Request | Response | Verification |
|---|---:|---|---|---|
| GetNodes | 1017 / 1018 | `u32 nodeType` | `u32 count`; per node: CStr alias, NIC list (`u32 totalLen, u32 count`, 24-byte IPv4 NIC entries), `u32 numId`, `u16 portUDP`, `u16 portTCP`, `u8 nodeType`; then `u32 rootNumId`, `u8 isRootMirrored`. **TCP connections must use portTCP**; the unit fixture now writes distinct values to pin the order. | CONFIRMED live for meta/storage/client/mgmt |
| GetTargetMappings | 1025 / 1026 | empty body | `u32 count`; per entry `u16 targetId`, `u32 nodeId` | CONFIRMED live (target 1 → node 1) |
| GetHighResStats | 2051 / 2052 | `i64 lastStatsTimeMS` | opaque stats payload | CONFIRMED live (3124-byte response) |
| GetEntryInfo | 2045 / 2046 | `EntryInfo` | `i32 result`, StripePattern, PathInfo, RemoteStorageTarget, `u16 mirrorNodeID`, `u32 numSessionsRead`, `u32 numSessionsWrite`, `u8 fileDataState` | Request/root response CONFIRMED; response body not yet decoded (61 bytes observed, `result=0`) |
| ListDirFromOffset | 2029 / 2030 | `i64 serverOffset`, `u32 dirListLimit`, `EntryInfo`, `bool filterDots` | `i64 newServerOffset`, `i64` list of offsets, `i32 result`, `u8` list of entry types, string list of entry IDs, string list of names | CONFIRMED live; root returns only `.`/`..` when `filterDots=0` and zero entries when filtered |
| LookupIntent (plain) | 2059 / 2060 | `i32 intentFlags=0`, parent `EntryInfo`, `stringAlign4 entryName` | `i32 responseFlags`, `i32 lookupResult`, then `EntryInfo` on success | CONFIRMED live (`hello.txt` → `1-6AFD4737-1`) |
| Stat | 2015 / 2016 | `EntryInfo` | `i32 result`, `StatData` in `StatDataFormat_NET` (flags, mode, u64 numBlocks, 4×i64 timestamps, i64 fileSize, nlink, metaVersion, uid, gid); optional parent info if the header feature flag is set | CONFIRMED live; `hello.txt` fileSize=6 |
| OpenFile | 3001 / 3002 | `u32 clientNumID`, `u32 accessFlags`, `EntryInfo` | `i32 result`, `rawString4 fileHandleID`, `PathInfo`, `StripePattern`, `u32 fileVersion` (optional `u8 fileState` if compat flag 1) | CONFIRMED live; returned handle `3B81A15D#1-6AFD4737-1`, `PathInfo{flags=1,origUID=0,origParent=0-6AFD4737-1}`, Raid0 chunk 524288 targets `[1]` |
| ReadLocalFileV2 | 3019 | `i64 offset`, `i64 count`, `u32 accessFlags`, `rawString4 fileHandleID`, `u32 clientNumID`, `PathInfo`, `u16 targetID` | **raw stream, not a BeeMsg response**: repeated `i64 length`; `>0` followed by length data bytes, `0` = EOF, `<0` = `-FhgfsOpsErr` | CONFIRMED live; read `hello\n` (6 bytes) from storage target 1 |
| CloseFile | 3003 / 3004 | `u32 clientNumID`, `stringAlign4 fileHandleID`, `EntryInfo`, `i32 maxUsedNodeIndex` | `i32 result` | CONFIRMED via the product client; `live_read` closes the handle |

| SetXAttr | 2107 / 2108 | `EntryInfo`, CStr name, `u32 count` + raw value bytes, `i32 flags` | `i32 result` | DECODED + live: 8.4.1 meta answers `NOT_SUPP (29)` with `storeClientXAttrs=false` |
| GetXAttr | 2103 / 2104 | `EntryInfo`, CStr name, `i32 size` (max bytes; 0 = probe) | `u32 count` + raw value bytes, `i32 size`, `i32 returnCode` | DECODED (source: GetXAttrRespMsg.h); server clamps size >61440 to 61441 and returns `RANGE` rather than truncating |
| ListXAttr | 2101 / 2102 | `EntryInfo`, `i32 size` (server ignores it) | string list (names without prefixes, split on NUL), `i32 size`, `i32 returnCode` | DECODED (source); error shape is an empty list with totalLen 8 |
| RemoveXAttr | 2105 / 2106 | `EntryInfo`, CStr name | `i32 result` | DECODED + live: `NOT_SUPP (29)` as above |

Product implementation status (2026-11-18): the same operations are implemented in
`beegfs_protocol` / `beegfs_client` and exercised by `tests/integration/live_discovery.cpp` and
`live_read.cpp`. The probe remains an independent cross-check.

Implemented after the initial audit (also in `beegfs_protocol`, unit-tested with golden bytes):

| Operation | ID (req/resp) | Wire shape (see `include/beegfs/protocol/messages.h`) | Verification |
|---|---:|---|---|
| MkDir / MkFile / RmDirEntry / UnlinkFile | 2001/2002, 2005/2006, 2057/2058, 2007/2008 | `EntryInfo` parent, CStr/stringAlign4 name, `i32 mode`/uid/gid as applicable; response `i32 result` (+ `EntryInfo` for create) | CONFIRMED live (`live_mutation`, `live_hardlink`-free unlink/rmdir) |
| TruncFile / Rename / SetAttr | 2019/2020, 2023/2024, 2025/2026 | Trunc: `i64 size`, `EntryInfo`; Rename: `u32 type`, two `EntryInfo`s + names; SetAttr: valid mask then mode/mtime/atime/uid/gid | CONFIRMED live (`live_write` truncate, `live_twoclient` rename) |
| WriteLocalFile / FSyncLocalFile | 3009/3010, 3013/3014 | Write request like ReadLocalFileV2 plus payload; with feature flag USE_QUOTA (2) the body carries `u32 userID, u32 groupID` after `accessFlags`; SESSION_CHECK is flag 1 for read/write and 2 for fsync and must only be set once the storage session already exists (the first I/O creates it, otherwise storage reports STORAGE_SRV_CRASHED). Write result is signed `i64` bytes, fsync result positive `FhgfsOpsErr` | CONFIRMED live (`live_write`, `integrity_test`, `live_twoclient` after enabling the flags) |
| AuthenticateChannel | 4007 | `u64` = first 8 bytes of SHA-256 over `conn.auth`, little-endian (HashTk::authHash); request-only, no response | Implemented (optional `BEEGFS_AUTH_FILE`); golden hash test (sha256("abc")); not live-tested because the lab server disables auth |
| GenericResponse | 4009 | `i32 code` (0 TRYAGAIN, 1 INDIRECTCOMMERR) + string | Mapped to `Again`/`Communication`; source `control/GenericResponseMsg.h` |
| File version | 3033/3034, 3035/3036 | `EntryInfo`; bump/get `u32` version | CONFIRMED live (bump on close; `live_twoclient` observes v2) |
| SetXAttr family | 2101–2108 | see xattr rows above | CONFIRMED live with `storeClientXAttrs=true` (ACL/EA remount) |
| MkFileWithPattern | 2053 / 2054 | uid, gid, mode, umask, EntryInfo, stringAlign4 name, Raid0 pattern (no-pool flag), zero RemoteStorageTarget; response result + EntryInfo | CONFIRMED live: 1/4/8/16 MiB chunk files created and used for the duplex benchmark |
| FLockEntry | 3025/3026 | `u32 clientNumID`, `i64 fd`, `i32 pid`, `i32 flags`, `EntryInfo`, stringAlign4 handle, stringAlign4 ackID; result `i32` (WOULDBLOCK=16) | CONFIRMED live opt-in (`live_locks`, `live_lock_stale`) |
| RegisterNode / Heartbeat / RemoveNode | 1039/1040, 1020/Ack 4003, 1013/1014 | Register: u64 versions, CStr alias, NIC list (24-byte network-order IPv4 entries), NodeType, IDs, portUDP/TCP 8004, machine UUID; heartbeat adds stringAlign4 ackID | CONFIRMED live (registered ID, acked heartbeat, graceful removal) |
| Handshake / ReadInvalidations | 1073/1074, 1075/1076 | Handshake `u32 clientNumID` → `i32 result`; ReadInvalidations `u32 readPos, u8 resync` → `u32 errorFlags, u32 count, u32 endPos`, count×12-byte InodeId (`%X-%X-%X`, all-zero → `root`) | CONFIRMED live (`live_invalidation`, meta `sysRemoteInvalEnabled=true`) |

Source references:

- IDs: `3rd/beegfs/common/source/common/net/message/NetMessageTypes.h`
- GetNodes: `.../nodes/GetNodesMsg.h`, `.../nodes/GetNodesRespMsg.h`, `.../nodes/Node.h`
  (`Node::VectorDes`, `operator%` for `std::vector<NodeHandle>`); Rust
  `3rd/beegfs-rust/shared/src/bee_msg/node.rs`
- GetTargetMappings: `.../nodes/GetTargetMappingsMsg.h`, `.../nodes/GetTargetMappingsRespMsg.h`
  (`std::map<uint16_t, NumNodeID>`); Rust `shared/src/bee_msg/target.rs`
- GetHighResStats: `.../storage/GetHighResStatsMsg.h`
- GetEntryInfo: `.../storage/attribs/GetEntryInfoMsg.h`, `GetEntryInfoRespMsg.h`
- ListDirFromOffset: `.../storage/listing/ListDirFromOffsetMsg.h`, `.../RespMsg.h`; C serializer
  `3rd/beegfs/client_module/source/common/net/message/storage/listing/ListDirFromOffsetMsg.c`
- EntryInfo: `.../common/storage/EntryInfo.h`; C serializer
  `client_module/source/common/storage/EntryInfo.c`
- Server handlers: `3rd/beegfs/meta/source/net/message/storage/listing/ListDirFromOffsetMsgEx.cpp`,
  `.../storage/attribs/GetEntryInfoMsgEx.cpp`; Rust `mgmtd/src/bee_msg/get_nodes.rs`,
  `get_target_mappings.rs`

## Session / connection behavior

- With auth disabled, no `AuthenticateChannel` (4007) is required. With auth enabled, the client
  sends `AuthenticateChannel{u64 secret}` where the secret is the little-endian first 8 bytes of
  SHA-256 over the `conn.auth` file.
- No session open is required for `GetEntryInfo` or `ListDirFromOffset`; the root directory is
  referenced directly by entry ID `"root"`.
- File reads use `OpenFile` (3001) against meta, then `ReadLocalFileV2` (3019) against the storage
  target. `OpenFile` uses `clientNumID` as the session key; a Windows client must use a stable
  client node ID. The response supplies `fileHandleID`, `PathInfo`, and the stripe pattern.
- `ReadLocalFileV2` does not reply with a BeeMsg header: the storage daemon writes a sequence of
  little-endian `int64` lengths and data chunks, ending with `0` (EOF) or a negative
  `-FhgfsOpsErr` error code.
- `OpenLocalFile` (3005) exists in the opcode table but was not needed for this lazy-open path.

## Decoded from source, not implemented (2026-11-20)

These layouts are read from the pinned C++ serializers, so they are **DECODED**, not CONFIRMED:
none has been sent to the lab server. Each needs a golden-byte unit test and a probe mode before
product use. Do not guess field order; if the code below and the serializer disagree, the
serializer wins.

| Operation | ID (req/resp) | Source |
|---|---:|---|
| FLockRange / FLockAppend / LockGranted | 3027/3028, 3029/3030, 3023 | `.../session/locking/FLockRangeMsg.h`, `FLockAppendMsg.h`, `LockGrantedMsg.h`; CONFIRMED live incl. UDP grant (NOWAIT refusal and blocking grant after unlock) |
| GetStoragePools | 1066 / 1067 | `.../nodes/storagepools/GetStoragePoolsMsg.h`, `GetStoragePoolsRespMsg.h`, `common/storage/StoragePool.h`; CONFIRMED live (pool 1 `storage_pool_default`, target 1) |
| GetQuotaInfo | 2097 / 2098 | `.../storage/quota/GetQuotaInfoMsg.h`; handled by **storage**, not mgmtd (mgmtd answers GenericResponse "Unhandled msg") |
| SetQuota / GetDefaultQuota | 2075/2076, 2109/2110 | Defined in this tree but no daemon handler; do not implement client side |
| OpenLocalFile | 3005 / 3006 | Not needed for the lazy-open read path observed |
| GetMirrorBuddyGroups | 1047 / 1048 | `.../nodes/GetMirrorBuddyGroupsMsg.h`, `RespMsg.h`; DECODED and live (request i32 NodeType; response three equal u16 lists: group, primary, secondary). Lab returns 0 groups (single target) |
| Buddy-mirror / resync control messages | — | not needed on this single-target lab |
| RDMA transports | — | out of scope for the MVP |

Encoding rules used below (see Wire primitives): `rawString` align 4 is `u32 len, bytes, NUL, pad`;
`std::string` is align 1 (`u32 len, bytes, NUL`, **no** padding); vectors/sets carry
`u32 totalLen, u32 count` (`ListSerializationHasLength` defaults true); maps carry only
`u32 count` + pairs (`MapSerializationHasLength` defaults false). Both trait defaults are in
`common/toolkit/serialization/Serialization.h`.

### Locking: FLockRange / FLockAppend / LockGranted

FLockRange (3027) request, in order:

| Field | Encoding |
|---|---|
| `clientNumID` | u32 (NumNodeID) |
| `start` | u64 |
| `end` | u64 |
| `ownerPID` | i32 (informative only; shared across `fork()`) |
| `lockTypeFlags` | i32 (`ENTRYLOCKTYPE_*`) |
| `entryInfo` | EntryInfo by value (38-byte base + strings) |
| `fileHandleID` | rawString align 4 |
| `lockAckID` | rawString align 4; the client-chosen ID for the later grant notification |

FLockAppend (3029) request: `clientNumID u32`, `clientFD i64`, `ownerPID i32`,
`lockTypeFlags i32`, EntryInfo, `fileHandleID` rawString4, `lockAckID` rawString4.
Both responses are `SimpleIntMsg` (`i32 result`); `FhgfsOpsErr_WOULDBLOCK = 16` means the lock was
not granted immediately.

`ENTRYLOCKTYPE_*` (`common/storage/StorageDefinitions.h`): UNLOCK 1, EXCLUSIVE 2, SHARED 4,
NOWAIT 8, CANCEL 16. Flags combine, e.g. exclusive + no-wait = 10 (what the current opt-in
`FLockEntry` path uses).

`MirroredMessageBase::serializePayload` (`common/net/message/NetMessage.h`) appends
`u8 requestorNodeType, u32 requestorNodeID` **only** when header `msgFlags` has bit `0x01`
(`Flag_BuddyMirrorSecond`). FLockEntry, FLockRange and FLockAppend all use this base.

Blocking grants: a request without NOWAIT that cannot be granted immediately is queued by the
meta; when granted, the meta sends an unsolicited **LockGranted (3023)** over **UDP** to the
client's registered notification port (the port advertised in RegisterNode, 8004 here). Payload:
`lockAckID` rawString4, `ackID` rawString4, `granterNodeID u32`; the client must reply `AckMsg`
(4003) carrying `ackID`. Source: `meta/source/components/worker/LockRangeNotificationWork.cpp`
(constructs the message and calls `dgramLis->sendBufToNode`), retries `tuneLockGrantWaitMS` ×
`tuneLockGrantNumRetries` (333 ms × 15 ≈ 5 s); missing acks make the meta unlock again, and more
than one missing ack cancels all waiters. `LockEntryNotificationWork.cpp` is the entry-lock twin.

Windows implication: the product now binds UDP 8004 for the opt-in range-lock path
(`BEEGFS_RANGE_LOCKS=1`, `Client::range_lock`) and Ack's LockGranted automatically. Inbound UDP
8004 must be permitted by Windows Firewall or the grant never arrives. Windows `LockFileEx` does
not reach this path: WinFsp's `IRP_MJ_LOCK_CONTROL` is handled inside the driver by FsRtl
(`3rd/winfsp/src/sys/lockctl.c`), with no user-mode callback, so byte-range locks taken through
the mounted drive stay local to that machine. Because a lost ack revokes the grant, callers must
keep their own wait/retry state machine.

Live 2026-11-20 (`live_range_lock 192.0.2.20`): A's exclusive NOWAIT range was granted and B was
refused with `FhgfsOpsErr_WOULDBLOCK=16` (mapped to `Error::Locked`), confirming the FLockRange
request layout. With an inbound UDP 8004 rule scoped to the direct-link subnet (`192.0.2.0/30`),
B's blocking request then received the meta LockGranted notification, acknowledged it, and
returned success after A unlocked — the whole blocking grant path is CONFIRMED live.

### Storage pools (1066 / 1067)

Request body is empty (`SimpleMsg`). Response is a length-prefixed vector of StoragePool
(`ListSerializationHasLength<StoragePool>` is the default true):

```
u32 totalLen | u32 count | StoragePool × count
```

Each StoragePool (`common/storage/StoragePool.h`):

| Field | Encoding |
|---|---|
| `id` | u16 (StoragePoolId) |
| `description` | std::string: u32 len, bytes, NUL — align 1, no padding |
| `members.targets` | set<uint16_t>: u32 totalLen, u32 count, u16× |
| `members.buddyGroups` | same set encoding |
| `targetsCapacityPools` | see below (`TargetCapacityPools.h`) |
| `buddyCapacityPools` | `NodeCapacityPools.h`: `pools` only, same vector-of-sets encoding (elements are node IDs) |

`TargetCapacityPools` serializes three members:
`pools` (`vector<set<u16>>`: outer totalLen+count, then per pool totalLen+count+u16×; index 0
NORMAL, 1 LOW, 2 EMERGENCY per `CapacityPoolType.h`), `groupedTargetPools`
(`vector<map<NumNodeID, set<u16>>>`: same outer encoding, each map is u32 count +
(u32 nodeID + inner set)), and `targetMap` (`map<u16, NumNodeID>`: u32 count +
(u16 targetID, u32 nodeID)).

The vector/set vs map length asymmetry is the easiest way to produce an unparseable frame.

### Mirror buddy groups (1047 / 1048)

Request is `SimpleIntMsg`: `i32 nodeType` (1 meta, 2 storage). Response carries three
`UInt16List`s (each `u32 totalLen, u32 count, u16×`): buddy group IDs, primary target IDs,
secondary target IDs; the client requires equal lengths. `Client::open_file` maps a BuddyMirror
pattern's group IDs to primary/secondary targets with this, then reads fall back to the secondary
leg. Live 2026-11-20 (`live_mgmt 192.0.2.20`): 0 storage groups, as expected on the single-target
lab.

### Quota (2097 / 2098)

GetQuotaInfo is handled only by the storage daemon (`GetQuotaInfoMsgEx.cpp`); sending it to mgmtd
returns GenericResponse "Unhandled msg" (observed 2026-11-20). SetQuota (2075) and GetDefaultQuota
(2109) have no handler anywhere in the 8.4.1 tree.

GetQuotaInfo request: `i32 queryType`, `i32 type`, then a queryType-dependent field, then
`u32 targetSelection`, `u16 targetNumID`, `u16 storagePoolId`.

- queryType 0 NONE, 1 SINGLE_ID (u32 id), 2 ID_RANGE (u32 start, u32 end),
  3 ID_LIST (`list<unsigned>`: u32 totalLen, u32 count, u32×), 4 ALL_ID.
- type 0 NONE, 1 USER, 2 GROUP (`QuotaData.h`).
- targetSelection 0 ALL_TARGETS_ONE_REQUEST, 1 ALL_TARGETS_ONE_REQUEST_PER_TARGET,
  2 SINGLE_TARGET (`GetQuotaConfig.h`). Sent to mgmtd, `storagePoolId` selects the pool.

GetQuotaInfo response:

```
u32 quotaInodeSupport | QuotaDataList
```

`quotaInodeSupport`: 0 UNKNOWN, 1 ALL_BLOCKDEVICES, 2 SOME_BLOCKDEVICES, 3 NO_BLOCKDEVICES.
`QuotaDataList` is `list<QuotaData>` with `ListSerializationHasLength<QuotaData>` specialized to
**false** (`QuotaData.h`), so it is `u32 count` + elements, **no totalLen**. Each QuotaData:
`u64 size, u64 inodes, u32 id, i32 type, u8 valid`. Max count is
`(NETMSG_MAX_PAYLOAD_SIZE - 1024 - 4) / sizeof(QuotaData)`.

SetQuota (2075/2076) would be `u16 storagePoolId` + QuotaDataList and GetDefaultQuota (2109)
`u16 storagePoolId` / four u64s, but neither has a daemon handler in this tree, so the client does
not implement them. ALL_TARGETS_ONE_REQUEST asks one storage node for all of its targets.
Live 2026-11-20 (`live_mgmt 192.0.2.20`): GetQuotaInfo(USER/GROUP, ALL_ID) returned
`inode_support=1` (ALL_BLOCKDEVICES) and an empty entry list (no quota set on the lab).

Alignment with upstream: the official `beegfs` CLI reads quota over the mgmtd gRPC management API
(`GetQuotaLimits`/`GetQuotaUsage`, `3rd/beegfs-go/ctl/pkg/ctl/quota/quota.go`); our BeeMsg path
queries the storage daemon's `GetQuotaInfoMsgEx`, which is the same per-pool USER/GROUP data the
C++ daemons use. Quota stays server-enforced with BeeGFS semantics (per storage pool, uid/gid);
no Windows volume-quota API is faked on top of it.

Windows mapping: BeeGFS quota is per storage pool, Windows quotas are per volume and per user;
there is no quota API exposed by the adapter today, and mapping one onto the other is a semantic
decision to make before implementing.

Each row above still requires: a golden-byte unit test, a probe mode, and an observed live
response recorded here.

## Repro

```bash
tests\protocol\probe\build.bat
tests\protocol\probe\probe.exe --host 192.0.2.10 --type meta
tests\protocol\probe\probe.exe --host 192.0.2.10 --targets
tests\protocol\probe\probe.exe --host 192.0.2.10 --root-info
tests\protocol\probe\probe.exe --host 192.0.2.10 --list-root --dots
tests\protocol\probe\probe.exe --host 192.0.2.10 --list-id 0-6AFD4737-1 --dots
tests\protocol\probe\probe.exe --host 192.0.2.10 --lookup --entry-id 0-6AFD4737-1 \
    --name hello.txt --entry-type dir
tests\protocol\probe\probe.exe --host 192.0.2.10 --open --entry-id 1-6AFD4737-1 \
    --parent-id 0-6AFD4737-1 --name hello.txt --entry-type file
tests\protocol\probe\probe.exe --host 192.0.2.10 --read \
    --file-handle "3B81A15D#1-6AFD4737-1" --client-id 1000 --path-flags 1 --orig-uid 0 \
    --orig-parent 0-6AFD4737-1 --target 1 --offset 0 --count 64
```

The probe is a research/regression tool, not product code; its encodings must move into the
product's protocol layer with golden-byte unit tests when M2 starts.
