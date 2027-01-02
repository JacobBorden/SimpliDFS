# SPDX-License-Identifier: MIT
"""Test-only mutually authenticated forwards inside two isolated networks."""

import asyncio
from contextlib import suppress
import json
import os
from pathlib import Path
import socket
import ssl
import struct
import subprocess
import sys

LOOPBACK = "127.0.0.1"
LINK = {"left": "10.244.17.1", "right": "10.244.17.2"}
PORTS = {"left": (50505, 50101, 50103), "right": (50102, 50104)}
CERTS = Path("/tmp/test-certs")
MAX_FRAME = 256 * 1024
DROP_ACK = Path("/tmp/withhold-replacement-ack")
DROPPED = Path("/tmp/replacement-ack-withheld")
HOLD = Path("/tmp/hold-original-reply")
HELD = Path("/tmp/original-reply-held")
RELEASED = Path("/tmp/original-reply-forwarded")


def certificates():
    """Use an ephemeral CA. Only the isolated test sees these private files."""
    CERTS.mkdir(mode=0o700)

    def openssl(*args):
        subprocess.run(["openssl", *args], cwd=CERTS, stdin=subprocess.DEVNULL,
                       stderr=subprocess.PIPE, check=True, timeout=10)

    common = ["-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:prime256v1", "-nodes"]
    openssl("req", "-x509", "-new", *common, "-days", "1", "-subj", "/CN=Pilot test CA",
            "-addext", "basicConstraints=critical,CA:TRUE", "-out", "ca.pem", "-keyout", "ca.key")
    for index, name in enumerate(["left", "right", "other"], 1):
        openssl("req", "-new", *common, "-subj", f"/CN={name}.test",
                "-keyout", name + ".key", "-out", "request.csr")
        (CERTS / "ext").write_text(f"subjectAltName=DNS:{name}.test\n"
                                   "extendedKeyUsage=clientAuth,serverAuth\n"
                                   "basicConstraints=critical,CA:FALSE\n")
        openssl("x509", "-req", "-in", "request.csr", "-days", "1", "-extfile", "ext",
                "-CA", "ca.pem", "-CAkey", "ca.key", "-set_serial", str(index),
                "-out", name + ".pem")


def context(name, server=False):
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER if server else ssl.PROTOCOL_TLS_CLIENT)
    ctx.minimum_version = ssl.TLSVersion.TLSv1_3
    ctx.load_verify_locations(cafile=str(CERTS / "ca.pem"))
    ctx.verify_mode = ssl.CERT_REQUIRED
    if name:
        ctx.load_cert_chain(CERTS / (name + ".pem"), CERTS / (name + ".key"))
    return ctx


async def relay(side):
    if {n for _, n in socket.if_nameindex()} != {"lo", "sim-" + side}:
        raise RuntimeError("requires the isolated test network")
    other = "right" if side == "left" else "left"
    incoming, outgoing = context(side, True), context(side)
    connections = asyncio.Semaphore(12)

    async def pipe(src, dst, toward, request, port):
        while True:
            header = await src.readexactly(4)
            length, = struct.unpack("!I", header)
            if length > MAX_FRAME:
                raise ValueError("oversized frame")
            body = await src.readexactly(length)
            # Fault injection only in the relay. The replacement must actually
            # finish its checkpoint before its acknowledgement can be lost.
            if (side == "right" and not request and port == PORTS["right"][-1] and
                    body == b"Checkpointed." and DROP_ACK.exists()):
                DROPPED.touch()
                return
            held = (side == "left" and not request and port == PORTS["right"][0]
                    and body == b"Checkpointed." and HOLD.exists())
            if held:
                HELD.touch()
                while HOLD.exists():
                    await asyncio.sleep(.01)
            dst.write(header + body)
            await dst.drain()
            if held:
                RELEASED.touch()
            if side == "left":  # Count each crossing once, including its length prefix.
                op = None
                if request:
                    op = int(body.removeprefix(b"escaped1|").split(b"|", 1)[0])
                print(json.dumps(dict(toward=toward, bytes=length + 4,
                                      operation=op, port=port)), flush=True)

    async def handle(reader, writer, port, inbound):
        target = None
        tasks = []
        try:
            # The single-authority heartbeat stream is intentionally reused.
            deadline = 180 if port == PORTS["left"][0] else 12
            async with connections, asyncio.timeout(deadline):
                if inbound:
                    if writer.get_extra_info("peercert").get("subjectAltName") != (
                            ("DNS", f"{other}.test"),):
                        return
                    remote, target = await asyncio.open_connection(LOOPBACK, port)
                else:
                    remote, target = await asyncio.open_connection(
                        LINK[other], port, ssl=outgoing, server_hostname=f"{other}.test",
                        ssl_handshake_timeout=3)
                if side == "left":
                    print(json.dumps(dict(session=port)), flush=True)
                to = side if inbound else other
                out = other if inbound else side
                tasks = [asyncio.create_task(pipe(reader, target, to, True, port)),
                         asyncio.create_task(pipe(remote, writer, out, False, port))]
                await asyncio.wait(tasks, return_when=asyncio.FIRST_COMPLETED)
        except (TimeoutError, OSError):
            # The test deliberately stops individual services.
            pass
        finally:
            for task in tasks:
                task.cancel()
            for result in await asyncio.gather(*tasks, return_exceptions=True):
                if isinstance(result, Exception) and not isinstance(
                        result, (asyncio.IncompleteReadError, OSError)):
                    print(f"unexpected relay error: {result}", file=sys.stderr, flush=True)
            for stream in (writer, target):
                if stream:
                    stream.close()
                    with suppress(OSError, TimeoutError):
                        await asyncio.wait_for(stream.wait_closed(), 2)

    servers = []
    for owner, ports in PORTS.items():
        for port in ports:
            inbound = owner == side
            host = LINK[side] if inbound else LOOPBACK
            servers.append(await asyncio.start_server(
                lambda r, w, p=port, i=inbound: handle(r, w, p, i),
                host, port, ssl=incoming if inbound else None, backlog=12,
                ssl_handshake_timeout=3 if inbound else None))
    print(json.dumps({"ready": side}), flush=True)
    await asyncio.gather(*(server.serve_forever() for server in servers))


if __name__ == "__main__":
    os.umask(0o077)
    asyncio.run(relay(sys.argv[1]))
