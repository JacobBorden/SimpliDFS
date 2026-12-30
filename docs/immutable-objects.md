# Immutable local objects

The original `ChunkStore` CID map lives in one process. To reproduce its
restart boundary, add the three bytes `78 00 7a`, save the returned CID, exit
and call `hasChunk(cid)` on a fresh instance. The first instance has the
three bytes. The new one returns false. Also, `getChunk` returns an empty
vector for both missing and empty chunks. Those in-memory APIs and their
BLAKE3 identities remain unchanged.

Use `ChunkStore::publishVerified(root, sha256, bytes)` and
`ChunkStore::readVerified(root, sha256)` for an explicit disk handoff.
Both methods are thread-safe across cooperating processes on one trusted
local Linux filesystem. They share the SHA-256 implementation used by
`BlockIO::finalize_pipeline`. The filename is the lowercase 64-character
SHA-256 of the exact payload. It is distinct from a CID. A missing or
corrupt object throws. A verified empty object returns an empty vector.
Each object can contain at most 16 MiB (16,777,216 bytes).

## Build and exercise the CLI

Use a C and C++17 toolchain, GNU Make, CMake and Python 3 for the tests.
The object-only build consumes a local source archive. It never downloads a
dependency or selects a system `sodium.h` or `-lsodium`. The full SimpliDFS
build keeps its existing dependency configuration.

Set `SODIUM_WORK` to a private absolute directory outside the repository.
Prepare the archive once on a trusted build machine using a local
[libsodium](https://github.com/jedisct1/libsodium/tree/26ea6b443361a9a95b0b3541114fb67902c2ce20) checkout at `SODIUM_REPO`.
The object build pins the exact 1.0.19 source commit below and its archive
SHA-256. Keep the upstream [ISC license](https://github.com/jedisct1/libsodium/blob/26ea6b443361a9a95b0b3541114fb67902c2ce20/LICENSE)
and copyright notice with distributed copies. Do not substitute another
archive with the same version label.

```sh
archive="$SODIUM_WORK/libsodium-1.0.19.tar"
git -C "$SODIUM_REPO" -c tar.umask=0002 -c core.autocrlf=false archive \
  --format=tar --prefix=libsodium-1.0.19/ 26ea6b443361a9a95b0b3541114fb67902c2ce20 > "$archive"
printf '%s  %s\n' 3f1b5f289699c414ca6c2765686d970f0fce6a9f3840f2d1a8beef9b2bfedf76 "$archive" | sha256sum --check -
```

Keep that tar outside the repository and pass its absolute path on the
offline machine. Use a fresh, private build directory. Configure checks
the digest before generating the project. CMake checks the local archive
again immediately before extraction. Headers and the static library come
from the same private build of those sources.

```sh
cmake -S . -B build-objects -DSIMPLIDFS_OBJECT_ONLY=ON \
  -DSIMPLIDFS_SODIUM_ARCHIVE="$archive" -DCMAKE_BUILD_TYPE=Release
cmake --build build-objects --parallel 2
ctest --test-dir build-objects -R '^ImmutableObject' --output-on-failure
root=$(mktemp -d)
key=$(printf 'test' | sha256sum | cut -d' ' -f1)
printf 'test' | build-objects/simplidfs-object put "$root" "$key"
build-objects/simplidfs-object get "$root" "$key"
```

The production CLI accepts `put ROOT SHA256` on raw stdin, `get ROOT SHA256`
on raw stdout, `verify ROOT SHA256` (exits 0 when present and valid with no
stdout, 1 when missing or corrupt), and `prune-pending ROOT MIN_AGE_SECONDS`
(removes stale regular `.pending-*` staging files at least `MIN_AGE_SECONDS`
old while ignoring committed digest entries and symlinks, printing the removed
count to stdout). Successful puts produce no output.
The CLI checks every byte before starting get output. Exit 0 means
success, 1 means an operation failed and 2 signals incorrect usage.
Discard output from unsuccessful processes, including failures in the
output pipe. Diagnostics go to stderr.

## Publication and recovery

1. Provision a private directory (mode 0700) with stable, trusted ancestors
   and persistent backing before the first put. The effective user must own
   it. Group and other write permissions are rejected. Keep all writers on
   the same implementation. Files use owner-read permissions. Use volume
   encryption for sensitive data.
2. A writer checks the supplied digest, writes an exclusive sibling, syncs
   and closes it, and verifies its stored bytes. A hard link publishes the
   SHA-256 name in one create-if-absent operation. The writer removes the
   sibling and syncs the directory before returning success. A retry checks
   and syncs the existing file and directory without writing another copy.
   A conflicting file stays untouched and causes an error.
3. Only after all puts succeed should the application commit an authenticated
   manifest with a single writer or a generation precondition. A reader
   verifies that manifest, fetches each named object by digest and applies
   the changes in its own transaction. A digest checks integrity. The
   application must authenticate the author and prevent replay.
4. A failed directory sync or a lost acknowledgment can leave a complete
   object visible. Retry the identical put before advancing the manifest.
   A killed process can leave an unreferenced `.pending-*` sibling.
   Ignore those names. Reclaim them only while writers are quiescent.
   Quarantine any corrupt digest entry offline and restore it from verified
   backing storage. The in-memory garbage collector never visits this directory.

## Limits of the guarantee

Use local storage that supports atomic hard links and reliable file and
directory `fsync`. The helper propagates unsupported sync and link errors.
A mounted distributed filesystem requires separate qualification. This
path makes no claims about FUSE, cross-host locking, Raft, replication,
physical power loss or persistence after loss of an ephemeral container.
A remote publisher needs its own durable store and conditional commit.
Keep the mutable database local to its owner.

The Linux CTest suite uses fresh processes, concurrent writers, binary and
empty payloads, boundary sizes and temporary directories. A second binary
links test-only system-call wrappers to force short writes, I/O and sync
errors, and process death on either side of publication. The production
binary has no fault switch.

The dependency test also supplies placeholder system headers and a library. Both a missing tar and a wrong SHA-256 must stop at configure time.
