"""History-based linearizability oracle for one-writer registers.

Each writer process owns one file ("key") and overwrites a fixed-size record with
increasing sequence numbers, fsyncing before the write is reported complete. Reader
threads open the file, read and validate the record, and record start/end intervals.
The checker then tests the histories against the single-writer register contract:

  1. every returned value came from a real write;
  2. a read never returns a value from a write that started after the read ended;
  3. a read that starts more than GRACE_NS after a write completed must see that write
     or a newer one (GRACE_NS is the mount's declared metadata/page coherence window);
  4. one reader's values never go backwards.

This covers single-writer registers, not arbitrary multi-operation histories. All
processes run on one machine, so perf_counter_ns intervals are comparable.

Usage:
  python linearizability_checker.py [root] [writers] [readers] [seconds] [--grace-ms N]
  python linearizability_checker.py --selftest
  python linearizability_checker.py --child-writer <path> <writer> <seconds> <history>

--grace-ms is the mount's metadata/page coherence window (default 1500). A read
that starts within it may legally see the previous value.

Exit 0 = no violation and every writer process exited 0 with a history.
Exit 0 = no violation.
"""
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import time

REC = struct.Struct("<QQQQQQ")  # seq, seq, writer, seq^SALT, seq, seq
SALT = 0x9E3779B97F4A7C15
GRACE_NS = 1_500_000_000


def encode(writer, seq):
    return REC.pack(seq, seq, writer, seq ^ SALT, seq, seq)


def decode(raw, writer):
    if len(raw) != REC.size:
        return None
    a, b, w, payload, c, d = REC.unpack(raw)
    if a != b or a != c or a != d or w != writer or payload != (a ^ SALT):
        return None
    return a


def check(key, writes, reads, violations, grace_ns=GRACE_NS):
    """writes: [[seq,start,end]], reads: [[seq|None,start,end,reader]]."""
    by_seq = {seq: (start, end) for seq, start, end in writes}
    by_seq.setdefault(0, (0, 0))  # the file's initial record
    ordered = sorted(reads, key=lambda r: r[1])
    for value, start, end, reader in ordered:
        if value is None:
            violations.append(f"{key}: unreadable record")
            continue
        if value not in by_seq:
            violations.append(f"{key}: read {value} has no write")
            continue
        w_start, w_end = by_seq[value]
        if w_start >= end:
            violations.append(
                f"{key}: read {value} ended before its write started "
                f"(read {start}-{end}, write {w_start}-{w_end})")
        for seq, other_start, other_end in writes:
            if other_end <= start - grace_ns and seq > value:
                violations.append(
                    f"{key}: stale read {value} after write {seq} completed "
                    f"{((start - other_end) / 1e9):.3f}s earlier")
                break
    per_reader = {}
    for value, start, end, reader in reads:
        if value is None:
            continue
        previous = per_reader.get(reader)
        if previous is not None and value < previous:
            violations.append(f"{key}: reader {reader} went backwards {previous}->{value}")
        per_reader[reader] = value


