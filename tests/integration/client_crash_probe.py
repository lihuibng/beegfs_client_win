"""Client crash probe: kill a writer mid-write, then check what survived.

The child writes fixed-size blocks (magic, offset, CRC, deterministic payload),
fsyncing every BLOCKS_PER_FSYNC blocks and recording each fsynced sequence in a
status file. The parent kills the child after a few fsyncs, reopens the file and
checks: every fsynced block is present and byte-correct, no complete block is
corrupt, and a torn tail is tolerated. Exit 0 = pass, 1 = failure.

Usage: python client_crash_probe.py [root]   (root defaults to X:\\win-mut)
"""
import os
import struct
import subprocess
import sys
import time
import zlib

BLOCK = 16 * 1024
HEADER = struct.calcsize("<4sQII")
BLOCKS_PER_FSYNC = 8
MAGIC = b"BGCR"


def payload(seq):
    off = seq * BLOCK
    return bytes(((off + i) & 0xFF) for i in range(BLOCK - HEADER))


def block(seq):
    body = payload(seq)
    return MAGIC + struct.pack("<QII", seq * BLOCK, len(body), zlib.crc32(body)) + body


def child(path, status):
    with open(path, "wb") as f:
        for seq in range(20000):
            # A killed process may leave any state; report only fsynced sequences.
            f.write(block(seq))
            if seq % BLOCKS_PER_FSYNC == BLOCKS_PER_FSYNC - 1:
                f.flush()
                os.fsync(f.fileno())
                with open(status, "a", encoding="ascii") as s:
                    s.write(f"fsync {seq}\n")


def last_fsynced(status):
    try:
        lines = open(status, encoding="ascii").read().splitlines()
    except FileNotFoundError:
        return -1
    values = [int(line.split()[1]) for line in lines
              if line.startswith("fsync ") and len(line.split()) == 2]
    return max(values, default=-1)


def main():
    root = sys.argv[1] if len(sys.argv) > 1 else r"X:\win-mut"
    if sys.argv[1:2] == ["--child"]:
        child(sys.argv[2], sys.argv[3])
        return 0
    test_dir = os.path.join(root, f"crash-{os.getpid()}")
    os.makedirs(test_dir, exist_ok=True)
    data = os.path.join(test_dir, "crash.bin")
    status = os.path.join(test_dir, "fsync.status")
    proc = subprocess.Popen([sys.executable, os.path.abspath(__file__),
                             "--child", data, status])
    deadline = time.time() + 15
    while time.time() < deadline and last_fsynced(status) < BLOCKS_PER_FSYNC * 4:
        if proc.poll() is not None:
            break
        time.sleep(0.05)
    time.sleep(0.3)  # leave unfsynced writes in flight
    proc.kill()
    proc.wait()
    time.sleep(0.5)  # let WinFsp close the dead process's handles
    synced = last_fsynced(status)
    failures = []
    if synced < 0:
        failures.append("writer never fsynced")
    size = os.path.getsize(data)
    complete = size // BLOCK
    seen = {}
    with open(data, "rb") as f:
        for seq in range(complete):
            raw = f.read(BLOCK)
            magic, offset, length, crc = struct.unpack("<4sQII", raw[:HEADER])
            body = raw[HEADER:]
            if magic != MAGIC or length != len(body) or offset != seq * BLOCK:
                failures.append(f"block {seq}: header mismatch")
            elif zlib.crc32(body) != crc or body != payload(seq):
                failures.append(f"block {seq}: payload/CRC mismatch")
            else:
                seen[seq] = True
    for seq in range(synced + 1):
        if seq not in seen:
            failures.append(f"block {seq}: fsynced but missing")
    torn = size % BLOCK
    print(f"writer killed after {synced + 1} fsynced blocks; file {size} bytes, "
          f"{complete} complete blocks, torn tail {torn} bytes")
    if failures:
        for failure in failures[:10]:
            print("FAIL:", failure)
        print("RESULT FAIL")
        return 1
    # The mount must still serve new I/O after the writer died.
    probe = os.path.join(test_dir, "after.bin")
    with open(probe, "wb") as f:
        f.write(b"after-crash" * 1000)
        f.flush()
        os.fsync(f.fileno())
    with open(probe, "rb") as f:
        ok = f.read() == b"after-crash" * 1000
    if not ok:
        print("FAIL: post-crash write/read mismatch")
        return 1
    print("RESULT PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
