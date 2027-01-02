#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run real metaserver, node and FUSE processes in two disposable Linux networks."""
import argparse
from collections import Counter
import errno
import hashlib
import json
import os
from pathlib import Path
import resource
import secrets
import socket
import ssl
import struct
import subprocess
import sys
import tempfile
import time

from transport import DROP_ACK, DROPPED, LINK, LOOPBACK, certificates, context

HERE = Path(__file__).resolve().parent
ROOT = Path("/tmp/pilot")
META = 50505
NODES = {"a": 50101, "b": 50102, "a2": 50103, "b2": 50104}
PROFILE = "50505,a:50101,b:50102,a2:50103,b2:50104"
DATA = bytes(range(256)) * 16 + b"\x00|%\n\xff"
OVERWRITE = DATA[::-1]
SERVICES = ("metaserver", "node", "simpli_fuse_adapter")


def check(ok, message):
    if not ok:
        raise RuntimeError(message)


def sha(data):
    return hashlib.sha256(data).hexdigest()


def command(*args):
    return subprocess.check_output(args, text=True, timeout=10).strip()


def read_exact(stream, length):
    data = bytearray()
    while len(data) < length:
        block = stream.recv(length - len(data))
        check(block, "truncated frame")
        data.extend(block)
    return bytes(data)


def receive(stream):
    length, = struct.unpack("!I", read_exact(stream, 4))
    check(length <= 262144, "unexpected length")
    return read_exact(stream, length)


def frame(op, name="probe", content="", address="", port=0, size=0, path="", uid=0):
    body = "|".join(map(str, (op, name, content, address, port, 0, 0, uid, 0, 0,
                              size, "", path, ""))).encode()
    return struct.pack("!I", len(body)) + body


def request(port, payload):
    with socket.create_connection((LOOPBACK, port), timeout=4) as stream:
        stream.sendall(payload)
        return receive(stream)


def link_bytes():
    info = json.loads(command("ip", "-s", "-j", "link", "show", "dev", "sim-left"))[0]["stats64"]
    return {"left_to_right": info["tx"]["bytes"], "right_to_left": info["rx"]["bytes"]}


def replica(port, expected):
    with socket.create_connection((LOOPBACK, port), timeout=4) as stream:
        stream.sendall(frame(49))
        check(receive(stream) == b"OK", "missing readable replica")
        actual = receive(stream)
        check(actual == expected, "replica mismatch")
        print(f"PASS replica {port} {len(actual)} bytes SHA256 {sha(actual)}")


def reject_uncertified():
    for name in (None, "other"):
        try:
            with socket.create_connection((LINK["right"], NODES["b"]), timeout=3) as raw:
                with context(name).wrap_socket(raw, server_hostname="right.test") as tls:
                    tls.sendall(frame(49))
                    check(tls.recv(1) == b"", "untrusted transport got a reply")
        except (ssl.SSLError, ConnectionResetError, BrokenPipeError):
            pass
    print("PASS missing client certificate and wrong peer identity refused")


def expect_errno(action, expected):
    try:
        action()
    except OSError as error:
        check(error.errno == expected, f"expected errno {expected}, got {error.errno}")
    else:
        raise RuntimeError(f"operation succeeded despite expected errno {expected}")


def failed_checkpoint(path, checkpoint):
    # Substitute a directory in this disposable fixture. Both writers use
    # same-directory staging and must refuse to replace a non-regular file.
    saved = checkpoint.with_suffix(".saved")
    checkpoint.rename(saved)
    try:
        checkpoint.mkdir()
        with path.open("r+b", buffering=0) as f:
            expect_errno(lambda: os.fsync(f.fileno()), errno.EIO)
    finally:
        checkpoint.rmdir()
        saved.rename(checkpoint)
    with path.open("r+b", buffering=0) as f:
        os.fsync(f.fileno())


