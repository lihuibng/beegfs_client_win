"""Record-level data consistency checker (COMPATIBILITY.md phase 11).

Each writer process owns one file and writes fixed slots, one slot per (thread,
sequence), with a header carrying magic, version, test id, writer/thread ids,
offset, length and CRC plus a deterministic payload. Round 1 writes version 1;
round 2 rewrites every slot with version 2 and fsyncs. A fresh verification pass
then classifies every slot: correct, old (round 1 survived), CRC/length error,
uninitialized, or file size/short-file error.

Writers never overlap: overlapping writes have no defined final state, so they
are not judged here (see docs/testing/consistency_model.md).

Usage: python consistency_checker.py [root] [writers] [threads] [records] [payload]
Exit 0 when every slot holds the round-2 record with a valid CRC.
"""
import hashlib
import os
import shutil
import struct
import subprocess
import sys
import threading
import zlib

MAGIC = b"BGCR"
VERSION = 1
HEADER = struct.Struct("<4sHHQIIQQIIQ8s")  # 64 bytes
PAYLOAD_LEN = 2048
SLOT = HEADER.size + PAYLOAD_LEN


def body(test_id, writer, thread, seq, version):
    seed = f"{test_id}:{writer}:{thread}:{seq}:{version}".encode()
    return hashlib.shake_128(seed).digest(PAYLOAD_LEN)


def make_slot(test_id, writer, thread, seq, version):
    data = body(test_id, writer, thread, seq, version)
    offset = (thread * RECORDS + seq) * SLOT
    return HEADER.pack(MAGIC, VERSION, HEADER.size, test_id, writer, thread,
                       seq, offset, len(data), zlib.crc32(data),
                       version, b"\0" * 8) + data


RECORDS = 256


def run_thread(path, test_id, writer, thread, version):
    offset_base = thread * RECORDS * SLOT
    with open(path, "r+b") as f:
        for seq in range(RECORDS):
            f.seek(offset_base + seq * SLOT)
            f.write(make_slot(test_id, writer, thread, seq, version))
        f.flush()
        os.fsync(f.fileno())


def writer_child(path, test_id, writer, threads, version):
    with open(path, "wb"):
        pass
    ts = [threading.Thread(target=run_thread,
                           args=(path, test_id, writer, t, version))
          for t in range(threads)]
    for t in ts:
        t.start()
    for t in ts:
        t.join()
    return 0


def verify(path, test_id, writer, threads, failures):
    expected_size = threads * RECORDS * SLOT
    size = os.path.getsize(path)
    if size != expected_size:
        failures.append(f"{os.path.basename(path)}: size {size} != {expected_size}")
    with open(path, "rb") as f:
        data = f.read(expected_size)
    counts = {"correct": 0, "old": 0, "crc": 0, "length": 0,
              "uninitialized": 0}
    for thread in range(threads):
        for seq in range(RECORDS):
            pos = (thread * RECORDS + seq) * SLOT
            raw = data[pos:pos + SLOT]
            if len(raw) < SLOT:
                counts["uninitialized"] += 1
                continue
            magic, ver, hlen, tid, wid, th, sq, off, plen, crc, round_no, _ = \
                HEADER.unpack(raw[:HEADER.size])
            payload = raw[HEADER.size:]
            if magic != MAGIC or tid != test_id or wid != writer or \
                    th != thread or sq != seq or off != pos or hlen != HEADER.size:
                counts["uninitialized"] += 1
            elif plen != len(payload):
                counts["length"] += 1
            elif round_no != 2:
                counts["old"] += 1
            elif payload != body(test_id, writer, thread, seq, 2) or \
                    crc != zlib.crc32(payload):
                counts["crc"] += 1
            else:
                counts["correct"] += 1
    total = threads * RECORDS
    if counts["correct"] != total:
        failures.append(f"{os.path.basename(path)}: {counts}")
    return counts


def selftest(root):
    """The verifier must pass a clean file and catch one corrupted byte."""
    global RECORDS
    RECORDS = 4
    test_dir = os.path.join(root, "consistency-selftest")
    os.makedirs(test_dir, exist_ok=True)
    path = os.path.join(test_dir, "self.bin")
    try:
        with open(path, "wb") as f:
            for seq in range(RECORDS):
                f.write(make_slot(7, 0, 0, seq, 2))
        failures = []
        counts = verify(path, 7, 0, 1, failures)
        clean = counts["correct"] == RECORDS and not failures
        with open(path, "r+b") as f:
            f.seek(HEADER.size + 5)
            byte = f.read(1)[0]
            f.seek(HEADER.size + 5)
            f.write(bytes([byte ^ 0xFF]))
        failures = []
        counts = verify(path, 7, 0, 1, failures)
        caught = counts["correct"] == RECORDS - 1 and bool(failures)
        print(f"selftest clean={clean} corrupted-caught={caught}")
        return 0 if clean and caught else 1
    finally:
        try:
            os.remove(path)
            os.rmdir(test_dir)
        except OSError:
            pass


def main():
    global RECORDS
    args = sys.argv[1:]
    if args[:1] == ["--selftest"]:
        return selftest(args[1] if len(args) > 1 else r"X:\win-mut")
    if args[:1] == ["--child"]:
        _, path, test_id, writer, threads, records, version = args
        RECORDS = int(records)
        return writer_child(path, int(test_id), int(writer), int(threads),
                            int(version))
    root = args[0] if len(args) > 0 else r"X:\win-mut"
    writers = int(args[1]) if len(args) > 1 else 4
    threads = int(args[2]) if len(args) > 2 else 4
    records = int(args[3]) if len(args) > 3 else RECORDS
    RECORDS = records
    test_id = os.getpid()
    test_dir = os.path.join(root, f"consistency-{test_id}")
    os.makedirs(test_dir, exist_ok=True)
    me = os.path.abspath(__file__)
    failures = []
    try:
        for version in (1, 2):
            children = [subprocess.Popen(
                [sys.executable, me, "--child",
                 os.path.join(test_dir, f"writer-{w}.bin"),
                 str(test_id), str(w), str(threads), str(records), str(version)])
                for w in range(writers)]
            for child in children:
                child.wait()
                if child.returncode != 0:
                    failures.append(f"writer exited {child.returncode}")
        totals = {"correct": 0, "old": 0, "crc": 0, "length": 0,
                  "uninitialized": 0}
        for w in range(writers):
            counts = verify(os.path.join(test_dir, f"writer-{w}.bin"),
                            test_id, w, threads, failures)
            for key in totals:
                totals[key] += counts[key]
        slots = writers * threads * RECORDS
        print(f"{writers} writers x {threads} threads x {records} records "
              f"x 2 rounds; slots={slots}; {totals}")
    except BaseException:
        # An interrupted run would otherwise leave writer-*.bin behind.
        shutil.rmtree(test_dir, ignore_errors=True)
        raise
    if failures:
        for failure in failures[:10]:
            print("FAIL:", failure)
        print("RESULT FAIL")
        print(f"failed data kept under {test_dir}")
        return 1
    shutil.rmtree(test_dir, ignore_errors=True)
    print("RESULT PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
