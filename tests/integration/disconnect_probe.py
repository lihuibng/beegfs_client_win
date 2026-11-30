"""Network disconnect probe (COMPATIBILITY.md 11.1).

Blocks 192.0.2.20 with temporary Windows Firewall rules while a reader thread,
a writer thread and an fsync on a dirty handle are active, then removes the
rules and verifies: no fsync reported success while the link was blocked, the
dirty handle flushed fail-closed, new I/O works after recovery, and every
fsynced block of the writer file is intact.

Requires Administrator (firewall rules). Rules are removed on exit; stale
probe rules are removed at startup. Exit 0 = pass, 1 = contract violation,
2 = no outage observed.

A hard kill skips the atexit cleanup. If the lab link stays blocked, run
`disconnect_probe.py --cleanup` before anything else.
"""
import atexit
import ctypes
import msvcrt
import os
import socket
import struct
import subprocess
import sys
import threading
import time
import zlib

_k32 = ctypes.WinDLL("kernel32", use_last_error=True)
_k32.CreateFileW.restype = ctypes.c_void_p
_k32.CreateFileW.argtypes = [ctypes.c_wchar_p, ctypes.c_uint32,
                             ctypes.c_uint32, ctypes.c_void_p,
                             ctypes.c_uint32, ctypes.c_uint32,
                             ctypes.c_void_p]
_k32.WriteFile.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_uint32,
                           ctypes.POINTER(ctypes.c_uint32), ctypes.c_void_p]
_k32.FlushFileBuffers.argtypes = [ctypes.c_void_p]
_k32.CloseHandle.argtypes = [ctypes.c_void_p]
INVALID_HANDLE = ctypes.c_void_p(-1).value
GENERIC_READ_WRITE = 0xC0000000
CREATE_ALWAYS = 2
FILE_ATTRIBUTE_NORMAL = 0x80


def win32_create_write(path):
    """Create+write+flush through raw Win32; returns (stage, GetLastError)."""
    handle = _k32.CreateFileW(path, GENERIC_READ_WRITE, 0, None, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, None)
    if handle == INVALID_HANDLE:
        return "CreateFileW", ctypes.get_last_error()
    try:
        buf = ctypes.create_string_buffer(b"Y" * 4096)
        written = ctypes.c_uint32(0)
        if not _k32.WriteFile(handle, buf, 4096, ctypes.byref(written), None):
            return "WriteFile", ctypes.get_last_error()
        if not _k32.FlushFileBuffers(handle):
            return "FlushFileBuffers", ctypes.get_last_error()
        return "OK", 0
    finally:
        _k32.CloseHandle(handle)

SERVER = "192.0.2.20"
RULE = "BeeGFS disconnect probe"
BLOCK = 16 * 1024
HEADER = struct.Struct("<4sQI")  # magic, offset, crc32 -> 16 bytes
MAGIC = b"BGDX"
FSYNC_EVERY = 8
BLOCK_SECONDS = 15


def apply_rules(add):
    for direction in ("out", "in"):
        name = f"{RULE} {direction}"
        if add:
            cmd = ["netsh", "advfirewall", "firewall", "add", "rule",
                   f"name={name}", f"dir={direction}", "action=block",
                   f"remoteip={SERVER}"]
        else:
            cmd = ["netsh", "advfirewall", "firewall", "delete", "rule",
                   f"name={name}"]
        subprocess.run(cmd, capture_output=True, check=False)


def remove_rules():
    apply_rules(False)


atexit.register(remove_rules)


def block_bytes(seq):
    offset = seq * BLOCK
    body = bytes(((offset + i) & 0xFF) for i in range(BLOCK - HEADER.size))
    return HEADER.pack(MAGIC, offset, zlib.crc32(body)) + body


def now():
    return time.monotonic()


