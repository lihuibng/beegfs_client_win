# Architecture

Status: living document. The layer boundaries are fixed; implementation status and evidence are in
`README.md`.

## Layer diagram

```text
Windows applications
        |
Windows file APIs (CreateFile/ReadFile/WriteFile/FindNextFile/mmap/Flush)
        |
WinFsp kernel driver + user-mode runtime
        |
WinFsp Adapter                      <-- no BeeGFS wire/protocol logic
        |
Filesystem Engine                   <-- paths, nodes, handles, Win32 semantics
        |
+----------------+----------------+
| Metadata Engine| Data Engine    |
| Metadata cache | Data cache     |
+----------------+----------------+
        |
BeeGFS Client Core                  <-- node store, sessions, retries, errors
        |
+-----------+-----------+-----------+
| Management| Metadata  | Storage   |
| Client    | Client    | Client    |
+-----------+-----------+-----------+
        |
Transport Engine (Winsock TCP + IOCP)
        |
BeeGFS 8.4.x servers
```

Rules: the adapter never parses BeeMsg; metadata and storage engines never touch Win32/NTSTATUS
directly; one central error mapper owns all translations.

## Key domain model

- `FileNode` is the file object (entry ID, metadata, size, generation, reference count); it is not
  identified by its path.
- `FileHandle` is an open instance (access/share modes, handle ID, cleanup/closed flags) holding a
  `shared_ptr<FileNode>`.
- `Cleanup` and `Close` are distinct: Cleanup may be called once per handle and can fail; Close is
  the final release and must not free memory still referenced by async I/O.
- Rename-while-open and delete-pending must work; pending I/O holds references to every object and
  buffer it uses.

## Request and concurrency model

- IOCP-driven transport with bounded worker pools, bounded request queues, and backpressure.
- Request state machine: CREATED → QUEUED → SUBMITTED → COMPLETING → COMPLETED, with exactly-once
  completion and cancellation handling.
- No global I/O lock. Per-file/per-node locks, shared/exclusive where justified; never hold a
  metadata lock while waiting on a storage response.
- Callbacks that support `STATUS_PENDING` may complete asynchronously; others must not block
  dispatcher workers on network I/O.

## Protocol layers

- BeeMsg over TCP for management discovery, metadata, and storage I/O.
- gRPC/protobuf only for optional management-API features (not the data path).
- Wire encodings and per-opcode details: `docs/PROTOCOL.md`.

## Caches

- Metadata: path → node cache and stat cache keyed by entry ID (bounded, 1 s TTL by default,
  `BEEGFS_META_CACHE_MS`), a 10 s statfs cache, a bounded file-version map, and push invalidation
  from the meta watcher (`ReadInvalidations`) that drops all three for an entry. Mutations
  invalidate locally as well. A global/entry validation stamp is bumped by invalidations (and by
  watcher lost-sync, which invalidates everything, like `InvalReader`); each open handle compares
  its stamp before Read/Write/GetFileInfo and, when it moved, re-stats and drops its readahead.
- Data: Windows Cached I/O (WinFsp `FlushAndPurgeOnCleanup`) is the authoritative file cache; the
  client does not duplicate it with a write-back cache. User space adds only a bounded 4 MiB
  read-only readahead per open handle, discarded on write/truncate. This is the §10.2 evaluation:
  dirty ranges and write combining are owned by the Windows Cache Manager, so the adapter cannot
  lose dirty data it never buffered. In-flight storage transactions are bounded by a per-process
  semaphore (default 4) and by the 8-reader / 4-writer parallel segment pools.

## Striping and I/O

- Implement the real `StripePattern` semantics (`Raid0`, `Raid10`, `BuddyMirror`) and split at
  chunk boundaries. No simplified round-robin.
- Parallel per-target requests, completion aggregation, error collection, and application-visible
  ordering preservation.
- A timed-out write is an unresolved outcome; never assume it did not commit.

## Flush and mmap

- Persistence levels L0–L4 (application memory → Windows writeback → filesystem request → BeeGFS
  storage operation → server-confirmed persistence). "Durable" is never used without a level.
  Concrete mapping here: L1 = Windows flush of its cached pages; L2 = the adapter `Write` call
  completed; L3 = the storage daemon acknowledged `WriteLocalFile`; L4 = `FSyncLocalFile`
  acknowledged. Because writes are write-through at L2/L3, `FlushFileBuffers` (WinFsp `Flush`)
  performs L4. `FlushViewOfFile` only pushes mapped pages to L1 — it is not a BeeGFS fsync.
- Flush barriers do not succeed while earlier writes in the barrier are unresolved: each open
  handle has a shared/exclusive barrier; writes hold it shared, `Flush` and `Close` take it
  exclusively, so `FSyncLocalFile` is issued only after every earlier write on that handle has
  returned (tested by `FilesystemFlushBarrier`). A failed FSync is returned as an error, never as
  success.
- mmap read and write are first-class; support is claimed only after the §9/§16.4 C++ and Python
  tests pass. Initial multi-client policy is single-writer/multiple-reader.

## Identity and security

- Windows SID and BeeGFS UID/GID are not interchangeable; mapping is explicit configuration.
- Connection authentication uses the shared `conn.auth` secret (SHA-256, first 8 bytes,
  little-endian) and is disabled only when the server configuration disables it.
- Management gRPC TLS validation policy is configuration, not an implicit default.
- Secrets are never logged.

## Testing boundary

- Unit tests may use mocks. Integration tests use the real server at `192.0.2.10` and only
  disposable data in a dedicated test directory.
- Report implemented / compiled / unit-tested / integration-tested / stress-tested /
  production-qualified separately.
