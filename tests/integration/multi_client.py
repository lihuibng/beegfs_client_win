"""Multi-machine Coordinator/Agent campaign harness (COMPATIBILITY.md phase 6/13).

The Coordinator owns a plain TCP control channel and drives barriers; it never touches
the filesystem under test. Each Agent runs on its own machine (or its own mount) and
reports phase results. Synchronization never uses marker files on the share, so a stale
directory cache cannot fake a barrier.

Phases:
  1. create    every agent creates `files` empty files in data/<agent>/
  2. enumerate every agent must see files * agents entries across data/*/
  3. write_v1  every agent writes shared/<agent>.txt = "v1-<agent>" and fsyncs
  4. write_v2  every agent rewrites it with a longer "v2-updated-<agent>"
  5. observe   every agent polls the peers' files until it sees their v2 content
  6. hold_open .. final_check: one agent keeps a share-delete handle while the peer
     renames the name, the holder writes/reads through the old handle, the peer
     deletes the name, and the holder reads delete-pending.

Usage:
  python multi_client.py coordinator --listen 0.0.0.0:9100 --agents 2 \
      --root win-mut/multi-<id> --files 100 --results build/multi-client \
      --holder win-a
  python multi_client.py agent --coordinator 127.0.0.1:9100 --name win-a --mount X:
  python multi_client.py --selftest      # two agents on a local temp directory
The holder defaults to the first sorted agent name. Paths are relative to --mount
on each agent, so a Linux agent uses --mount /mnt/beegfs.

Exit 0 = every phase passed. Results are written on the Coordinator only.
"""
import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time

DEFAULT_TIMEOUT = 120.0

if os.name == "nt":
    import ctypes
    import msvcrt

    _k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    _k32.CreateFileW.argtypes = [ctypes.c_wchar_p, ctypes.c_uint32, ctypes.c_uint32,
                                 ctypes.c_void_p, ctypes.c_uint32, ctypes.c_uint32,
                                 ctypes.c_void_p]
    _k32.CreateFileW.restype = ctypes.c_void_p
    _INVALID_HANDLE = ctypes.c_void_p(-1).value
    _GENERIC_READ_WRITE = 0xC0000000
    _SHARE_ALL = 0x7  # FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE
    _OPEN_ALWAYS = 4
    _FILE_ATTRIBUTE_NORMAL = 0x80


def open_hold(path):
    """Open read/write sharing delete, so a peer may rename/delete the name."""
    if os.name == "nt":
        handle = _k32.CreateFileW(path, _GENERIC_READ_WRITE, _SHARE_ALL, None, _OPEN_ALWAYS,
                                  _FILE_ATTRIBUTE_NORMAL, None)
        if handle == _INVALID_HANDLE:
            raise OSError(ctypes.get_last_error(), "CreateFileW failed")
        fd = msvcrt.open_osfhandle(handle, os.O_RDWR)
        return os.fdopen(fd, "r+b", buffering=0)
    return open(path, "r+b", buffering=0)


def send(sock, message):
    sock.write((json.dumps(message) + "\n").encode("utf-8"))
    sock.flush()


def recv(sock):
    line = sock.readline()
    if not line:
        raise ConnectionError("control channel closed")
    return json.loads(line.decode("utf-8"))


def connect(address, timeout):
    host, _, port = address.rpartition(":")
    sock = socket.create_connection((host or "127.0.0.1", int(port)), timeout=timeout)
    sock.settimeout(timeout)
    return sock, sock.makefile("rwb")


