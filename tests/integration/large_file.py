"""GB-scale sequential write/read with a deterministic block pattern.

Usage: python large_file.py <root> [size_mb]
Writes size_mb MiB, fsyncs, reads every block back and checks the pattern.
Exit 0 when the file size and every byte match.
"""
import os
import sys
import time

BLOCK = 4 << 20


def pattern(index):
    return bytes([index & 0xFF]) * BLOCK


def main():
    root = sys.argv[1] if len(sys.argv) > 1 else r"X:\win-mut"
    size_mb = int(sys.argv[2]) if len(sys.argv) > 2 else 4096
    total = size_mb << 20
    path = os.path.join(root, f"large-{os.getpid()}.bin")
    failures = []
    print(f"writing {size_mb} MiB to {path}", flush=True)
    start = time.monotonic()
    try:
        with open(path, "wb") as f:
            offset = 0
            index = 0
            while offset < total:
                data = pattern(index)
                want = min(BLOCK, total - offset)
                f.write(data[:want])
                offset += want
                index += 1
            f.flush()
            os.fsync(f.fileno())
        write_seconds = time.monotonic() - start
        actual = os.path.getsize(path)
        print(f"write: {size_mb} MiB in {write_seconds:.2f} s "
              f"({size_mb / write_seconds:.1f} MiB/s), size={actual}", flush=True)
        if actual != total:
            failures.append(f"size {actual} != {total}")

        start = time.monotonic()
        checked = 0
        with open(path, "rb") as f:
            index = 0
            while checked < total:
                data = f.read(min(BLOCK, total - checked))
                if not data:
                    failures.append(f"short read at {checked}")
                    break
                if data != pattern(index)[:len(data)]:
                    failures.append(f"pattern mismatch at {checked}")
                    break
                checked += len(data)
                index += 1
        read_seconds = time.monotonic() - start
        print(f"read: {checked} bytes in {read_seconds:.2f} s "
              f"({checked / (1 << 20) / read_seconds:.1f} MiB/s), "
              f"failures={len(failures)}", flush=True)
    finally:
        if failures:
            print(f"evidence kept: {path}")
        else:
            try:
                os.remove(path)
            except OSError as exc:
                print(f"cleanup: {exc!r}")
    if failures:
        for failure in failures[:10]:
            print("FAIL:", failure)
        print("RESULT FAIL")
        return 1
    print("RESULT PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