def limit():
    for kind, value in ((resource.RLIMIT_NOFILE, 96), (resource.RLIMIT_CPU, 60),
                        (resource.RLIMIT_FSIZE, 8 << 20), (resource.RLIMIT_CORE, 0),
                        (resource.RLIMIT_AS, 512 << 20)):
        resource.setrlimit(kind, (value, value))


class Pilot:
    def __init__(self, state):
        self.state = state
        self.key = secrets.token_hex(32)
        self.running = {}
        self.peaks = {}
        self.sequence = 0
        self.right = []
        self.files = state / "meta" / "file_metadata.dat"
        self.registry = state / "meta" / "node_registry.dat"

    def start(self, name, args, side="left", service=False):
        cwd = ROOT / name
        cwd.mkdir(exist_ok=True)
        folder = self.state / name
        folder.mkdir(exist_ok=True, mode=0o700)
        env = dict(PATH="/usr/sbin:/usr/bin:/sbin:/bin", HOME=str(cwd), MALLOC_ARENA_MAX="2")
        if service:
            (cwd / "rbac_policy.yaml").write_bytes((ROOT / "rbac_policy.yaml").read_bytes())
            env["SIMPLIDFS_VAR_DIR"] = str(folder)
            if name != "mount":
                env["SIMPLIDFS_CLUSTER_KEY"] = self.key
            args += ["--private-pilot", PROFILE]
        if side == "right":
            args = self.right + args
        with (cwd / "out").open("wb") as stdout, (cwd / "err").open("wb") as stderr:
            self.running[name] = subprocess.Popen(
                args, cwd=cwd, env=env, stdin=subprocess.DEVNULL, stdout=stdout, stderr=stderr,
                preexec_fn=limit)

    def wait(self, label, fn, timeout=15):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            for name, child in self.running.items():
                check(child.poll() is None, f"{name} exited {child.returncode} during {label}")
            try:
                result = fn()
                if result:
                    return result
            except FileNotFoundError:
                pass
            time.sleep(.08)
        raise TimeoutError(label)

    def stop(self, *names):
        for name in names:
            child = self.running[name]
            try:
                status = Path(f"/proc/{child.pid}/status").read_text()
                high = int(status.split("VmHWM:")[1].split()[0])
                self.peaks[name] = max(high, self.peaks.get(name, 0))
            except (OSError, IndexError):
                pass
            child.kill()
        for name in names:
            self.running.pop(name).wait(timeout=5)

    def net(self):
        command("ip", "link", "set", "lo", "up")
        self.start("host", ["unshare", "-n", "sh", "-ec",
                            "ip link set lo up; echo ready; exec sleep 240"])
        self.wait("host namespace", lambda: "ready" in (ROOT / "host/out").read_text())
        pid = self.running["host"].pid
        self.right = ["nsenter", "-t", str(pid), "-n"]
        check(os.readlink(f"/proc/{pid}/ns/net") != os.readlink("/proc/self/ns/net"),
              "networks must be distinct")
        command("ip", "link", "add", "sim-left", "type", "veth", "peer", "name", "sim-right",
                "netns", str(pid))
        for side, prefix in (("left", []), ("right", self.right)):
            dev = "sim-" + side
            command(*prefix, "ip", "address", "add", LINK[side] + "/30", "dev", dev)
            command(*prefix, "ip", "link", "set", dev, "up")
            check(not command(*prefix, "ip", "route", "show", "default"), "default route")
            self.start("relay-" + side, [sys.executable, "-IB", ROOT / "transport.py", side], side)
            self.wait("TLS relay", lambda: side in (ROOT / ("relay-" + side) / "out").read_text())
        print("PASS two isolated network namespaces, no default route, TLS 1.3 relay")

    def service(self, name):
        if name == "meta":
            self.start(name, [ROOT / "metaserver", str(META)], service=True)
            self.wait("metadata listener", lambda: "accept loop" in (ROOT / "meta/err").read_text())
        elif name == "mount":
            self.sequence += 1
            path = ROOT / ("view" + str(self.sequence))
            path.mkdir()
            self.start(name, [ROOT / "simpli_fuse_adapter", LOOPBACK, str(META), path, "-f"],
                       service=True)
            self.wait("FUSE mount", path.is_mount)
            return path / "probe"
        else:
            self.start(name, [ROOT / "node", name, str(NODES[name]), LOOPBACK, str(META)],
                       "left" if name.startswith("a") else "right", service=True)
            self.wait(name + " registration", lambda:
                      f"Node {name} registered from {LOOPBACK}:{NODES[name]}" in
                      (ROOT / "meta/out").read_text(errors="replace"))

    def reject_startup(self, name, expected, *, key=None, profile=PROFILE):
        folder = self.state / name
        folder.mkdir(exist_ok=True, mode=0o700)
        cwd = ROOT / "negative"
        cwd.mkdir(exist_ok=True)
        (cwd / "rbac_policy.yaml").write_bytes((ROOT / "rbac_policy.yaml").read_bytes())
        env = dict(PATH="/usr/sbin:/usr/bin:/sbin:/bin", HOME=str(cwd),
                   SIMPLIDFS_VAR_DIR=str(folder), MALLOC_ARENA_MAX="2")
        if key is not None:
            env["SIMPLIDFS_CLUSTER_KEY"] = key
        args = ([ROOT / "metaserver", str(META)] if name == "meta" else
                [ROOT / "node", name, str(NODES[name]), LOOPBACK, str(META)])
        result = subprocess.run(args + ["--private-pilot", profile], env=env, cwd=cwd,
                                capture_output=True, timeout=5, preexec_fn=limit)
        check(result.returncode == 1 and expected in result.stderr,
              f"startup did not refuse {expected!r} as expected")
        check(not key or key.encode() not in result.stdout + result.stderr, "key in diagnostics")

    def heartbeats(self, cursor):
        def complete():
            log = (ROOT / "meta/out").read_text(errors="replace")
            return (any(f["operation"] == 8 and f["toward"] == "left"
                        for f in self.traffic()[cursor:]) and
                    all(f"Heartbeat received from node {n}" in log for n in ("a", "b")) and
                    self.live("a") and self.live("b"))
        self.wait("fresh bidirectional heartbeat", complete, 23)

    def topology(self):
        for side, prefix in (("left", []), ("right", self.right)):
            bound = [line.split()[3] for line in command(*prefix, "ss", "-H", "-ltn").splitlines()]
            check(bound and all(endpoint.split(":")[0] in (LOOPBACK, LINK[side])
                                and not endpoint.endswith(":9100") for endpoint in bound),
                  f"unexpected listener {side} {bound}")
            print(f"PASS {side} listeners {sorted(bound)}")

    def live(self, name):
        return any(row.startswith(f"{name}|{LOOPBACK}:{NODES[name]}|") and row.endswith("|1")
                   for row in self.registry.read_text().splitlines())

    def placement(self, expected_size=len(DATA)):
        for row in self.files.read_text().splitlines():
            name, cid, _, size, ids = row.split("|")
            if name == "probe" and cid and int(size) == expected_size:
                return cid, ids.split(",")
        return "", []

    def relay_events(self):
        return [json.loads(row) for row in (ROOT / "relay-left/out").read_text().splitlines()]

    def traffic(self):
        return [item for item in self.relay_events() if "toward" in item]

    def sessions(self):
        return Counter(item["session"] for item in self.relay_events() if "session" in item)

    def idle_sample(self, cursor):
        # Include transport overhead and prove that the initial TLS stream
        # is reused across two normal idle heartbeats.
        sessions = self.sessions()
        before = link_bytes()
        start = time.monotonic()
        self.wait("two otherwise idle heartbeat exchanges",
                  lambda: len(self.traffic()) >= cursor + 4, 27)
        elapsed = time.monotonic() - start
        after = link_bytes()
        events = self.traffic()[cursor:]
        check([e["operation"] for e in events] == [8, None, 8, None],
              "unexpected traffic in heartbeat sample")
        delta = {key: after[key] - before[key] for key in before}
        check(self.sessions() == sessions, "idle heartbeat opened another TLS connection")
        print("IDLE", json.dumps(dict(seconds=round(elapsed, 2), heartbeats=2,
                                      new_tls_sessions=0, **delta)))
        return self.stats("idle", cursor)

    def stats(self, phase, old):
        current = self.traffic()
        totals = {}
        for target in ("left", "right"):
            rows = [f for f in current[old:] if f["toward"] == target]
            requests = Counter(f["operation"] for f in rows if f["operation"] is not None)
            totals["to_" + target] = dict(frame_bytes=sum(f["bytes"] for f in rows),
                                          frames=len(rows), requests=sum(requests.values()),
                                          by_operation=dict(requests))
        print("TRAFFIC", phase, json.dumps(totals, sort_keys=True))
        return len(current)

    def dump(self):
        for name in self.running:
            for stream in ("out", "err"):
                data = (ROOT / name / stream).read_bytes()
                if data:
                    print(name, stream, data[-480:].decode(errors="replace"), file=sys.stderr)