class Agent:
    def __init__(self, name, mount):
        self.name = name
        self.mount = mount
        self.base = ""
        self.peers = []
        self.files = 0
        self.timeout = DEFAULT_TIMEOUT
        self.role = -1
        self.hold = None
        self.hold_path = ""

    def path(self, *parts):
        return os.path.join(self.base, *parts)

    def create(self):
        started = time.monotonic()
        directory = self.path("data", self.name)
        os.makedirs(directory, exist_ok=True)
        for i in range(self.files):
            with open(os.path.join(directory, f"f-{self.name}-{i}.dat"), "xb"):
                pass
        return {"count": self.files, "seconds": time.monotonic() - started}

    def enumerate(self):
        started = time.monotonic()
        expected = self.files * len(self.peers)
        missing = []
        seen = 0
        while time.monotonic() - started < self.timeout:
            names = set()
            for peer in self.peers:
                directory = self.path("data", peer)
                try:
                    names.update(entry.name for entry in os.scandir(directory))
                except OSError:
                    pass
            seen = len(names)
            if seen >= expected:
                break
            time.sleep(0.1)
        for peer in self.peers:
            directory = self.path("data", peer)
            try:
                present = {entry.name for entry in os.scandir(directory)}
            except OSError:
                present = set()
            missing += [f"{peer}/{name}" for name in
                        (set(f"f-{peer}-{i}.dat" for i in range(self.files)) - present)]
        return {"seen": seen, "expected": expected, "missing": missing[:20],
                "seconds": time.monotonic() - started,
                "ok": seen >= expected}

    def write(self, content):
        directory = self.path("shared")
        os.makedirs(directory, exist_ok=True)
        path = os.path.join(directory, f"{self.name}.txt")
        with open(path, "wb") as f:
            f.write(content)
            f.flush()
            os.fsync(f.fileno())
        return {"bytes": len(content), "seconds": 0.0}

    def observe(self):
        started = time.monotonic()
        observed = {}
        while len(observed) < len(self.peers) and time.monotonic() - started < self.timeout:
            for peer in self.peers:
                if peer in observed:
                    continue
                path = self.path("shared", f"{peer}.txt")
                try:
                    with open(path, "rb") as f:
                        data = f.read(64)
                except OSError:
                    continue
                if data == f"v2-updated-{peer}".encode():
                    observed[peer] = time.monotonic() - started
            if len(observed) < len(self.peers):
                time.sleep(0.05)
        return {"observations": observed, "seconds": time.monotonic() - started,
                "ok": len(observed) == len(self.peers)}

    # Rename/delete with a live handle. The holder is agent role 0, the peer role 1.
    def hold_open(self):
        directory = self.path("shared")
        os.makedirs(directory, exist_ok=True)
        self.hold_path = os.path.join(directory, "hold.txt")
        self.hold = open_hold(self.hold_path)
        self.hold.seek(0)
        self.hold.write(b"hold-v1")
        self.hold.flush()
        os.fsync(self.hold.fileno())
        return {"opened": True}

    def rename_by_peer(self):
        os.rename(self.path("shared", "hold.txt"),
                  self.path("shared", "hold-renamed.txt"))
        return {"renamed": True}

    def hold_read_write(self):
        self.hold.seek(0)
        before = self.hold.read(64)
        self.hold.seek(0)
        self.hold.write(b"hold-v2-updated")
        self.hold.flush()
        os.fsync(self.hold.fileno())
        old = self.path("shared", "hold.txt")
        new = self.path("shared", "hold-renamed.txt")
        deadline = time.monotonic() + self.timeout
        while time.monotonic() < deadline:
            if not os.path.exists(old) and os.path.exists(new):
                break
            time.sleep(0.05)
        old_exists = os.path.exists(old)
        new_exists = os.path.exists(new)
        return {"ok": before == b"hold-v1" and not old_exists and new_exists,
                "before": before.decode(errors="replace"),
                "old_exists": old_exists, "new_exists": new_exists}

    def delete_by_peer(self):
        path = self.path("shared", "hold-renamed.txt")
        os.remove(path)
        return {"deleted": True}

    def hold_read_after_delete(self):
        self.hold.seek(0)
        data = self.hold.read(64)
        return {"ok": data == b"hold-v2-updated",
                "read": data.decode(errors="replace")}

    def hold_close(self):
        if self.hold is not None:
            self.hold.close()
            self.hold = None
        return {"closed": True}

    def final_check(self):
        path = self.path("shared", "hold-renamed.txt")
        deadline = time.monotonic() + self.timeout
        while time.monotonic() < deadline and os.path.exists(path):
            time.sleep(0.05)
        return {"ok": not os.path.exists(path)}

    def cleanup(self):
        try:
            self.hold_close()
        except OSError:
            pass
        shutil.rmtree(self.path("data", self.name), ignore_errors=True)
        try:
            os.remove(self.path("shared", f"{self.name}.txt"))
        except OSError:
            pass
        for directory in (self.path("data"), self.path("shared"), self.base):
            try:
                os.rmdir(directory)
            except OSError:
                pass


