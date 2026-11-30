"""Extreme mixed load for the G21 crash and 100K-entry scale.

Creates N empty files with many threads, starts `winfsp-tests` and the full
BeeGFS semantics suite against the same mount, times a cold enumeration, then
deletes the files while those suites are still running. Any mount crash
surfaces as failed operations; the directory is kept on failure as evidence.

Usage:
  python mixed_stress.py <root> [count] [threads] [--tests-dir DIR]
Exit 0 only when create, enumerate, delete and the concurrent suites pass.
"""
import json
import os
import subprocess
import sys
import threading
import time


def run_parallel(threads, work):
    workers = [threading.Thread(target=work, args=(t,)) for t in range(threads)]
    start = time.monotonic()
    for worker in workers:
        worker.start()
    for worker in workers:
        worker.join()
    return time.monotonic() - start


def main():
    args = [a for a in sys.argv[1:]]
    tests_dir = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                             "..", "..", "out", "build", "tests", "Debug")
    run_tests = "--no-tests" not in args
    existing = None
    if "--existing" in args:
        index = args.index("--existing")
        existing = args[index + 1]
        del args[index:index + 2]
    args = [a for a in args if a not in ("--no-tests", existing)]
    if "--tests-dir" in args:
        index = args.index("--tests-dir")
        tests_dir = args[index + 1]
        del args[index:index + 2]
    root = args[0] if args else r"X:\win-mut"
    count = int(args[1]) if len(args) > 1 else 100000
    threads = int(args[2]) if len(args) > 2 else 32
    drive = os.path.splitdrive(root)[0]  # "X:" (winfsp-tests rejects "X:\")

    run_dir = existing or os.path.join(root, f"g21-{os.getpid()}")
    os.makedirs(run_dir, exist_ok=True)
    failures = []
    print(f"run={run_dir} count={count} threads={threads} "
          f"existing={bool(existing)}", flush=True)

    def create(t):
        for i in range(t, count, threads):
            try:
                with open(os.path.join(run_dir, f"f-{i}.dat"), "xb"):
                    pass
            except OSError as exc:
                failures.append(f"create {i}: {exc!r}")
                print(f"create failure {i}: {exc!r}", flush=True)
                return

    seconds = None
    if not existing:
        seconds = run_parallel(threads, create)
        print(f"create: {count} in {seconds:.2f} s ({count / seconds:.0f}/s), "
              f"failures={len(failures)}", flush=True)
        if failures:
            for failure in failures[:10]:
                print("FAIL:", failure)
            print(f"continuing the load on {run_dir} as evidence")
            existing = run_dir

    time.sleep(2)
    cold_seconds = None
    try:
        start = time.monotonic()
        seen = sum(1 for _ in os.scandir(run_dir))
        cold_seconds = time.monotonic() - start
        print(f"cold enumerate: {seen}/{count} in {cold_seconds:.2f} s "
              f"({seen / cold_seconds:.0f}/s)", flush=True)
        if seen != count and not existing:
            failures.append(f"cold enumerate saw {seen}/{count}")
    except OSError as exc:
        failures.append(f"cold enumerate: {exc!r}")
        print(f"cold enumerate failed: {exc!r}", flush=True)

    # The original G21 run had these suites active during the 32-thread deletion.
    suites = []
    winfsp = os.path.join(tests_dir, "winfsp-tests-x64.exe")
    winfsp_cwd = None
    if run_tests and os.path.exists(winfsp):
        # The external suite uses the current directory and rejects a path argument;
        # give it a fresh directory so its fixed create names do not collide.
        winfsp_cwd = os.path.join(root, f"winfsp-{os.getpid()}")
        os.makedirs(winfsp_cwd, exist_ok=True)
        suites.append(("winfsp-tests",
                       [winfsp, "--external", "--resilient"],
                       os.path.join(root, f"g21-winfsp-{os.getpid()}.log"), winfsp_cwd))
    semantics = os.path.join(tests_dir, "fs_semantics.exe")
    # Keep the root short: name_length_limits builds a 236-character name under it.
    semantics_root = os.path.join(os.path.splitdrive(root)[0] + "\\", "fs",
                                  f"g21-{os.getpid()}")
    if run_tests and os.path.exists(semantics):
        os.makedirs(semantics_root, exist_ok=True)
        suites.append(("semantics",
                       [semantics, "--target", "beegfs", "--root", semantics_root,
                        "--suite", "all", "--seed", "1", "--stress-seconds", "3"],
                       os.path.join(root, f"g21-semantics-{os.getpid()}.log"), None))
    processes = []
    for name, command, log_path, cwd in suites:
        log = open(log_path, "w", encoding="utf-8")
        process = subprocess.Popen(command, stdout=log, stderr=subprocess.STDOUT, cwd=cwd)
        processes.append((name, process, log, log_path))
        print(f"started {name} (pid {process.pid})", flush=True)

    def remove(t):
        for i in range(t, count, threads):
            try:
                os.remove(os.path.join(run_dir, f"f-{i}.dat"))
            except FileNotFoundError:
                continue
            except OSError as exc:
                failures.append(f"remove {i}: {exc!r}")
                print(f"remove failure {i}: {exc!r}", flush=True)
                return

    delete_seconds = run_parallel(threads, remove)
    print(f"delete: {count} in {delete_seconds:.2f} s "
          f"({count / delete_seconds:.0f}/s), failures={len(failures)}", flush=True)

    suite_results = {}
    for name, process, log, log_path in processes:
        code = process.wait()
        log.close()
        suite_results[name] = code
        print(f"{name}: exit {code} ({log_path})", flush=True)
        if code != 0:
            failures.append(f"{name} exit {code}")
    if winfsp_cwd:
        shutil.rmtree(winfsp_cwd, ignore_errors=True)
    try:
        os.rmdir(run_dir)
    except OSError:
        pass

    result = {"count": count, "threads": threads, "create_seconds": seconds,
              "cold_seconds": cold_seconds, "delete_seconds": delete_seconds,
              "suites": suite_results, "failures": failures[:20]}
    print(json.dumps(result), flush=True)
    if failures:
        for failure in failures[:10]:
            print("FAIL:", failure)
        print(f"evidence kept under {run_dir}")
        print("RESULT FAIL")
        return 1
    print("RESULT PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
