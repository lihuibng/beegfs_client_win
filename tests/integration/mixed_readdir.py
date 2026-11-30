"""Mixed Windows/Linux client readdir and invalidation smoke test.

Run the same script on both clients against one shared BeeGFS directory, started within the
timeout of each other. A small barrier protocol uses marker files in the shared directory:
both sides create their files, signal ready, wait for go, then each enumerates until it sees
the peer's files. Phase two writes a shared file and both sides poll the peer's file until
they observe the new version. The Windows side removes the marker files and the directory.

This is a manual smoke test, not the Coordinator/Agent design; the barrier files are the only
cross-client synchronization and the measured times are local (cross-machine clocks are not
compared).

Usage:
  python mixed_readdir.py --side win   --root X:\\win-mut\\mixed-20261125
  python mixed_readdir.py --side linux --root /mnt/beegfs/win-mut/mixed-20261125
Optional: --files N (default 100), --timeout SEC (default 60), --out PATH.
Results JSON defaults to <parent of root>/mixed-result-<side>.json.
"""
import argparse
import json
import os
import sys
import time


def other(side):
    return "linux" if side == "win" else "win"


def write_file(path, data, sync=True):
    with open(path, "wb") as f:
        f.write(data)
        if sync:
            f.flush()
            os.fsync(f.fileno())


def wait_file(path, timeout):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if os.path.exists(path):
            return True
        time.sleep(0.05)
    return False


def barrier(root, side, phase, timeout):
    write_file(os.path.join(root, f"ready-{phase}-{side}"), b"1")
    if not wait_file(os.path.join(root, f"ready-{phase}-{other(side)}"), timeout):
        raise RuntimeError(f"peer did not become ready for {phase}")
    if side == "win":
        write_file(os.path.join(root, f"go-{phase}"), b"1")
    if not wait_file(os.path.join(root, f"go-{phase}"), timeout):
        raise RuntimeError(f"no go for {phase}")


def data_names(root):
    return {e.name for e in os.scandir(root) if e.name.endswith(".dat")}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--side", choices=["win", "linux"], required=True)
    parser.add_argument("--root", required=True)
    parser.add_argument("--files", type=int, default=100)
    parser.add_argument("--timeout", type=float, default=60)
    parser.add_argument("--out", default="")
    args = parser.parse_args()
    root = args.root.rstrip("\\/")
    side = args.side
    peer = other(side)
    out = args.out or os.path.join(os.path.dirname(root), f"mixed-result-{side}.json")
    result = {"side": side, "root": root, "files": args.files, "errors": []}
    try:
        os.makedirs(root, exist_ok=True)

        # Phase 1: each side creates its files, then both wait for a common start and
        # enumerate until the union is visible.
        for i in range(args.files):
            write_file(os.path.join(root, f"{side}-{i}.dat"), b"", sync=False)
        barrier(root, side, "create", args.timeout)
        expected = {f"{side}-{i}.dat" for i in range(args.files)} | {
            f"{peer}-{i}.dat" for i in range(args.files)
        }
        started = time.monotonic()
        seen = set()
        elapsed = None
        while time.monotonic() - started < args.timeout:
            seen = data_names(root)
            if expected <= seen:
                elapsed = time.monotonic() - started
                break
            time.sleep(0.05)
        result["readdir"] = {
            "expected": 2 * args.files,
            "seen": len(seen),
            "complete": expected <= seen,
            "elapsed_s": elapsed,
        }
        write_file(os.path.join(root, f"done-create-{side}"), b"1")
        if not wait_file(os.path.join(root, f"done-create-{peer}"), args.timeout):
            raise RuntimeError("peer did not finish the create phase")

        # Phase 2: both write v1, wait for go, then write v2 after half a second and poll
        # the peer's file until the new content is visible.
        shared = os.path.join(root, f"shared-{side}.txt")
        write_file(shared, b"v1")
        barrier(root, side, "invalidate", args.timeout)
        go_time = time.monotonic()
        time.sleep(0.5)
        # A different length avoids the documented same-size data-only caveat; this phase
        # tests the normal size/version invalidation path.
        write_file(shared, b"v2-updated")
        peer_file = os.path.join(root, f"shared-{peer}.txt")
        seen_v2 = False
        elapsed_inv = None
        started = time.monotonic()
        while time.monotonic() - started < args.timeout:
            try:
                with open(peer_file, "rb") as f:
                    if f.read() == b"v2-updated":
                        seen_v2 = True
                        elapsed_inv = time.monotonic() - go_time
                        break
            except OSError:
                pass
            time.sleep(0.05)
        result["invalidation"] = {"peer": peer, "seen": seen_v2, "elapsed_s": elapsed_inv}
        write_file(os.path.join(root, f"done-invalidate-{side}"), b"1")
        wait_file(os.path.join(root, f"done-invalidate-{peer}"), args.timeout)

        # Each side removes its data; the Windows side removes the markers and the directory.
        for name in list(data_names(root)):
            if name.startswith(f"{side}-"):
                try:
                    os.remove(os.path.join(root, name))
                except OSError:
                    pass
        try:
            os.remove(shared)
        except OSError:
            pass
        if side == "win":
            for name in list(os.scandir(root)):
                if name.name.startswith(("ready-", "go-", "done-")):
                    try:
                        os.remove(name.path)
                    except OSError:
                        pass
            try:
                os.rmdir(root)
            except OSError:
                pass
    except Exception as exc:  # noqa: BLE001 - report and exit non-zero
        result["errors"].append(repr(exc))
    with open(out, "w", encoding="utf-8") as f:
        json.dump(result, f, indent=2)
    print(json.dumps(result))
    ok = (not result["errors"] and result.get("readdir", {}).get("complete") and
          result.get("invalidation", {}).get("seen"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