def main():
    if "--cleanup" in sys.argv[1:]:
        remove_rules()
        print("disconnect probe firewall rules removed")
        return 0
    root = sys.argv[1] if len(sys.argv) > 1 and not sys.argv[1].startswith("--") \
        else r"X:\win-mut"
    test_dir = os.path.join(root, f"disconnect-{os.getpid()}")
    os.makedirs(test_dir, exist_ok=True)
    remove_rules()  # stale leftovers from an interrupted run

    baseline = os.path.join(test_dir, "baseline.bin")
    with open(baseline, "wb") as f:
        f.write(b"A" * (1024 * 1024))
        f.flush()
        os.fsync(f.fileno())

    dirty_path = os.path.join(test_dir, "dirty.bin")
    with open(dirty_path, "wb") as f:
        f.write(b"A" * (1024 * 1024))
        f.flush()
        os.fsync(f.fileno())
    dirty = open(dirty_path, "r+b")
    dirty.seek(0)
    dirty.write(b"B" * (256 * 1024))
    dirty.flush()  # hand to the OS, do not fsync

    writer_path = os.path.join(test_dir, "writer.bin")
    writer = open(writer_path, "w+b")
    reader = open(baseline, "rb")
    stop = threading.Event()
    events = []
    state = {"last_synced": -1, "writer_error": None,
             "reader_errors": 0, "reader_ok": 0}

    def writer_loop():
        seq = 0
        while not stop.is_set():
            try:
                writer.seek(seq * BLOCK)
                writer.write(block_bytes(seq))
                if seq % FSYNC_EVERY == FSYNC_EVERY - 1:
                    writer.flush()
                    os.fsync(writer.fileno())
                    state["last_synced"] = seq
                    events.append((now(), "writer-fsync", seq, True))
                else:
                    events.append((now(), "writer-write", seq, True))
                seq += 1
            except Exception as exc:  # noqa: BLE001 - record the real error
                state["writer_error"] = repr(exc)
                events.append((now(), "writer-error", repr(exc), False))
                return

    def reader_loop():
        while not stop.is_set():
            try:
                reader.seek(0)
                data = reader.read(4096)
                if data == b"A" * 4096:
                    state["reader_ok"] += 1
                else:
                    state["reader_errors"] += 1
                events.append((now(), "reader-read", len(data), True))
                time.sleep(0.005)
            except Exception as exc:  # noqa: BLE001
                state["reader_errors"] += 1
                events.append((now(), "reader-error", repr(exc), False))

    threads = [threading.Thread(target=writer_loop, daemon=True),
               threading.Thread(target=reader_loop, daemon=True)]
    for t in threads:
        t.start()
    time.sleep(1.0)

    outage = False
    flush_ok = None
    flush_ms = 0
    new_io_ok = None
    new_io_error = ""
    block_start = block_end = 0.0
    try:
        apply_rules(True)
        time.sleep(2.0)  # let the filters take effect
        block_start = now()
        try:
            probe = socket.create_connection((SERVER, 8008), timeout=2)
            probe.close()
            print(f"RESULT NO-OUTAGE: new connect to {SERVER}:8008 succeeded")
            return 2
        except OSError:
            outage = True
        started = now()
        try:
            dirty.flush()
            handle = msvcrt.get_osfhandle(dirty.fileno())
            if _k32.FlushFileBuffers(handle):
                flush_ok = True
            else:
                flush_ok = False
                print(f"dirty FlushFileBuffers during outage: Win32 error "
                      f"{ctypes.get_last_error()}")
        except Exception as exc:  # noqa: BLE001
            flush_ok = False
            print(f"dirty flush during outage: FAILED ({exc!r})")
        flush_ms = int((now() - started) * 1000)
        stage, code = win32_create_write(os.path.join(test_dir, "win32.bin"))
        print(f"raw Win32 during outage: {stage} error={code}")
        try:
            with open(os.path.join(test_dir, "new.bin"), "wb") as f:
                f.write(b"X" * 4096)
                f.flush()
                os.fsync(f.fileno())
            new_io_ok = True
        except Exception as exc:  # noqa: BLE001
            new_io_ok = False
            new_io_error = repr(exc)
        while now() - block_start < BLOCK_SECONDS:
            time.sleep(0.5)
        block_end = now()
    finally:
        remove_rules()
        time.sleep(2.0)

    stop.set()
    for t in threads:
        t.join(timeout=10)
    writer.close()
    reader.close()
    try:
        dirty.close()
    except OSError:
        pass

    recovery_ok = False
    recovery_error = ""
    try:
        recover_path = os.path.join(test_dir, "recover.bin")
        with open(recover_path, "wb") as f:
            f.write(b"R" * 65536)
            f.flush()
            os.fsync(f.fileno())
        with open(recover_path, "rb") as f:
            recovery_ok = f.read() == b"R" * 65536
    except Exception as exc:  # noqa: BLE001
        recovery_error = repr(exc)

    # Post-outage bytes of the dirty file must be the pre-outage images only.
    dirty_state = "unreadable"
    try:
        with open(dirty_path, "rb") as f:
            data = f.read()
        dirty_state = (f"len={len(data)} "
                       f"A={data.count(b'A')} B={data.count(b'B')} "
                       f"other={len(data) - data.count(b'A') - data.count(b'B')}")
    except Exception as exc:  # noqa: BLE001
        dirty_state = repr(exc)

    # Writer file: every complete block must match its offset and CRC; all
    # blocks through the last fsync must exist.
    corrupt = 0
    complete = 0
    with open(writer_path, "rb") as f:
        raw = f.read()
    for seq in range(len(raw) // BLOCK):
        chunk = raw[seq * BLOCK:(seq + 1) * BLOCK]
        magic, offset, crc = HEADER.unpack(chunk[:HEADER.size])
        body = chunk[HEADER.size:]
        if magic != MAGIC or offset != seq * BLOCK or \
                crc != zlib.crc32(body) or \
                body != block_bytes(seq)[HEADER.size:]:
            corrupt += 1
        else:
            complete += 1
    synced = state["last_synced"]
    missing_synced = max(0, synced + 1 - complete)
    silent_fsync = [e for e in events
                    if e[1] == "writer-fsync" and e[3] and
                    block_start < e[0] < block_end and
                    e[0] - block_start > 2.0]

    print(f"outage={outage} flush_ok={flush_ok} flush_ms={flush_ms} "
          f"new_io_ok={new_io_ok} recovery_ok={recovery_ok}")
    print(f"writer: last_fsynced={synced} complete={complete} "
          f"corrupt={corrupt} missing_synced={missing_synced} "
          f"silent_fsync={len(silent_fsync)} error={state['writer_error']}")
    print(f"reader: ok={state['reader_ok']} errors={state['reader_errors']}")
    print(f"dirty after outage: {dirty_state}")
    if new_io_error:
        print(f"new I/O during outage: {new_io_error}")
    if recovery_error:
        print(f"recovery error: {recovery_error}")

    failures = []
    if flush_ok is not False:
        failures.append("dirty flush during the outage did not fail")
    if new_io_ok is not False:
        failures.append("new I/O succeeded during the outage")
    if silent_fsync:
        failures.append(f"{len(silent_fsync)} fsync(s) reported success during the outage")
    if not recovery_ok:
        failures.append("new I/O failed after recovery")
    if corrupt or missing_synced:
        failures.append("writer file integrity failed")
    if failures:
        for failure in failures:
            print("FAIL:", failure)
        print("RESULT FAIL")
        return 1
    print("RESULT PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
