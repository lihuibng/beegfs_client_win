"""Python mmap write/read test for a mounted BeeGFS drive.

usage: python mmap_test.py X:\\win-mut\\mmap-python.bin
"""
import mmap
import os
import sys

SIZE = 65536
PATTERN = bytes(((i * 29 + 11) & 0xFF) for i in range(SIZE))


def main() -> int:
    path = sys.argv[1] if len(sys.argv) > 1 else r"X:\win-mut\mmap-python.bin"
    with open(path, "w+b") as f:
        f.truncate(SIZE)
        with mmap.mmap(f.fileno(), SIZE) as view:
            view[:] = PATTERN
            view.flush()
        os.fsync(f.fileno())

    with open(path, "rb") as f:
        with mmap.mmap(f.fileno(), SIZE, access=mmap.ACCESS_READ) as view:
            if view[:] != PATTERN:
                print("python mmap read-back mismatch", file=sys.stderr)
                return 1

    with open(path, "r+b") as f:
        with mmap.mmap(f.fileno(), SIZE) as view:
            view[0:8] = b"BEEGFS01"
            view.flush()
        os.fsync(f.fileno())

    with open(path, "rb") as f:
        if f.read(8) != b"BEEGFS01":
            print("python mmap update mismatch", file=sys.stderr)
            return 1

    print(f"python mmap OK ({path}, {SIZE} bytes)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
