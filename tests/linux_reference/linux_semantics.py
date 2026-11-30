#!/usr/bin/env python3
"""Linux reference semantics tests for the BeeGFS Linux client.

Mirrors a subset of the Windows fs_semantics cases using real POSIX syscalls, so the same
cases can be compared across the Linux and Windows clients on the same BeeGFS server.
Run on a Linux machine that has the BeeGFS Linux client mounted; point --root at a
disposable directory on that mount.

Usage: python3 linux_semantics.py --root /mnt/beegfs/win-mut/linux-ref \
           [--jsonl results.jsonl] [--seed N] [--case SUBSTRING]

Statuses: PASS, FAIL, SKIP, UNSUPPORTED. Exit 1 on FAIL.
This script has not been executed by the Windows-client team (no Linux client under test);
results are NOT VERIFIED until the operator runs it and records the JSONL.
"""
import argparse
import fcntl
import json
import mmap
import os
import platform
import random
import shutil
import stat
import subprocess
import sys
import time


def run_case(name, path, fn):
    started = time.monotonic()
    try:
        detail = fn(path) or ""
        status, message = "PASS", str(detail)
    except NotImplementedError as exc:
        status, message = "UNSUPPORTED", str(exc)
    except AssertionError as exc:
        status, message = "FAIL", str(exc) or "assertion failed"
    except OSError as exc:
        status = "FAIL"
        message = f"{exc.strerror or exc} (errno {exc.errno})"
    except Exception as exc:  # noqa: BLE001 - a test must never abort the run
        status, message = "FAIL", repr(exc)
    elapsed = int((time.monotonic() - started) * 1000)
    print(f"{status:11s} {name} ({elapsed} ms) {message}")
    return {"case": name, "status": status, "message": message,
            "duration_ms": elapsed, "target": "linux"}


def create_new(path):
    p = os.path.join(path, "create_new.bin")
    with open(p, "wb") as f:
        f.write(b"x")
    try:
        with open(p, "xb"):
            pass
    except FileExistsError:
        return "second O_EXCL open refused"
    raise AssertionError("O_EXCL open of an existing file succeeded")


def write_read(path):
    p = os.path.join(path, "rw.bin")
    data = bytes((i * 7) & 0xFF for i in range(8192))
    with open(p, "wb") as f:
        f.write(data)
        f.flush()
        os.fsync(f.fileno())
    with open(p, "rb") as f:
        assert f.read() == data, "read-back mismatch"
    return "8192 bytes match"


def append(path):
    p = os.path.join(path, "append.bin")
    with open(p, "ab") as f:
        f.write(b"A" * 4096)
        f.write(b"B" * 4096)
        f.flush()
        os.fsync(f.fileno())
    assert os.path.getsize(p) == 8192, "append did not extend to 8192"
    return "append extended to 8192"


def truncate(path):
    p = os.path.join(path, "trunc.bin")
    with open(p, "wb") as f:
        f.write(b"T" * 8192)
    with open(p, "r+b") as f:
        f.truncate(1024)
        f.flush()
        os.fsync(f.fileno())
    assert os.path.getsize(p) == 1024, "truncate size mismatch"
    with open(p, "rb") as f:
        assert f.read() == b"T" * 1024, "truncate content mismatch"
    return "truncate to 1024"


def rename_replace(path):
    a = os.path.join(path, "ren-a.bin")
    b = os.path.join(path, "ren-b.bin")
    open(a, "wb").close()
    open(b, "wb").close()
    os.rename(a, b)
    assert not os.path.exists(a) and os.path.exists(b), "rename left the old name"
    return "replace rename"


def unlink_open(path):
    p = os.path.join(path, "unlink-open.bin")
    with open(p, "wb") as f:
        f.write(b"U" * 4096)
        f.flush()
        os.fsync(f.fileno())
    f = open(p, "rb")
    os.unlink(p)
    assert not os.path.exists(p), "name still visible after unlink"
    assert f.read(4096) == b"U" * 4096, "open inode unreadable after unlink"
    f.close()
    return "open handle readable after unlink"


def mkdir_rmdir(path):
    d = os.path.join(path, "dir")
    os.mkdir(d, 0o755)
    try:
        os.rmdir(d)
    except OSError as exc:
        raise AssertionError(f"rmdir failed: {exc}")
    return "mkdir/rmdir"


def directory_entries(path):
    d = os.path.join(path, "readdir")
    os.mkdir(d)
    for i in range(50):
        open(os.path.join(d, f"f-{i}"), "wb").close()
    names = sorted(e.name for e in os.scandir(d))
    assert names == sorted(f"f-{i}" for i in range(50)), "readdir count/names mismatch"
    return "50 entries listed"


def mode_types(path):
    d = os.path.join(path, "modes")
    os.mkdir(d, 0o755)
    f = os.path.join(d, "file")
    open(f, "wb").close()
    link = os.path.join(d, "link")
    os.symlink("file", link)
    st = os.stat(d)
    assert stat.S_ISDIR(st.st_mode) and stat.S_IMODE(st.st_mode) == 0o755, "dir mode wrong"
    st = os.stat(f)
    assert stat.S_ISREG(st.st_mode), "file type wrong"
    st = os.lstat(link)
    assert stat.S_ISLNK(st.st_mode), "symlink type wrong"
    return f"dir={oct(os.stat(d).st_mode)} file={oct(os.stat(f).st_mode)}"