def agent_main(address, name, mount):
    sock, stream = connect(address, DEFAULT_TIMEOUT)
    send(stream, {"event": "hello", "name": name, "mount": mount})
    agent = Agent(name, mount)
    try:
        while True:
            message = recv(stream)
            command = message.get("cmd")
            if command == "configure":
                agent.base = os.path.join(mount, message["root"])
                agent.peers = message["peers"]
                agent.files = int(message["files"])
                agent.timeout = float(message.get("timeout", DEFAULT_TIMEOUT))
                agent.role = int(message.get("role", -1))
                send(stream, {"event": "ready", "name": name})
            elif command == "create":
                send(stream, {"event": "done", "phase": "create", **agent.create()})
            elif command == "enumerate":
                send(stream, {"event": "done", "phase": "enumerate", **agent.enumerate()})
            elif command == "write_v1":
                send(stream, {"event": "done", "phase": "write_v1",
                              **agent.write(f"v1-{name}".encode())})
            elif command in ("write_v2", "observe"):
                if command == "write_v2":
                    result = agent.write(f"v2-updated-{name}".encode())
                    send(stream, {"event": "done", "phase": "write_v2", **result})
                else:
                    send(stream, {"event": "done", "phase": "observe", **agent.observe()})
            elif command in ("hold_open", "rename_peer", "hold_read_write",
                             "delete_peer", "hold_read_after_delete", "hold_close",
                             "final_check"):
                handlers = {
                    "hold_open": agent.hold_open,
                    "rename_peer": agent.rename_by_peer,
                    "hold_read_write": agent.hold_read_write,
                    "delete_peer": agent.delete_by_peer,
                    "hold_read_after_delete": agent.hold_read_after_delete,
                    "hold_close": agent.hold_close,
                    "final_check": agent.final_check,
                }
                holder = command in ("hold_open", "hold_read_write",
                                     "hold_read_after_delete", "hold_close")
                participant = (agent.role == 0) if holder else (agent.role == 1)
                if participant:
                    result = handlers[command]()
                    send(stream, {"event": "done", "phase": command, **result})
                else:
                    send(stream, {"event": "done", "phase": command, "skipped": True})
            elif command == "cleanup":
                agent.cleanup()
                send(stream, {"event": "done", "phase": "cleanup"})
            elif command == "bye":
                return 0
            else:
                send(stream, {"event": "error", "message": f"unknown command {command}"})
                return 1
    except (ConnectionError, OSError, ValueError) as exc:
        print(f"agent {name}: {exc!r}", file=sys.stderr)
        return 1
    finally:
        stream.close()
        sock.close()


class Coordinator:
    def __init__(self, listener, agents, root, files, results, timeout, holder=None):
        self.listener = listener
        self.agents = agents
        self.root = root
        self.files = files
        self.results = results
        self.timeout = timeout
        self.holder = holder
        self.peers = {}

    def accept(self):
        names = []
        while len(names) < self.agents:
            conn, address = self.listener.accept()
            conn.settimeout(self.timeout)
            stream = conn.makefile("rwb")
            hello = recv(stream)
            if hello.get("event") != "hello":
                conn.close()
                raise RuntimeError(f"unexpected hello from {address}: {hello}")
            name = hello["name"]
            self.peers[name] = (conn, stream)
            names.append(name)
            print(f"agent connected: {name} from {address}")
        return sorted(names)

    def broadcast(self, command, phase=None):
        for _, stream in self.peers.values():
            send(stream, command)
        replies = {}
        for name, (_, stream) in self.peers.items():
            while True:
                reply = recv(stream)
                if reply.get("event") == "error":
                    raise RuntimeError(f"{name}: {reply.get('message')}")
                if reply.get("event") == "done" and reply.get("phase") == phase:
                    replies[name] = reply
                    break
        return replies

    def run(self):
        names = self.accept()
        order = names
        if self.holder and self.holder in names:
            order = [self.holder] + [name for name in names if name != self.holder]
        for name, (_, stream) in self.peers.items():
            send(stream, {"cmd": "configure", "root": self.root, "peers": names,
                          "files": self.files, "timeout": self.timeout,
                          "role": order.index(name)})
        for name, (_, stream) in self.peers.items():
            reply = recv(stream)
            if reply.get("event") != "ready":
                raise RuntimeError(f"{name} did not accept the configuration: {reply}")
        summary = {"agents": names, "files": self.files, "phases": {}}
        failures = []

        def phase(label, command, key, check):
            print(f"phase {label}...")
            replies = self.broadcast({"cmd": command}, key)
            summary["phases"][label] = replies
            for name, reply in replies.items():
                problem = check(reply)
                if problem:
                    failures.append(f"{label}/{name}: {problem}")
            detail = ", ".join(
                f"{n}:" + " ".join(f"{k}={v}" for k, v in r.items()
                                   if k in ("count", "seen", "expected", "seconds", "ok")
                                   and not isinstance(v, list))
                for n, r in replies.items())
            print(f"  {detail}")

        phase("create", "create", "create",
              lambda r: None if r["count"] == self.files else f"created {r['count']}")
        phase("enumerate", "enumerate", "enumerate",
              lambda r: None if r["ok"] else f"missing {r.get('missing')}")
        phase("write_v1", "write_v1", "write_v1", lambda r: None)
        phase("write_v2", "write_v2", "write_v2", lambda r: None)
        phase("observe", "observe", "observe",
              lambda r: None if r["ok"] else f"unseen {r.get('observations')}")

        if len(names) >= 2:
            def participant_ok(reply, key):
                if reply.get("skipped"):
                    return None
                return None if reply.get(key) else f"missing {key}: {reply}"

            # Holder (role 0) keeps a share-delete handle across the peer's rename,
            # write-through-handle, delete, and delete-pending read.
            phase("hold_open", "hold_open", "hold_open",
                  lambda r: participant_ok(r, "opened"))
            phase("rename_peer", "rename_peer", "rename_peer",
                  lambda r: participant_ok(r, "renamed"))
            phase("hold_read_write", "hold_read_write", "hold_read_write",
                  lambda r: participant_ok(r, "ok"))
            phase("delete_peer", "delete_peer", "delete_peer",
                  lambda r: participant_ok(r, "deleted"))
            phase("hold_read_after_delete", "hold_read_after_delete",
                  "hold_read_after_delete", lambda r: participant_ok(r, "ok"))
            phase("hold_close", "hold_close", "hold_close",
                  lambda r: participant_ok(r, "closed"))
            phase("final_check", "final_check", "final_check",
                  lambda r: participant_ok(r, "ok"))
        else:
            failures.append("rename/delete phases need two agents")
        self.broadcast({"cmd": "cleanup"}, "cleanup")
        for _, stream in self.peers.values():
            send(stream, {"cmd": "bye"})
        summary["failures"] = failures
        os.makedirs(self.results, exist_ok=True)
        with open(os.path.join(self.results, "summary.json"), "w", encoding="utf-8") as out:
            json.dump(summary, out, indent=2)
        print(f"results: {os.path.join(self.results, 'summary.json')}")
        if failures:
            for failure in failures:
                print("FAIL:", failure)
            print("RESULT FAIL")
            return 1
        print("RESULT PASS")
        return 0


