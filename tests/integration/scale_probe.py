"""Scale probe for the COMPATIBILITY.md concurrency matrix (mounted drive).

Modes:
  files  <root> <count> <threads>   create N empty files, enumerate, delete
  handles <root> <count> <threads>  create N files, hold N read handles at once
  threads <root> <seconds> <threads> concurrent create/write/fsync/read/rename/delete

Every mode prints throughput and verifies its own data. Exit 0 = pass.
"""
import os
import shutil
import sys
import threading
import time

PAYLOAD = b"S" * 1024
failures = []
lock = threading.Lock()


def fail(message):
    with lock:
        failures.append(message)


def report(label, ops, seconds, extra=""):
    print(f"{label}: {ops} ops in {seconds:.2f} s "
          f"({ops / seconds:.1f} ops/s){extra}")


def run_parallel(threads, work):
    workers = [threading.Thread(target=work, args=(t,)) for t in range(threads)]
    started = time.monotonic()
    for w in workers:
        w.start()
    for w in workers:
        w.join()
    return time.monotonic() - started


def make_dir(root, name):
    path = os.path.join(root, f"{name}-{os.getpid()}")
    os.makedirs(path, exist_ok=True)
    return path


def files_mode(root, count, threads):
    path = make_dir(root, "scale-files")
    done = [0]

    def create(t):
        for i in range(t, count, threads):
            try:
                open(os.path.join(path, f"f-{i}.dat"), "xb").close()
                with lock:
                    done[0] += 1
            except Exception as exc:  # noqa: BLE001
                fail(f"create {i}: {exc!r}")

    seconds = run_parallel(threads, create)
    report("create", done[0], seconds)
    listed = sum(1 for _ in os.scandir(path))
    print(f"enumerate: {listed} entries")
    if listed != count:
        fail(f"enumerated {listed} != {count}")

    def remove(t):
        for i in range(t, count, threads):
            try:
                os.remove(os.path.join(path, f"f-{i}.dat"))
            except Exception as exc:  # noqa: BLE001
                fail(f"remove {i}: {exc!r}")

    seconds = run_parallel(threads, remove)
    report("delete", count, seconds)
    try:
        os.rmdir(path)
    except OSError as exc:
        fail(f"rmdir: {exc!r}")
    return 0


def handles_mode(root, count, threads):
    path = make_dir(root, "scale-handles")

    def create(t):
        for i in range(t, count, threads):
            try:
                with open(os.path.join(path, f"h-{i}.dat"), "wb") as f:
                    f.write(PAYLOAD)
                    f.flush()
                    os.fsync(f.fileno())
            except Exception as exc:  # noqa: BLE001
                fail(f"create {i}: {exc!r}")

    seconds = run_parallel(threads, create)
    report("create", count, seconds)
    handles = []
    started = time.monotonic()
    for i in range(count):
        try:
            handles.append(open(os.path.join(path, f"h-{i}.dat"), "rb"))
        except Exception as exc:  # noqa: BLE001
            fail(f"open {i}: {exc!r}")
            break
    opened = len(handles)
    print(f"open: {opened}/{count} handles held, "
          f"{time.monotonic() - started:.2f} s")
    if opened != count:
        fail(f"held {opened} != {count}")
    started = time.monotonic()
    for i, handle in enumerate(handles):
        try:
            if handle.read() != PAYLOAD:
                fail(f"read {i}: content mismatch")
        except Exception as exc:  # noqa: BLE001
            fail(f"read {i}: {exc!r}")
    report("read", opened, time.monotonic() - started)

    def close_range(t):
        for i in range(t, opened, threads):
            try:
                handles[i].close()
            except Exception as exc:  # noqa: BLE001
                fail(f"close {i}: {exc!r}")

    run_parallel(threads, close_range)

    def remove(t):
        for i in range(t, count, threads):
            try:
                os.remove(os.path.join(path, f"h-{i}.dat"))
            except Exception as exc:  # noqa: BLE001
                fail(f"remove {i}: {exc!r}")

    run_parallel(threads, remove)
    try:
        os.rmdir(path)
    except OSError as exc:
        fail(f"rmdir: {exc!r}")
    return 0


def threads_mode(root, seconds, threads):
    path = make_dir(root, "scale-threads")
    deadline = time.monotonic() + seconds
    counts = {"create": 0, "write": 0, "read": 0, "rename": 0, "delete": 0}

    def work(t):
        local = dict.fromkeys(counts, 0)
        seq = 0
        while time.monotonic() < deadline:
            name = os.path.join(path, f"t{t}-{seq}.tmp")
            final = os.path.join(path, f"t{t}-{seq}.dat")
            try:
                with open(name, "wb") as f:
                    local["create"] += 1
                    f.write(PAYLOAD)
                    f.flush()
                    os.fsync(f.fileno())
                    local["write"] += 1
                with open(name, "rb") as f:
                    if f.read() != PAYLOAD:
                        fail(f"thread {t} seq {seq}: content mismatch")
                    local["read"] += 1
                os.replace(name, final)
                local["rename"] += 1
                os.remove(final)
                local["delete"] += 1
            except Exception as exc:  # noqa: BLE001
                fail(f"thread {t} seq {seq}: {exc!r}")
                for p in (name, final):
                    try:
                        os.remove(p)
                    except OSError:
                        pass
                break
            seq += 1
        with lock:
            for key in counts:
                counts[key] += local[key]

    seconds = run_parallel(threads, work)
    total = sum(counts.values())
    print(f"threads workload: {threads} threads, {seconds:.1f} s, {counts}")
    report("operations", total, seconds)
    try:
        os.rmdir(path)
    except OSError as exc:
        fail(f"rmdir: {exc!r}")
    return 0


def main():
    args = sys.argv[1:]
    if len(args) < 2:
        print(__doc__)
        return 2
    mode, root = args[0], args[1]
    run_dir = os.path.join(root, f"scale-{mode}-{os.getpid()}")
    try:
        if mode == "files" and len(args) == 4:
            rc = files_mode(root, int(args[2]), int(args[3]))
        elif mode == "handles" and len(args) == 4:
            rc = handles_mode(root, int(args[2]), int(args[3]))
        elif mode == "threads" and len(args) == 4:
            rc = threads_mode(root, int(args[2]), int(args[3]))
        else:
            print(__doc__)
            return 2
    except BaseException:
        # An interrupted long run leaves thousands of files behind; remove them best-effort.
        shutil.rmtree(run_dir, ignore_errors=True)
        raise
    if failures:
        for message in failures[:10]:
            print("FAIL:", message)
        print(f"RESULT FAIL ({len(failures)} failures)")
        return 1
    print("RESULT PASS")
    return rc


if __name__ == "__main__":
    sys.exit(main())
