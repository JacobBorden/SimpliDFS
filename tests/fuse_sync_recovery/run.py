"""Exercise mounted read failover after losing the primary and restarting.

By default require successful fsync and exact recovery. Use --checkpoint
to test periodic saves or --expect-unsupported to test explicit sync errors.
"""

import argparse
import errno
import hashlib
import os
from pathlib import Path
import secrets
import shutil
import socket
import subprocess
import sys
import time

ROOT = Path("/tmp/recovery")
META = ROOT / "meta/var"
PORT = 50505
NODES = {f"node{i}": 50100 + i for i in range(1, 4)}
SEED = b"old\x00|%\nvalue\xff"
WRITE = b"new\x00|%\nvalue\xfe"


class Cluster:
    def __init__(self):
        self.children = {}
        self.key = secrets.token_hex(32)

    def wait(self, label, ready, seconds=15):
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            for name, child in self.children.items():
                if child.poll() is not None:
                    raise RuntimeError(f"{name} exited with {child.returncode} during {label}")
            try:
                result = ready()
                if result:
                    return result
            except FileNotFoundError:
                pass  # The first checkpoint may not exist yet.
            time.sleep(0.05)
        raise TimeoutError(label)

    def launch(self, name, binary, *args):
        directory = ROOT / name
        directory.mkdir(exist_ok=True)
        shutil.copy(ROOT / "rbac_policy.yaml", directory)
        env = dict(PATH="/usr/bin:/bin", HOME=str(directory),
                   SIMPLIDFS_VAR_DIR=str(directory / "var"),
                   SIMPLIDFS_CLUSTER_KEY=self.key)
        log = directory / "console"
        with log.open("wb") as output:
            self.children[name] = subprocess.Popen(
                [ROOT / binary, *map(str, args)], cwd=directory, env=env,
                stdout=output, stderr=subprocess.STDOUT)
        return log

    def start(self, missing=None):
        log = self.launch("meta", "metaserver", PORT)
        self.wait("listen", lambda: b"Entering while(true) accept loop." in log.read_bytes())
        for name, port in NODES.items():
            if name != missing:
                log = self.launch(name, "node", name, port, "127.0.0.1", PORT)
                self.wait(name, lambda: b"attempting to register" in log.read_bytes())

        if not missing:
            def registered():
                rows = (META / "node_registry.dat").read_text().splitlines()
                entries = [row.split("|") for row in rows]
                return {r[0] for r in entries if len(r) == 5 and r[4] == "1"
                        and r[0] in NODES and r[1].endswith(f":{NODES[r[0]]}")} == NODES.keys()

            self.wait("three live registrations", registered)

        mount = ROOT / ("after" if missing else "before")
        mount.mkdir()
        self.launch("adapter", "simpli_fuse_adapter", "127.0.0.1", PORT, mount, "-f")
        self.wait("mount", mount.is_mount)
        return mount / "probe"

    def stop(self, *names):
        for name in names:
            self.children[name].kill()
        for name in names:
            self.children[name].wait(timeout=5)
            del self.children[name]


def snapshots():
    row = (META / "file_metadata.dat").read_text().strip().split("|")
    if len(row) != 5 or row[0] != "probe" or not row[1] or row[3] != str(len(SEED)):
        return None
    order = row[4].split(",")
    if sorted(order) != sorted(NODES):
        return None
    states = [(ROOT / name / "var" / f"{name}_state.yaml").read_bytes() for name in order]
    if all(b"probe:" in state for state in states):
        return order, row[1], states


def expect_unavailable(path, flags):
    try:
        fd = os.open(path, flags)
    except OSError as exc:
        if exc.errno not in (errno.EIO, errno.EHOSTUNREACH):
            raise
        print(f"PASS open flags={flags} refused with {errno.errorcode[exc.errno]}")
    else:
        os.close(fd)
        raise RuntimeError(f"unexpected open with flags={flags}")


def check_rejected_names(path):
    for name in ("a|b", "a\rb", "a\nb"):
        target = path.with_name(name)
        for operation in ("create", "rename"):
            try:
                if operation == "create":
                    target.touch(exist_ok=False)
                else:
                    path.rename(target)
            except OSError as exc:
                if exc.errno != errno.EINVAL:
                    raise
            else:
                raise RuntimeError(f"{operation} accepted unrepresentable name {name!r}")
            if target.exists() or path.read_bytes() != SEED:
                raise RuntimeError(f"rejected name {name!r} changed the namespace")
    print("PASS create and rename returned EINVAL and preserved the seed")