def coordinator_main(listen, agents, root, files, results, timeout, holder=None):
    host, _, port = listen.rpartition(":")
    listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    listener.bind((host or "0.0.0.0", int(port)))
    listener.listen(agents)
    listener.settimeout(timeout)
    print(f"coordinator on {listener.getsockname()} waiting for {agents} agent(s)")
    try:
        return Coordinator(listener, agents, root, files, results, timeout,
                           holder).run()
    finally:
        listener.close()


def selftest():
    """Run coordinator + two agents against a local temp directory."""
    probe = socket.socket()
    probe.bind(("127.0.0.1", 0))
    port = probe.getsockname()[1]
    probe.close()
    root = tempfile.mkdtemp(prefix="beegfs-multi-")
    results = os.path.join(root, "results")
    me = os.path.abspath(__file__)
    coordinator = subprocess.Popen(
        [sys.executable, me, "coordinator", "--listen", f"127.0.0.1:{port}",
         "--agents", "2", "--root", "multi-selftest", "--files", "20",
         "--results", results, "--timeout", "30"])
    time.sleep(0.5)
    agents = [subprocess.Popen(
        [sys.executable, me, "agent", "--coordinator", f"127.0.0.1:{port}",
         "--name", f"local-{i}", "--mount", root]) for i in range(2)]
    try:
        code = coordinator.wait(timeout=60)
        for agent in agents:
            if agent.wait(timeout=10) != 0:
                code = 1
        return code
    finally:
        for process in [coordinator, *agents]:
            if process.poll() is None:
                process.kill()
        shutil.rmtree(root, ignore_errors=True)


def main():
    args = sys.argv[1:]
    if args[:1] == ["--selftest"]:
        return selftest()
    if not args:
        print(__doc__)
        return 1
    role = args[0]
    options = {}
    index = 1
    while index < len(args):
        key = args[index].lstrip("-")
        options[key] = args[index + 1]
        index += 2
    if role == "agent":
        return agent_main(options["coordinator"], options["name"], options["mount"])
    if role == "coordinator":
        return coordinator_main(
            options["listen"], int(options["agents"]), options["root"],
            int(options.get("files", 100)),
            options.get("results", os.path.join("build", "multi-client")),
            float(options.get("timeout", DEFAULT_TIMEOUT)),
            options.get("holder"))
    print(f"unknown role {role}")
    return 1


if __name__ == "__main__":
    sys.exit(main())