def exercise(state):
    pilot = Pilot(state)
    try:
        pilot.net()
        pilot.reject_startup("meta", b"stable cluster key")
        pilot.reject_startup("a", b"stable cluster key", key="invalid")
        pilot.reject_startup("meta", b"duplicate private pilot port", key=pilot.key,
                             profile="50505,a:50101,b:50101")
        pilot.service("meta")
        pilot.reject_startup("meta", b"exclusive private state", key=pilot.key)
        print("PASS key, topology and exclusive state requirements")
        pilot.service("a")
        pilot.service("b")
        path = pilot.service("mount")
        pilot.wait("both live in registry", lambda: pilot.live("a") and pilot.live("b"))
        pilot.topology()
        reject_uncertified()
        for op, name, addr, port in [(7, "a2", LOOPBACK, NODES["b"]),
                                     (7, "unknown", LOOPBACK, NODES["a2"]),
                                     (8, "a2", LOOPBACK, NODES["a2"]),
                                     (8, "b", "192.0.2.1", NODES["b"])]:
            reply = request(META, frame(op, name, address=addr, port=port)).split(b"|")
            check(int(reply[5]) == errno.EPERM, "unexpected peer accepted")
        pilot.heartbeats(0)
        print("PASS remote registration and heartbeat, unexpected peers refused")
        cursor = pilot.stats("registration", 0)
        cursor = pilot.idle_sample(cursor)
        with path.open("xb", buffering=0) as target:
            check(target.write(DATA) == len(DATA), "short write")
            os.fsync(target.fileno())
        first_cid, ids = pilot.placement()
        check(sorted(ids) == ["a", "b"], "two distinct copies required")
        for name in ids:
            replica(NODES[name], DATA)
        legacy = request(META, frame(48, "a", content="Deleted: probe")).split(b"|")
        check(int(legacy[5]) == errno.EOPNOTSUPP, "unexpected cache delta accepted")
        check(request(NODES["a"], frame(9)) == b"EIO", "legacy replication accepted")
        check(path.read_bytes() == DATA, "mounted read mismatch")
        expect_errno(lambda: os.truncate(path, 65537), errno.EFBIG)
        failed_checkpoint(path, state / "b/b_state.yaml")
        failed_checkpoint(path, pilot.files)
        check(path.read_bytes() == DATA, "failed checkpoint changed file")
        print("PASS legacy cache replay, duplicate push and oversize file refused")
        print("PASS replica and metadata checkpoint failures returned EIO, retry OK")
        with path.open("r+b", buffering=0) as target:
            check(target.write(OVERWRITE) == len(OVERWRITE), "short overwrite")
            os.fdatasync(target.fileno())
            ack = time.monotonic()
            pilot.stop("meta", "a", "b")
        pilot.stop("mount")
        print(f"PASS forced process loss {(time.monotonic()-ack)*1000:.1f} ms after fdatasync")
        cid, order = pilot.placement()
        check(first_cid != cid and ids == order, "overwrite metadata not published")
        for name in ids:
            file = state / name / f"{name}_state.yaml"
            check(file.is_file() and file.stat().st_size > 0, "missing durable state")
            print(f"CHECKPOINT {name} {file.stat().st_size} bytes SHA256 {sha(file.read_bytes())}")
        cursor = pilot.stats("create_sync_overwrite", cursor)

        pilot.reject_startup("a", b"checkpoint restore failed", key=secrets.token_hex(32))
        pilot.reject_startup("meta", b"private topology mismatch", key=pilot.key,
                             profile=PROFILE.replace("50104", "50105"))
        node_state = state / "a/a_state.yaml"
        node_state.rename(node_state.with_suffix(".saved"))
        try:
            pilot.reject_startup("a", b"missing or invalid private checkpoint", key=pilot.key)
        finally:
            node_state.with_suffix(".saved").rename(node_state)
        print("PASS wrong key, changed topology and missing checkpoint refused on restart")
        pilot.service("meta")
        pilot.service("a")
        pilot.service("b")
        path = pilot.service("mount")
        pilot.heartbeats(cursor)
        check(path.read_bytes() == OVERWRITE, "mounted restart mismatch")
        for name in ids:
            replica(NODES[name], OVERWRITE)
        check(pilot.placement() == (cid, order), "restored placement changed")
        print("PASS remount and two independent restart reads")
        cursor = pilot.stats("restart", cursor)

        # Keep both nodes alive and lose just the authority. A fresh mount
        # can use it again only after the original service has restarted.
        pilot.stop("mount", "meta")
        pilot.service("meta")
        pilot.heartbeats(cursor)
        path = pilot.service("mount")
        check(path.read_bytes() == OVERWRITE, "metadata-only restart mismatch")
        with path.open("r+b", buffering=0) as f:
            os.fsync(f.fileno())
        print("PASS restarted original authority, surviving nodes resumed heartbeat and sync")
        cursor = pilot.stats("metadata_restart", cursor)

        with path.open("r+b", buffering=0) as target:
            pilot.stop("b")
            stopped = time.monotonic()
            expect_errno(lambda: os.fsync(target.fileno()), errno.EIO)
        check(path.read_bytes() == OVERWRITE, "survivor read failed")
        pilot.wait("offline slot recorded", lambda: not pilot.live("b"), 46)
        check(pilot.placement() == (cid, order), "lost data or invented a replica")
        elapsed = time.monotonic() - stopped
        check(elapsed > 22, "unexpected early expiration")
        print(f"PASS survivor readable, sync refused, offline slot retained after {elapsed:.1f}s")
        cursor = pilot.stats("outage", cursor)

        pilot.service("a2")
        pilot.wait("same-host spare", lambda: pilot.live("a2"))
        check(pilot.placement() == (cid, order), "same-host spare counted as independent")
        check(request(NODES["a2"], frame(49)) == b"ENOENT", "same-host spare received data")
        check(not (state / "b2").exists(), "replacement must start empty")
        DROP_ACK.touch()
        pilot.service("b2")
        pilot.wait("lost replacement checkpoint acknowledgement", DROPPED.exists, 18)
        pilot.wait("replacement visible in registry", lambda: pilot.live("b2"))
        check((state / "b2/b2_state.yaml").stat().st_size > 0, "missing repair checkpoint")
        check(pilot.placement() == (cid, order), "unconfirmed replacement published")
        DROP_ACK.unlink()
        replacement = ["b2" if name == "b" else name for name in ids]
        pilot.wait("verified replacement", lambda: pilot.placement() == (cid, replacement), 22)
        check((state / "b2/b2_state.yaml").stat().st_size > 0, "uncheckpointed repair")
        replica(NODES["b2"], OVERWRITE)
        check(path.read_bytes() == OVERWRITE, "repair changed mounted bytes")
        repair = Counter(f["operation"] for f in pilot.traffic()[cursor:]
                         if f["port"] == NODES["b2"])
        check(repair[10] == 1 and repair[50] >= 2, "expected one real pull and checkpoint retry")
        print("PASS lost repair acknowledgement withheld placement, verified retry reused bytes")
        pilot.stop("mount", "meta", "a", "a2", "b2")
        cursor = pilot.stats("replacement", cursor)

        pilot.service("meta")
        pilot.service("b2")
        path = pilot.service("mount")
        check(path.read_bytes() == OVERWRITE, "replacement-only remount failed")
        replica(NODES["b2"], OVERWRITE)
        print("PASS real repair and restart with replacement as sole surviving copy")
        cursor = pilot.stats("replacement_only_restart", cursor)
        pilot.service("a")
        pilot.wait("original and replacement live", lambda: pilot.live("a") and pilot.live("b2"))
        with path.open("r+b", buffering=0) as f:
            os.fsync(f.fileno())
        for number in range(7):
            with path.with_name(f"empty{number}").open("xb", buffering=0) as f:
                os.fsync(f.fileno())
        expect_errno(lambda: path.with_name("overflow").touch(exist_ok=False), errno.ENOSPC)
        check(path.read_bytes() == OVERWRITE, "file quota changed acknowledged data")
        print("PASS original rejoined, sync with repaired replica, ninth file refused")
        pilot.stop("mount", "a", "b2", "meta")
        pilot.stats("quota", cursor)
        pilot.stats("total", 0)
        link = link_bytes()
        print("LINK", json.dumps(link))
        print("TLS_SESSIONS_BY_PORT", json.dumps(dict(pilot.sessions()), sort_keys=True))
        check(max(link.values()) < 2 << 20, "link budget")
        for side in ("left", "right"):
            check(not (ROOT / ("relay-" + side) / "err").read_bytes(), "relay failure")
        pilot.stop(*pilot.running)
        print("PEAK_RSS_KIB", json.dumps(pilot.peaks, sort_keys=True))
    except BaseException:
        pilot.dump()
        raise
    finally:
        pilot.stop(*pilot.running)


