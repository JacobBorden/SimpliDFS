# Private two-host replica pilot

This opt-in Linux profile tests whether a single writer can save a small file
on two independent storage hosts, lose its processes, remount and repair a
missing replica. Start with **synthetic data only**. One metaserver owns the
namespace. If that authority stops, recovery requires its own checkpoints and
a restart. There is no automatic metadata failover, shared writable database
or multiwriter guarantee.

## Run the isolated proof first

Use Linux with Python 3.11+, FUSE 3 and access to `/dev/fuse`, util-linux
`unshare` and `nsenter`, iproute2, OpenSSL with TLS 1.3, and permission to
create an unprivileged user namespace. Build the targets from the same commit.
Use the project's compiler, Boost, gRPC, protobuf, OpenSSL, FUSE and libsodium
development dependencies. Keep gRPC, protobuf, abseil and re2 ABI-compatible.
CMake pins fetched source revisions. It still uses system packages. For a
specific libsodium build pass `-DSODIUM_LIBRARIES=/absolute/path/libsodium.a`
at configure time and record how that archive was built.

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j2 --target metaserver node simpli_fuse_adapter PrivatePilotProfileTests
ctest --test-dir build --output-on-failure -R 'PilotProfile|PrivateStart'
python3 -B tests/private_pilot/run.py build
python3 -B tests/private_pilot/returning.py build
```

Each Python command uses two fresh network namespaces on **one computer**.
A direct virtual Ethernet pair has no default route. The harness creates a
temporary CA, two endpoint identities, a third negative-test identity and a
disposable cluster key. It runs the actual daemons and FUSE adapter. Disk
checkpoints in a temporary directory under the caller's home survive the
individual process kills. The directory is removed at the end. Certificates,
logs and mounts live in a private tmpfs. The harness never takes real
credentials, endpoint names or a pre-existing volume.

The first run checks the following sequence.

1. Only the expected loopback and virtual-link listeners exist. Missing client
   credentials and a client with the wrong identity are refused. A mismatched
   node, reused directory or invalid topology cannot join.
2. Both nodes register. The remote node reuses a single connection for two
   further heartbeats. The harness records actual link bytes in both directions.
3. A FUSE create and `fsync` save 4,101 binary bytes. Independent reads from
   both node services must match. Failed node and metadata publication each
   produce `EIO`. Removing the fault permits a successful retry.
4. A same-length overwrite followed by `fdatasync` is immediately followed by
   forced service loss. Each node must decrypt and return the new bytes after
   restart. The remounted file, metadata content ID and placement must agree.
   An incorrect key, changed topology and missing checkpoint fail startup.
5. The original metaserver is restarted alone. The surviving nodes resume
   registration and heartbeats. A fresh mount reads and syncs the same data.
6. Stop the second node. The first copy stays readable and sync fails. After
   heartbeat expiry, an extra process on the surviving host cannot fill the
   missing slot. An empty replacement on the other host pulls the actual file.
   The test drops its first successful checkpoint reply. Placement only
   changes after the retry. A restart with just this replacement and the
   original authority must serve the exact overwrite through FUSE.
7. Rejoin the original first node, sync against the repaired pair and check the
   quota. A ninth file is refused. The per-file limit is 64 KiB.

The initial file must hash to
`88c0c7fae04f10c50d9fd554d7e2c9b5782f07f17af4778a24453d1d757cc8a6`
and the overwrite to
`ae482b45970fb2fa365e63720af71c83468e35fbba9f03949add064dc88f980e`
with SHA-256. Encrypted checkpoint hashes vary between runs.

## Returning original with a conflicting spare

Run `returning.py` as a separate, disposable test. It writes a 65,536-byte
binary file, syncs both copies and attempts one byte beyond the limit.
The test stops all services and checks that a mismatched registry address
and an oversized saved file are each refused. It restores the original
fixture, restarts the services and verifies the full file independently.

The test holds a completed checkpoint reply in the private relay. The real
remote process is stopped and re-registers at the same endpoint from its
original disk. The relay forwards the old reply before the client timeout.
Sync must report `EIO` because the registration has changed. A fresh sync
must succeed.

An unassigned spare is then given a file of the same length with different
content. After the remote node expires, the test requires one comparison,
two subsequent heartbeats without another download, unchanged placement and
a failed sync. Restarting the spare at its original address allows one new
comparison. The original remote node must then return and restore successful
sync without changing the spare. The two file hashes are
`7daca2095d0438260fa849183dfc67faa459fdf4936e1bc91eec6b281b27e4c2`
and `944044fe482bc4e91085c15c5a923a1b9e02eac98d3bce04997d6dbecd2a5b8d`.

## Read the counters

- `TRAFFIC` records application frames at the left relay. Counts include the
  four-byte prefix and requests sent even when the destination cannot reply.
  Replies and raw data count as frames. Use the `total` line once.
- `IDLE` records virtual-link traffic during two ordinary remote heartbeats.
  `LINK` includes setup, TLS handshakes, TCP overhead, failed operations and
  repair. `TLS_SESSIONS_BY_PORT` counts established relay connections.
  Each direction has a separate counter. The harness rejects a final reading
  of 2 MiB or more in either direction. This check runs after the traffic.
- `PEAK_RSS_KIB` reports each running process's high-water RSS just before
  it is stopped. Peaks need not coincide. Each child has a 512 MiB virtual
  address-space ceiling, 96 open descriptors, 60 CPU seconds, an 8 MiB
  per-file write limit and core dumps disabled. The runner has a 200-second
  outer timeout. These limits apply to the fixture only.
- Link counters cannot predict exact billed quantities. Reconcile each host's
  egress against its own remaining allowance, other jobs and the actual
  destination SKU. Ignore unconstrained projections from a single test.

## Deployment contract for a supervised trial

Stop here unless the two hosts already have a trusted, authenticated,
bidirectional **private** transport, a dedicated isolated loopback namespace
on each host, and approval to use both. Check host CPU, available RAM,
writable space, swap, headroom during other work, destination pricing and
monthly usage first. Reserve a short window with an enforced stop and a byte
budget in each direction. A private object store is a separate recovery path.

The services are loopback-only in this profile. The approved transport must
authenticate both endpoints, pin each peer identity, encrypt traffic, deny
other clients and keep a stream alive across the ten-second heartbeat interval.
Binding to loopback by itself provides no peer authentication. Never share the
namespace with untrusted local processes. The included relay refuses ordinary
host networks and exists only for the disposable test. Do not deploy it as a
daemon, expose a public listener or add network or IAM privileges.

All peers must agree on the exact same profile string. The first slot is on
host A, the second on host B. Optional third and fourth slots are replacements
on A and B respectively. Port assignments must be distinct. The deployment
operator is responsible for matching those labels to physical hosts.

| TCP port | Real listener | Remote side of the private forward |
| --- | --- | --- |
| 50505 | A, metadata | B, loopback 50505 |
| 50101 | A, node `a` | B, loopback 50101 |
| 50102 | B, node `b` | A, loopback 50102 |
| 50103 | A, optional `a2` | B, loopback 50103 |
| 50104 | B, optional `b2` | A, loopback 50104 |

Use dedicated state and working directories. Each metadata or node process
requires its own empty, absolute, owner-only `0700` state directory under
`SIMPLIDFS_VAR_DIR`. On subsequent starts provide the original directory,
role, exact topology and original key. A filesystem lock prevents a second
writer using the same directory. The marker records identity and topology,
never key material. Preserve the original checkpoints and key separately.
Never initialize the pilot in an existing volume or recreate a missing
directory to force a restart.

Run the next commands only inside the prepared private namespaces. Each
line represents a separate foreground process with its own service environment.
Supply `SIMPLIDFS_CLUSTER_KEY` as exactly 64 hexadecimal characters via an
approved secret mechanism to metadata and storage processes only. Never put
the key on a command line, in a script, in Git or in logs. Set the node working
directory to one with an approved `rbac_policy.yaml`. The example assumes
`BIN` points to the verified build and `VIEW` is an empty local mount point.
Launch the mount without the cluster key.

```bash
PROFILE='50505,a:50101,b:50102,a2:50103,b2:50104'
# Host A, in separate environments
"$BIN/metaserver" 50505 --private-pilot "$PROFILE"
"$BIN/node" a 50101 127.0.0.1 50505 --private-pilot "$PROFILE"
# Host B
"$BIN/node" b 50102 127.0.0.1 50505 --private-pilot "$PROFILE"
# Host A, after both registrations and fresh heartbeats
"$BIN/simpli_fuse_adapter" 127.0.0.1 50505 "$VIEW" -f --private-pilot "$PROFILE"
```

Pin commit and executable hashes first. Older binaries can ignore options.
Verify the private state markers and listener addresses before any writes.
Stop on an unexpected bind, identity, route, missing bound, excess resource use
or a failed integrity check. The default invocation retains the original
network settings and replication factor of three. Never omit the flag.

Replay the synthetic sequence above in isolation. After verified loss of `b`
and expiry of its heartbeat, run the following on B in another fresh private
state directory, with the same profile, key and policy.

```bash
"$BIN/node" b2 50104 127.0.0.1 50505 --private-pilot "$PROFILE"
```

Require a new placement, independent decrypted hashes and the
replacement-only remount before reporting repair. Quiesce the writer, sync,
unmount, stop only the pilot processes and retain the isolated volumes and
receipts for inspection. Never point an existing workload at the test mount.

## Durability boundary

A normal write reply alone gives no persistence guarantee. In pilot mode
the file sync request uses operations 51 and 52. The metaserver serializes
with writes and repair for that file. It requires a verified checkpoint
(operation 50) at both registered slots, rechecks the placement, size and
content ID, then publishes metadata. Repair requires a verified source,
an actual pull (10) when empty, independent readback (49), and a successful
checkpoint. A conflicting spare is left untouched and excluded from further
repair attempts for this registration. The hold applies to that node as a
repair target. It is held in memory, and a new registration or a metaserver
restart permits another comparison. A heartbeat alone does not clear it.
Transport failures remain retryable. Stop the trial on a conflict and inspect
the spare offline before deciding how to provision a clean replacement.

Use one writer, ordinary files, stable paths and explicit sync before
stopping. On ambiguous failure, stop writes and inspect both copies. There
is no distributed transaction, automatic rollback of an unsynced overwrite,
proof against simultaneous power loss, key escrow, atomic replacement of
both metadata files, or certification of general POSIX semantics. The
checkpoint test exercises process crashes on one underlying Linux filesystem.
Independent-host recovery must be verified separately.
