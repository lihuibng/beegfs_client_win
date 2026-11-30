# Linux reference tests

POSIX-syscall tests for the BeeGFS **Linux** client. They mirror the Windows semantics harness so
the same operations can be compared across both clients on the same server. This script has not
been executed by the Windows-client team (no Linux client under test); its results are
**NOT VERIFIED** until an operator runs it on the Linux client mount and records the JSONL.

## Run

On a Linux machine with the BeeGFS client mounted (the lab server has `/mnt/beegfs`):

```bash
python3 tests/linux_reference/linux_semantics.py \
    --root /mnt/beegfs/win-mut/linux-ref \
    --jsonl /tmp/linux-semantics.jsonl --seed 1
```

The root must be a disposable directory on the BeeGFS mount. Every case gets a fresh subdirectory
under `linux-ref-<pid>/`; a run with failures keeps its directory as evidence, a clean run removes
it. Exit code 1 on any FAIL. Statuses are PASS, FAIL, SKIP, UNSUPPORTED.

## Cases

| Case | What it checks | Windows counterpart |
|---|---|---|
| create_new | O_CREAT\|O_EXCL creates once, second open refused | `basic.create_new_*` |
| write_read | write + fsync + reopen read matches | consistency suite |
| append | two appends extend to 8192 | `basic.append_gap`, `append_race_test` |
| truncate | ftruncate(1024) size and content | `basic.truncate_*` |
| rename_replace | POSIX replace rename removes the old name | `namespace.rename_replace` |
| unlink_open | open inode readable after unlink | `basic.delete_shared`, `live_unlink_open` |
| mkdir_rmdir | mkdir/rmdir | live mutation |
| directory_entries | 50 entries listed exactly | namespace enumeration |
| mode_types | `S_IFDIR`/`S_IFREG`/`S_IFLNK` and 0755 dir mode on the server | `live_stat`, `attributes.*` |
| chmod_file | chmod 0600/0644 persisted | `attributes.*` |
| utimens | utime stored | `attributes.last_write_time` |
| symlink_readlink | relative symlink target and read-through | `reparse_test`, `live_symlink` |
| hardlink | `link(2)` increases nlink | Windows: refused (no WinFsp callback) |
| mmap_write_read | 64 KiB mapping write/read | memory_mapping suite |
| flock_conflict | second exclusive `flock` refused | `live_locks` (opt-in on Windows) |
| posix_record_lock | second POSIX record lock refused; the lock is taken by a **child process**, because POSIX record locks are per process | `live_range_lock` (opt-in) |
| xattrs | `user.test` xattr stored; the BeeGFS **Linux** client must have `sysXAttrsEnabled=true` (the lab config sets it false) | `ea_test`, ACL xattr mapping |

## Cross-client checks to run with the operator

1. **Windows → Linux metadata.** Create a directory, a file and a symlink through the Windows
   mount, then on Linux:
   `stat -c '%f %A %n' <dir> <file> <link>` → `40755 drwxr-xr-x`, `100644 -rw-r--r--`,
   `120777 lrwxrwxrwx`. This is the regression for the mode type-bit defect (G2/G3).
2. **Windows → Linux data.** Write and fsync a file on Windows; read it on Linux and compare the
   checksum (or run a Reader on the same path).
3. **Linux → Windows metadata.** `mkdir`/`touch`/`chmod 600`/`ln -s` on Linux, then `live_stat`
   on Windows and check the mode/type/ownership.
4. **Mixed readdir.** Create entries from both clients in one directory, enumerate from both,
   compare the sorted name sets.
5. **Mixed invalidation.** Windows client B reads while Linux client A truncates; B must observe
   the change within the metadata TTL or the push (lab has `sysRemoteInvalEnabled=true`).
6. **Locks.** With `BEEGFS_WRITE_LOCKS=1` on the Windows side, take the entry lock and attempt a
   Linux `flock`/write; record the result. `LockFileEx` is not distributed by design.

Record every command and its output; a check that did not run is NOT VERIFIED.