def selftest():
    cases = []
    writes = [[1, 0, 100], [2, 200, 300]]
    good = [[1, 150, 180, 0], [2, 400, 450, 0]]
    cases.append(("clean", writes, good, 0))
    stale = [[1, 400 + GRACE_NS, 500 + GRACE_NS, 0]]
    cases.append(("stale", writes, stale, 1))
    within = [[1, 300 + GRACE_NS // 2, 300 + GRACE_NS, 0]]
    cases.append(("within-grace", writes, within, 0))
    future = [[2, 150, 199, 0]]
    cases.append(("future", writes, future, 1))
    backwards = [[2, 310, 320, 0], [1, 330, 340, 0]]
    cases.append(("backwards", writes, backwards, 1))
    unknown = [[9, 310, 320, 0]]
    cases.append(("unknown", writes, unknown, 1))
    failed = 0
    for name, w, r, expected in cases:
        violations = []
        check("k", w, r, violations)
        ok = len(violations) == expected
        print(f"selftest {name}: {'OK' if ok else 'FAIL'} ({len(violations)} violations)")
        failed += 0 if ok else 1
    return 0 if failed == 0 else 1


def writer_child(path, writer, seconds, history_path):
    writes = []
    with open(path, "r+b", buffering=0) as f:
        deadline = time.perf_counter_ns() + seconds * 1_000_000_000
        seq = 0
        while time.perf_counter_ns() < deadline:
            seq += 1
            start = time.perf_counter_ns()
            f.seek(0)
            f.write(encode(writer, seq))
            os.fsync(f.fileno())
            end = time.perf_counter_ns()
            writes.append([seq, start, end])
    with open(history_path, "w", encoding="utf-8") as log:
        json.dump(writes, log)
    return 0


def run(root, writers, readers, seconds, grace_ns=GRACE_NS):
    test_dir = os.path.join(root, f"linearizable-{os.getpid()}")
    os.makedirs(test_dir, exist_ok=True)
    paths = []
    for w in range(writers):
        path = os.path.join(test_dir, f"key-{w}.bin")
        with open(path, "wb") as f:
            f.write(encode(w, 0))
            f.flush()
            os.fsync(f.fileno())
        paths.append(path)
    history_paths = [
        os.path.join(tempfile.gettempdir(), f"beegfs-lin-{os.getpid()}-{w}.json")
        for w in range(writers)
    ]
    me = os.path.abspath(__file__)
    children = [
        subprocess.Popen([sys.executable, me, "--child-writer", paths[w], str(w),
                          str(seconds), history_paths[w]])
        for w in range(writers)
    ]
    stop = threading.Event()
    reads = []
    read_lock = threading.Lock()
    invalid = [0]

    def reader(index):
        local = []
        while not stop.is_set():
            start = time.perf_counter_ns()
            try:
                with open(paths[index % writers], "rb", buffering=0) as f:
                    raw = f.read(REC.size)
            except OSError:
                invalid[0] += 1
                continue
            end = time.perf_counter_ns()
            value = decode(raw, index % writers)
            if value is None:
                invalid[0] += 1
                continue
            local.append([value, start, end, index])
        with read_lock:
            reads.extend(local)

    threads = [threading.Thread(target=reader, args=(r,)) for r in range(readers)]
    for thread in threads:
        thread.start()
    child_codes = [child.wait() for child in children]
    stop.set()
    for thread in threads:
        thread.join()

    violations = [f"writer {w} exited {code}"
                  for w, code in enumerate(child_codes) if code != 0]
    totals = {"writes": 0, "reads": 0}
    for w, history_path in enumerate(history_paths):
        if not os.path.exists(history_path):
            violations.append(f"key-{w}: no history (writer exited {child_codes[w]})")
            continue
        with open(history_path, "r", encoding="utf-8") as log:
            writes = json.load(log)
        os.remove(history_path)
        if seconds > 0 and not writes:
            violations.append(f"key-{w}: no writes")
        key_reads = [r for r in reads if r[3] % writers == w]
        check(f"key-{w}", writes, key_reads, violations, grace_ns=grace_ns)
        totals["writes"] += len(writes)
        totals["reads"] += len(key_reads)
        # The final record must be the last completed write.
        with open(paths[w], "rb") as f:
            final = decode(f.read(REC.size), w)
        if writes and final != writes[-1][0]:
            violations.append(f"key-{w}: final record {final} != last write {writes[-1][0]}")
    print(f"writers={writers} readers={readers} seconds={seconds} "
          f"writes={totals['writes']} reads={totals['reads']} "
          f"unreadable={invalid[0]} violations={len(violations)}")
    for violation in violations[:10]:
        print("FAIL:", violation)
    shutil.rmtree(test_dir, ignore_errors=True)
    print("RESULT " + ("PASS" if not violations else "FAIL"))
    return 0 if not violations else 1


def main():
    args = sys.argv[1:]
    if args[:1] == ["--selftest"]:
        return selftest()
    if args[:1] == ["--child-writer"]:
        _, path, writer, seconds, history = args
        return writer_child(path, int(writer), int(seconds), history)
    grace_ms = 1500
    if "--grace-ms" in args:
        index = args.index("--grace-ms")
        try:
            grace_ms = int(args[index + 1])
        except (IndexError, ValueError):
            print("--grace-ms needs a number")
            return 1
        del args[index:index + 2]
    root = args[0] if len(args) > 0 else r"X:\win-mut"
    writers = int(args[1]) if len(args) > 1 else 2
    readers = int(args[2]) if len(args) > 2 else 4
    seconds = int(args[3]) if len(args) > 3 else 15
    return run(root, writers, readers, seconds, grace_ms * 1_000_000)


if __name__ == "__main__":
    sys.exit(main())
