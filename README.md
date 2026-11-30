# BeeGFS Windows client (WinFsp)

A native Windows client for [BeeGFS](https://www.beegfs.io/) 8.4.x. It exposes a BeeGFS file
system as a Windows drive through [WinFsp](https://winfsp.dev/), speaking the BeeGFS binary
message protocol (BeeMsg) directly — no Samba, no FUSE, no WSL.

Written in C++20 with the WinFsp Native API and Winsock over IOCP.

> **Status: laboratory prototype, not production-qualified.** It builds, mounts, and passes the
> test suites described below against a single BeeGFS 8.4.1 server. It is not distributed as a
> ready-to-run binary; see [License](#license) and [Known limitations](#known-limitations).

## Features

Implemented and exercised against a live BeeGFS 8.4.1 server:

- Client-node lifecycle: `RegisterNode` with 50 s ack-checked UDP heartbeats, graceful
  `RemoveNode`, stale-node cleanup.
- Discovery (`GetNodes`, `GetTargetMappings`) and metadata operations: stat, lookup, paged
  directory listing, mkdir, create, unlink, rmdir, rename, truncate, setattr, statfs, file
  versions, extended attributes, symlinks.
- Raid0 read/write planning with parallel stripe segments and chunk-boundary splitting.
- WinFsp adapter: Create/Open (including `CreateEx`/`OverwriteEx`), Cleanup/Close with
  delete-pending handling, asynchronous Read/Write (`STATUS_PENDING`), Flush, file info and
  file-size updates, security descriptors, extended attributes, rename, directory enumeration,
  volume information.
- Memory-mapped read and write, including cross-client mapped-read coherence on top of a
  patched WinFsp driver (patch in `docs/winfsp-cache-purge.patch`).
- Conservative multi-client policy (one writer per file per mount, version-checked reopens) and
  opt-in exclusive/range locks.
- Pooled IOCP connections, async I/O workers, readahead, and bounded caches.
- Windows service mode for mounting at boot.

## Architecture

The layers are strictly separated; the WinFsp adapter contains no BeeGFS protocol logic:

```
WinFsp adapter (src/winfsp)
      ↓
 filesystem engine (src/filesystem)
      ↓
 client core (src/client)  ── metadata + storage engines (src/storage)
      ↓
 transport (src/transport, IOCP) ── BeeMsg codec (src/protocol)
```

See [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) for the call graph,
concurrency model, and design decisions.

## Requirements

### Runtime

- Windows Server 2022 x64 is the validated platform. Windows 10/11 are expected to work but are
  **not verified**.
- WinFsp 2.2. The project links the WinFsp user-mode DLL and, for memory-mapped coherence,
  uses a small patch to the WinFsp kernel driver. Both DLL and driver must be obtained/built
  separately; they are **not** redistributed in this repository.
- A BeeGFS 8.4.x file system reachable over TCP (mgmtd BeeMsg, meta, storage ports).

### Build

- Visual Studio 2022 (MSVC 14.4x) with C++20 support, or the VS 2022 Build Tools.
- CMake ≥ 3.25 and Ninja (or the Visual Studio generator).
- WinFsp 2.2 **headers and import library**. Point CMake at them with
  `-DBEEGFS_WINFSP_INCLUDE=...\inc -DBEEGFS_WINFSP_LIBRARY=...\winfsp-x64.lib`
  (or place the source under `3rd/winfsp/`).
- GoogleTest is fetched automatically by CMake (`FetchContent`) when tests are enabled.

## Build and test

```bat
cmake --preset windows-tests
cmake --build --preset windows-tests
ctest --preset windows-tests --output-on-failure
```

Other presets: `windows-msvc-release`, `windows-msvc-debug`, `windows-asan`,
`windows-benchmarks`. If WinFsp is not available, configure with `-DBEEGFS_BUILD_WINFSP=OFF` to
build the core libraries and unit tests only.

Unit tests run without a server. Integration tests require a live BeeGFS server and are plain
executables; pass the server address explicitly:

```bat
out\build\tests\Debug\live_discovery.exe YOUR_BEEGFS_MGMTD_HOST
out\build\tests\Debug\live_read.exe      YOUR_BEEGFS_MGMTD_HOST
out\build\tests\Debug\live_write.exe     YOUR_BEEGFS_MGMTD_HOST
```

All write/delete tests use a disposable directory on the server. Point them only at test data
you can lose.

## Usage

Mount a drive (WinFsp must be installed and the driver loaded):

```bat
beegfs_mount.exe X: YOUR_BEEGFS_MGMTD_HOST
```

Unmount with `beegfs_mount.exe -u X:` or by stopping the process. Service-mode installation
scripts are under `packaging/win64/`; verification and qualification scripts are under `scripts/`.

## Configuration

- **Identity mapping.** Windows accounts are mapped to BeeGFS UID/GID by an explicit config file
  (`identity.conf`, or the path in `BEEGFS_IDENTITY_FILE`). There is no implicit mapping between
  Windows SIDs and BeeGFS identities. A sample is in
  [packaging/win64/identity.conf.example](packaging/win64/identity.conf.example).
- **Tuning.** Runtime behavior is controlled by environment variables (`BEEGFS_META_CACHE_MS`,
  `BEEGFS_MMAP_COHERENCE_MS`, `BEEGFS_STORAGE_CONCURRENCY`, `BEEGFS_WRITE_LOCKS`, ...).

## Testing

The suite includes unit tests, live integration tests, WinFsp conformance runs, multi-client and
memory-map coherence tests, fault-injection probes, and throughput benchmarks.

## Known limitations

Highlights:

- Single-server, single-storage-target verification. Raid10/buddy-mirror failover is unit-tested
  only.
- No cross-client leases. Range/exclusive locks are opt-in and not distributed.
- Requested `FILE_SHARE_*` modes are enforced only locally by WinFsp.
- Windows page-cache invalidation for open mapped handles relies on the patched WinFsp driver;
  a coherence poll provides a fallback.
- xattr persistence requires `storeClientXAttrs=true` on the metadata server.
- Not qualified for Windows 10/11, multi-machine clusters, 72-hour soaks, or power loss.

## Contributing

See [CONTRIBUTING.md](CONTRIBUTING.md). Security issues must not be filed as public issues; see
[SECURITY.md](SECURITY.md).

## License

Licensed under the **GNU Affero General Public License, version 3 only (AGPL-3.0-only)**.
See [LICENSE](LICENSE) for the full text. This is a strong network-copyleft license: if you run a
modified version to provide a network service, you must offer its source to the users of that
service.

Third-party terms differ and are listed in [NOTICE](NOTICE): BeeGFS is used as a protocol
reference only (BeeGFS License Agreement), and WinFsp is GPLv3 with a FLOSS exception. The
WinFsp driver patch in `docs/` remains under WinFsp's license. Publishing compiled WinFsp
binaries with this client would create additional GPLv3/AGPL obligations; obtain legal review
first.

## Security reporting

See [SECURITY.md](SECURITY.md).
