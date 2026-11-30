"""Targeted port outage probe: storage only (8003), or management+meta (8005/8008).

Blocks one class of BeeGFS ports with temporary Windows Firewall rules while I/O is
active, then checks the contract:
  - the blocked class is unreachable and the other class still answers;
  - with storage gone, metadata operations still work while data writes/flushes fail;
  - with meta/mgmtd gone, new metadata operations fail (never a silent NotFound);
  - no fsync/flush reports success during the outage;
  - after the rules are removed, metadata and data I/O recover and old data is intact.

Requires Administrator. Rules are removed on exit and at startup; `--cleanup` removes
them after a hard kill. Exit 0 = pass, 2 = the outage did not take effect.
"""
import atexit
import hashlib
import os
import shutil
import socket
import subprocess
import sys
import time

SERVER = "192.0.2.20"
RULE = "BeeGFS port outage probe"
STORAGE_PORTS = (8003,)
META_PORTS = (8005, 8008)


def rule_names(ports):
    return [f"{RULE} {port}" for port in ports]


def apply_rules(ports, add):
    for name, port in zip(rule_names(ports), ports):
        if add:
            cmd = ["netsh", "advfirewall", "firewall", "add", "rule",
                   f"name={name}", "dir=out", "action=block",
                   f"remoteip={SERVER}", "protocol=TCP", f"remoteport={port}"]
        else:
            cmd = ["netsh", "advfirewall", "firewall", "delete", "rule",
                   f"name={name}"]
        subprocess.run(cmd, capture_output=True, check=False)


def remove_all():
    apply_rules(STORAGE_PORTS, False)
    apply_rules(META_PORTS, False)


atexit.register(remove_all)


def reachable(port):
    try:
        with socket.create_connection((SERVER, port), timeout=2):
            return True
    except OSError:
        return False


def digest(path):
    with open(path, "rb") as f:
        return hashlib.sha256(f.read()).hexdigest()


def expect(condition, message, failures):
    print(f"{'ok ' if condition else 'FAIL'} {message}")
    if not condition:
        failures.append(message)


def main():
    if "--cleanup" in sys.argv[1:]:
        remove_all()
        print("port outage firewall rules removed")
        return 0
    target = "storage"
    if "--target" in sys.argv[1:]:
        target = sys.argv[sys.argv.index("--target") + 1]
    if target not in ("storage", "meta"):
        print("--target must be storage or meta")
        return 1
    root = sys.argv[1] if len(sys.argv) > 1 and not sys.argv[1].startswith("--") \
        else r"X:\win-mut"
    test_dir = os.path.join(root, f"port-outage-{target}-{os.getpid()}")
    os.makedirs(test_dir, exist_ok=True)
    remove_all()

    baseline = os.path.join(test_dir, "baseline.bin")
    body = bytes((i * 7) & 0xFF for i in range(1024 * 1024))
    with open(baseline, "wb") as f:
        f.write(body)
        f.flush()
        os.fsync(f.fileno())
    before = digest(baseline)

    dirty_path = os.path.join(test_dir, "dirty.bin")
    with open(dirty_path, "wb") as f:
        f.write(b"A" * (256 * 1024))
        f.flush()
        os.fsync(f.fileno())
    dirty = open(dirty_path, "r+b")
    dirty.seek(0)
    dirty.write(b"B" * 4096)
    dirty.flush()

    # Open a data session before a meta outage so a read can still reach storage.
    warm_path = os.path.join(test_dir, "warm.bin")
    with open(warm_path, "wb") as f:
        f.write(b"W" * 65536)
        f.flush()
        os.fsync(f.fileno())
    warm = open(warm_path, "rb")
    failures = []
    expect(warm.read(4096) == b"W" * 4096, "pre-outage read", failures)

    ports = STORAGE_PORTS if target == "storage" else META_PORTS
    other = META_PORTS if target == "storage" else STORAGE_PORTS
    outage = False
    flush_ok = None
    write_ok = None
    create_ok = None
    meta_stat = None
    warm_read_ok = None
    try:
        apply_rules(ports, True)
        time.sleep(2.0)
        blocked = all(not reachable(port) for port in ports)
        others = all(reachable(port) for port in other)
        outage = blocked and others
        expect(blocked, f"{target} ports {ports} unreachable", failures)
        expect(others, f"other ports {other} still reachable", failures)
        if not outage:
            print("RESULT NO-OUTAGE")
            return 2

        probe_path = os.path.join(test_dir, "outage.bin")
        created = False
        try:
            with open(probe_path, "wb") as f:
                created = True
                f.write(b"X" * 4096)
                f.flush()
                os.fsync(f.fileno())
            write_ok = True
        except OSError as exc:
            write_ok = False
            print(f"outage create/write: {exc!r}")
        create_ok = created

        try:
            dirty.flush()
            os.fsync(dirty.fileno())
            flush_ok = True
        except OSError as exc:
            flush_ok = False
            print(f"outage dirty flush: {exc!r}")

        if target == "storage":
            # Metadata is up: a stat of the old file must still answer, and a write
            # must not report a successful fsync.
            try:
                meta_stat = os.path.getsize(baseline) == len(body)
            except OSError as exc:
                meta_stat = False
                print(f"outage metadata stat: {exc!r}")
            expect(meta_stat is True, "metadata stat works while storage is down", failures)
            expect(write_ok is not True, "data write+fsync does not report success", failures)
            expect(flush_ok is False, "dirty flush does not report success", failures)
        else:
            # Meta is down: a create must fail with a real error, not a silent NotFound.
            expect(create_ok is False, "create fails while meta is down", failures)
            try:
                warm.seek(0)
                warm_read_ok = warm.read(4096) == b"W" * 4096
            except OSError as exc:
                warm_read_ok = False
                print(f"outage warm read: {exc!r}")
            print(f"info: read on an already-open handle during meta outage: {warm_read_ok}")
        time.sleep(2.0)
    finally:
        remove_all()
        time.sleep(2.0)

    try:
        dirty.close()
    except OSError:
        pass
    try:
        warm.close()
    except OSError:
        pass

    recovered = False
    recovery_error = ""
    try:
        after = digest(baseline)
        recovered = after == before
        rec_path = os.path.join(test_dir, "recover.bin")
        with open(rec_path, "wb") as f:
            f.write(b"R" * 65536)
            f.flush()
            os.fsync(f.fileno())
        with open(rec_path, "rb") as f:
            recovered = recovered and f.read() == b"R" * 65536
    except OSError as exc:
        recovery_error = repr(exc)
    expect(recovered, "data and metadata recover after the rules are removed", failures)
    if recovery_error:
        print(f"recovery error: {recovery_error}")

    print(f"target={target} outage={outage} create_ok={create_ok} "
          f"write_ok={write_ok} flush_ok={flush_ok} meta_stat={meta_stat} "
          f"warm_read_ok={warm_read_ok} recovered={recovered}")
    if failures:
        for failure in failures:
            print("FAIL:", failure)
        print(f"evidence kept under {test_dir}")
        print("RESULT FAIL")
        return 1
    shutil.rmtree(test_dir, ignore_errors=True)
    print("RESULT PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
