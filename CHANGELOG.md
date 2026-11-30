# Changelog

Format: keep human-readable; group by release once versioning starts.

## 0.3.28 — unreleased public snapshot (2026-11-25)

First snapshot prepared for open-source publication. Not distributed as a binary.

Included:

- BeeMsg codec, transport (IOCP), client core, metadata and storage engines.
- WinFsp adapter and `beegfs_mount`, service mode.
- Directory enumeration, file I/O, mmap read/write, symlinks, ACLs, extended attributes.
- Multi-client policy, opt-in locks, push invalidation and coherence poll.
- Unit tests and live integration tests, benchmarks, fault-injection probes.
- Architecture, protocol, operations, testing and limitations documentation.

Known gaps at this snapshot: Windows 10/11 unverified; single storage target; no distributed
leases; no power-loss or multi-machine qualification. See `docs/STATUS.md`.