def inside(build, state, scenario):
    check(os.getpid() == 1 and socket.if_nameindex() == [(1, "lo")],
          "must run in private PID and network namespaces")
    os.umask(0o077)
    files = {name: (build / name).read_bytes() for name in SERVICES}
    files["rbac_policy.yaml"] = (HERE.parents[1] / "rbac_policy.yaml").read_bytes()
    files["transport.py"] = (HERE / "transport.py").read_bytes()
    command("mount", "-t", "tmpfs", "-o", "size=128m,mode=0700", "tmpfs", "/tmp")
    ROOT.mkdir()
    for name, content in files.items():
        (ROOT / name).write_bytes(content)
        if name in SERVICES:
            (ROOT / name).chmod(0o700)
            print("BINARY", name, sha(content))
    del files
    certificates()
    scenario(state)


def main(scenario=exercise, entry=__file__):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    parser.add_argument("--inside", type=Path, help=argparse.SUPPRESS)
    args = parser.parse_args()
    if args.inside:
        inside(args.build, args.inside, scenario)
        return
    # The parent owns cleanup. Checkpoints are on disk; ephemeral keys, mounts,
    # test binaries and logs disappear when the private mount namespace exits.
    with tempfile.TemporaryDirectory(prefix="simplidfs-pilot-", dir=Path.home()) as tmp:
        command_line = ["unshare", "-Urnmpf", "--mount-proc", "--kill-child", sys.executable,
                        "-Bu", str(Path(entry).resolve()), str(args.build.resolve()),
                        "--inside", tmp]
        result = subprocess.run(command_line, timeout=200)
        sys.exit(result.returncode)


if __name__ == "__main__":
    main()
