#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Verify a returning remote node when the only spare contains different bytes."""
import errno
import json
import os
import subprocess
import sys
import time

from run import (META, NODES, ROOT, Pilot, check, expect_errno, frame, limit, link_bytes,
                 main, replica, request)
from transport import HELD, HOLD, RELEASED

LIMIT = bytes(range(256)) * 256
PRIOR = b"Z" * len(LIMIT)  # Same length as the source, different content.


def reject_inconsistent_state(pilot):
    # The services are stopped. Restore the exact original after each failed start.
    for file, old, new, expected in [
            (pilot.registry, b"127.0.0.1:50102", b"127.0.0.1:50104", b"registry differs"),
            (pilot.files, b"|65536|", b"|65537|", b"invalid private pilot replica placement")]:
        prior = file.read_bytes()
        check(prior.count(old) == 1, "expected one fixture field")
        try:
            file.write_bytes(prior.replace(old, new))
            pilot.reject_startup("meta", expected, key=pilot.key)
        finally:
            file.write_bytes(prior)
    print("PASS conflicting restored registry and oversized metadata refused")


def original_pair(pilot):
    for name in ("meta", "a", "b"):
        pilot.service(name)
    path = pilot.service("mount")
    pilot.wait("both original nodes live", lambda: pilot.live("a") and pilot.live("b"))
    return path


def old_registration_reply(pilot, path):
    # Hold the completed remote checkpoint response, restart its node at the
    # same endpoint, then deliver the old response before the client timeout.
    # A separate process keeps the test runner single-threaded while it starts
    # the new service with resource limits in preexec_fn.
    action = """
import errno, os, sys
try:
    os.fsync(int(sys.argv[1]))
except OSError as exc:
    if exc.errno == errno.EIO:
        sys.exit(0)
    raise
sys.exit(1)
"""
    with path.open("r+b", buffering=0) as f:
        def registrations():
            return (ROOT / "meta/out").read_text(errors="replace").count("Node b registered from ")

        previous = registrations()
        HOLD.touch()
        start = time.monotonic()
        with subprocess.Popen([sys.executable, "-IBc", action, str(f.fileno())],
                              pass_fds=(f.fileno(),), env={"PATH": "/usr/bin:/bin"},
                              preexec_fn=limit) as sync:
            try:
                pilot.wait("completed remote checkpoint", HELD.exists, 3)
                pilot.stop("b")
                pilot.service("b")
                pilot.wait("fresh registration at same address",
                           lambda: registrations() > previous, 3)
            finally:
                HOLD.unlink(missing_ok=True)
            pilot.wait("release old acknowledgement", RELEASED.exists, 2)
            check(sync.wait(timeout=5) == 0, "accepted an earlier registration's checkpoint")
            check(time.monotonic() - start < 4.5, "ambiguous sync timeout")
        os.fsync(f.fileno())
    print("PASS old checkpoint reply refused after same-address rejoin, fresh sync OK")


def exercise_return(state):
    pilot = Pilot(state)
    try:
        pilot.net()
        path = original_pair(pilot)
        pilot.topology()
        reply = request(META, frame(51, path="/absent")).split(b"|")
        check(int(reply[5]) == errno.ENOENT, "missing file sync accepted")
        with path.open("xb", buffering=0) as f:
            check(f.write(LIMIT) == len(LIMIT), "short write")
            os.fsync(f.fileno())
        placement = pilot.placement(len(LIMIT))
        cid, ids = placement
        check(cid and sorted(ids) == ["a", "b"], "unexpected placement")
        for name in ids:
            replica(NODES[name], LIMIT)
        check(path.read_bytes() == LIMIT, "mounted boundary read")
        with path.open("r+b", buffering=0) as f:
            expect_errno(lambda: os.pwrite(f.fileno(), b"x", len(LIMIT)), errno.EFBIG)
            os.fsync(f.fileno())
        print("PASS 64 KiB per replica and one byte beyond refused")

        pilot.stop("mount", "b", "a", "meta")
        reject_inconsistent_state(pilot)
        path = original_pair(pilot)
        check(path.read_bytes() == LIMIT, "boundary remount")
        for name in ids:
            replica(NODES[name], LIMIT)
        print("PASS 64 KiB exact remount and independent hashes")
        old_registration_reply(pilot, path)
        cursor = pilot.stats("boundary", 0)

        # Occupy the candidate while both original slots are still healthy.
        spare = NODES["b2"]
        pilot.service("b2")
        pilot.wait("spare live", lambda: pilot.live("b2"))
        check(request(spare, frame(1)) == b"File probe created successfully.", "create on spare")
        check(request(spare, frame(1, content=PRIOR.decode())) == b"File probe written successfully.",
              "write on spare")
        replica(spare, PRIOR)
        # The first repair can run before the registry update becomes visible.
        offset = len(pilot.traffic())
        pilot.stop("b")
        pilot.wait("offline original", lambda: not pilot.live("b"), 46)

        def probes():
            return [e["operation"] for e in pilot.traffic()[offset:] if e["port"] == spare
                    and e["operation"] is not None]

        pilot.wait("first conflict read", lambda: 49 in probes(), 14)
        after_conflict = len(pilot.traffic())
        # Only b2 is alive on the remote side. Two healthy heartbeats span
        # at least two more sweeps without depending on the registry flusher.
        pilot.wait("heartbeats after conflict", lambda: sum(
            e["operation"] == 8 for e in pilot.traffic()[after_conflict:]) >= 2, 26)
        check(probes() == [49], "repeated a conflicting download or requested a transfer")
        check(pilot.live("b2"), "a data conflict was treated as a liveness failure")
        check(pilot.placement(len(LIMIT)) == placement, "divergent spare published")
        replica(spare, PRIOR)
        print("PASS one read of conflicting spare, healthy heartbeats and no further transfer")
        with path.open("r+b", buffering=0) as f:
            expect_errno(lambda: os.fsync(f.fileno()), errno.EIO)

        # Restart the same spare from its periodic checkpoint. A new registration
        # must allow one fresh comparison, even though the address is identical.
        pilot.wait("spare checkpoint", lambda: (state / "b2/b2_state.yaml").stat().st_size > 0)
        pilot.stop("b2")
        offset = len(pilot.traffic())
        pilot.service("b2")
        pilot.wait("compare after re-registration", lambda: 49 in probes(), 14)
        check(probes() == [49], "unexpected transfer after re-registration")
        replica(spare, PRIOR)
        check(pilot.placement(len(LIMIT)) == placement, "conflicting spare promoted on return")
        print("PASS new registration rechecked the spare and preserved its different bytes")
        pilot.service("b")
        pilot.wait("original returned", lambda: pilot.live("b"))
        with path.open("r+b", buffering=0) as f:
            os.fsync(f.fileno())
        check(pilot.placement(len(LIMIT)) == placement, "original placement changed")
        check(path.read_bytes() == LIMIT, "return read")
        replica(NODES["b"], LIMIT)
        replica(spare, PRIOR)
        print("PASS original node returned, original placement sync and full file verified")
        pilot.stop("mount", "b2", "b", "a", "meta")
        pilot.stats("return", cursor)
        pilot.stats("total", 0)
        link = link_bytes()
        print("LINK", json.dumps(link))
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


if __name__ == "__main__":
    main(exercise_return, __file__)