def expect_sync_unsupported(fd):
    # A missing callback can make the kernel silently accept later requests.
    for sync in (os.fsync, os.fdatasync, os.fsync, os.fdatasync):
        try:
            sync(fd)
        except OSError as exc:
            if exc.errno != errno.EOPNOTSUPP:
                raise
            print(f"PASS {sync.__name__} returned EOPNOTSUPP")
        else:
            raise RuntimeError(f"{sync.__name__} falsely reported success")


def exercise(checkpoint, expect_unsupported):
    cluster = Cluster()
    try:
        path = cluster.start()
        if path.write_bytes(SEED) != len(SEED) or path.read_bytes() != SEED:
            raise RuntimeError("seed readback failed")
        if checkpoint:
            check_rejected_names(path)
        order, cid, states = cluster.wait("seed checkpoints", snapshots, 45)
        primary = order[0]
        print(f"Seed persisted on {order}, primary={primary}")
        with path.open("r+b", buffering=0) as file:
            if file.write(WRITE) != len(WRITE):
                raise RuntimeError("short write")
            if expect_unsupported:
                expect_sync_unsupported(file.fileno())
            elif not checkpoint:
                os.fsync(file.fileno())
                print("fsync returned success")
            finished = time.monotonic()

        if checkpoint:
            def updated():
                new = snapshots()
                return (new and new[0] == order and new[1] != cid
                        and all(a != b for a, b in zip(states, new[2])))

            cluster.wait("updated checkpoints", updated, 45)
        cluster.stop(primary, "meta", *order[1:], "adapter")
        print(f"Stopped primary and cluster {time.monotonic() - finished:.3f}s after final operation")
        saved = snapshots()
        if not saved or saved[0] != order:
            raise RuntimeError("missing or inconsistent replica list after process loss")
        print("Checkpoint CID changed:", saved[1] != cid)
        print("Updated node checkpoints:", sum(a != b for a, b in zip(states, saved[2])))
        print("Overwrite", len(WRITE), hashlib.sha256(WRITE).hexdigest())
        path = cluster.start(missing=primary)
        expect_unavailable(path, os.O_RDWR)
        expect_unavailable(path, os.O_WRONLY)
        with path.open("rb", buffering=0) as file:
            actual = file.read(len(WRITE) + 1)
            eof = file.read(1)
        print("Recovered", len(actual), hashlib.sha256(actual).hexdigest())
        if expect_unsupported and actual == SEED and not eof:
            print("Recovered prior checkpoint after refused sync. Overwrite lost.")
        elif actual != WRITE or eof:
            raise RuntimeError("stale seed returned" if actual == SEED else "incorrect bytes or EOF")
        else:
            print("PASS exact overwrite and EOF with primary absent")
        # A new open must skip two failed endpoints. The last live node
        # remains a read candidate only.
        cluster.stop(order[1])
        expect_unavailable(path, os.O_WRONLY)
        if path.read_bytes() != actual:
            raise RuntimeError("last replica readback failed")
        print("PASS read-only reopen with just the last replica")
        cluster.stop(order[2])
        expect_unavailable(path, os.O_RDONLY)
    finally:
        cluster.stop(*cluster.children)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument("--checkpoint", action="store_true",
                       help="skip sync and wait for periodic saves before the crash")
    modes.add_argument("--expect-unsupported", action="store_true",
                       help="require sync refusal and report which version survives")
    args = parser.parse_args()
    # Namespace exit releases both FUSE mounts and the private /tmp, even if
    # a FUSE operation hangs. No test data or adapter logs go to the host.
    script = """
        set -euo pipefail
        ip link set lo up
        mount -t tmpfs -o size=128m tmpfs /tmp
        mkdir /tmp/recovery
        cp node metaserver simpli_fuse_adapter /tmp/recovery/
        cat <&"$1" > /tmp/recovery/rbac_policy.yaml
        shift
        cd /tmp/recovery
        exec python3 -u - "$@"
    """
    source = Path(__file__).resolve()
    with source.open() as program, (source.parents[2] / "rbac_policy.yaml").open() as policy:
        command = ["unshare", "-Urnmpf", "--mount-proc", "--kill-child",
                   "bash", "-c", script, "recovery", str(policy.fileno())]
        if args.checkpoint:
            command.append("--checkpoint")
        if args.expect_unsupported:
            command.append("--expect-unsupported")
        result = subprocess.run(command, cwd=args.build, stdin=program,
                                pass_fds=(policy.fileno(),), timeout=130)
        sys.exit(result.returncode)


if __name__ == "__main__":
    if sys.argv[0] == "-":
        if os.getpid() != 1 or socket.if_nameindex() != [(1, "lo")]:
            raise RuntimeError("expected a private PID and loopback namespace")
        exercise("--checkpoint" in sys.argv, "--expect-unsupported" in sys.argv)
    else:
        main()