def chmod_file(path):
    p = os.path.join(path, "chmod.bin")
    open(p, "wb").close()
    os.chmod(p, 0o600)
    assert stat.S_IMODE(os.stat(p).st_mode) == 0o600, "chmod not stored"
    os.chmod(p, 0o644)
    return "0600 then 0644"


def utimens(path):
    p = os.path.join(path, "utime.bin")
    open(p, "wb").close()
    stamp = 1_600_000_000
    os.utime(p, (stamp, stamp))
    st = os.stat(p)
    assert int(st.st_atime) == stamp and int(st.st_mtime) == stamp, "utime not stored"
    return "mtime/atime stored"


def symlink_readlink(path):
    d = os.path.join(path, "sym")
    os.mkdir(d)
    target = os.path.join(d, "target.txt")
    with open(target, "wb") as f:
        f.write(b"sym")
    link = os.path.join(d, "link.txt")
    os.symlink("target.txt", link)
    assert os.readlink(link) == "target.txt", "readlink mismatch"
    with open(link, "rb") as f:
        assert f.read() == b"sym", "read through symlink mismatch"
    return "relative symlink"


def hardlink(path):
    src = os.path.join(path, "hard-src")
    open(src, "wb").close()
    os.link(src, os.path.join(path, "hard-dst"))
    assert os.stat(src).st_nlink >= 2, "link count did not increase"
    return "hardlink works"


def mmap_rw(path):
    p = os.path.join(path, "mmap.bin")
    with open(p, "wb") as f:
        f.truncate(65536)
    with open(p, "r+b") as f:
        with mmap.mmap(f.fileno(), 65536) as m:
            m[:] = b"M" * 65536
            m.flush()
    with open(p, "rb") as f:
        assert f.read() == b"M" * 65536, "mmap content mismatch"
    return "64 KiB mapping"


def lock_conflict(path):
    p = os.path.join(path, "lock.bin")
    open(p, "wb").close()
    a = open(p, "r+b")
    b = open(p, "r+b")
    fcntl.flock(a.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
    try:
        fcntl.flock(b.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError:
        a.close()
        b.close()
        return "second flock refused"
    a.close()
    b.close()
    raise AssertionError("second flock unexpectedly granted")


def posix_record_lock(path):
    p = os.path.join(path, "rlock.bin")
    open(p, "wb").close()
    a = open(p, "r+b")
    fcntl.lockf(a.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB, 1, 0)
    # POSIX record locks are per process, so the conflict must come from a child process.
    # Exit 3 means the child was refused; 0 means the lock was granted (a real failure).
    code = (
        "import fcntl, sys\n"
        "f = open(sys.argv[1], 'r+b')\n"
        "try:\n"
        "    fcntl.lockf(f.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB, 1, 0)\n"
        "except BlockingIOError:\n"
        "    sys.exit(3)\n"
        "sys.exit(0)\n"
    )
    result = subprocess.run([sys.executable, "-c", code, p], capture_output=True)
    a.close()
    if result.returncode == 3:
        return "second POSIX record lock refused (child process)"
    if result.returncode == 0:
        raise AssertionError("second record lock unexpectedly granted")
    raise AssertionError(
        f"child process failed ({result.returncode}): "
        f"{result.stderr.decode(errors='replace')}"
    )


def xattrs(path):
    p = os.path.join(path, "xattr.bin")
    open(p, "wb").close()
    try:
        os.setxattr(p, b"user.test", b"value")
    except OSError as exc:
        if exc.errno in (95, 61):  # EOPNOTSUPP, ENODATA
            raise NotImplementedError(f"xattrs unsupported: {exc}")
        raise
    assert os.getxattr(p, b"user.test") == b"value", "xattr mismatch"
    return "user.test stored"


CASES = [
    ("create_new", create_new),
    ("write_read", write_read),
    ("append", append),
    ("truncate", truncate),
    ("rename_replace", rename_replace),
    ("unlink_open", unlink_open),
    ("mkdir_rmdir", mkdir_rmdir),
    ("directory_entries", directory_entries),
    ("mode_types", mode_types),
    ("chmod_file", chmod_file),
    ("utimens", utimens),
    ("symlink_readlink", symlink_readlink),
    ("hardlink", hardlink),
    ("mmap_write_read", mmap_rw),
    ("flock_conflict", lock_conflict),
    ("posix_record_lock", posix_record_lock),
    ("xattrs", xattrs),
]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", required=True,
                        help="disposable directory on the BeeGFS mount")
    parser.add_argument("--jsonl", default="")
    parser.add_argument("--seed", type=int, default=1)
    parser.add_argument("--case", default="")
    args = parser.parse_args()
    random.seed(args.seed)
    run_dir = os.path.join(args.root, f"linux-ref-{os.getpid()}")
    os.makedirs(run_dir, exist_ok=False)
    results = []
    try:
        for name, fn in CASES:
            if args.case and args.case not in name:
                continue
            case_dir = os.path.join(run_dir, name)
            os.makedirs(case_dir)
            results.append(run_case(name, case_dir, fn))
    finally:
        if not any(r["status"] == "FAIL" for r in results):
            shutil.rmtree(run_dir, ignore_errors=True)
        else:
            print(f"failed cases kept under {run_dir}")
    if args.jsonl:
        with open(args.jsonl, "w", encoding="utf-8") as f:
            for row in results:
                f.write(json.dumps(row) + "\n")
    passed = sum(1 for r in results if r["status"] == "PASS")
    print(f"{passed}/{len(results)} passed on {platform.platform()}")
    return 1 if any(r["status"] == "FAIL" for r in results) else 0


if __name__ == "__main__":
    sys.exit(main())
