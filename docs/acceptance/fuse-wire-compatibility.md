# FUSE binary RPC wire compatibility

The binary framing change first appears in
[efd60a988f1eb4c3ae31f21215b09cbe907b0553](https://github.com/JacobBorden/SimpliDFS/commit/efd60a988f1eb4c3ae31f21215b09cbe907b0553).
The previous decoder tested here is
[778bf6c2184501f9aa954e801f265ba1133af294](https://github.com/JacobBorden/SimpliDFS/commit/778bf6c2184501f9aa954e801f265ba1133af294).
The draft PR targets development at `02aaa408e77b98a252d26e33c5f2973f87b47c25`.

| Traffic | Wire behavior | Compatibility evidence |
| --- | --- | --- |
| Legacy-representable messages | Numeric type followed by pipe-delimited fields. Literal percent sequences and LF in nonfinal string fields stay byte-for-byte intact. | Both decoder versions pass the same decode and re-encode fixture. |
| NUL or pipe in a string field, or LF in the final field | The first token is `escaped1`. String fields use `%00`, `%7C`, `%0A` and `%25` for NUL, pipe, LF and percent. | The new codec matches the three fixed wire fixtures and decodes their exact bytes. The previous decoder rejects the `escaped1` type token. |
| Raw node read reply containing NUL | The existing four-byte network-order length counts the entire payload from an updated node. The previous node sent only the bytes preceding the first NUL because its send path used `strlen`. | Source comparison and the existing same-version loopback and disposable mounted results at `efd60a9` cover this path. Live mixed-version reads are unqualified. |

The protocol has no version negotiation for `escaped1`. Use a uniform peer
version for binary FUSE traffic across the adapter, metaserver and storage
nodes. An older sender may lose bytes before an updated receiver sees the
request or reply. Older receivers reject escaped requests at decode, so
legacy-compatible traffic passing between two builds cannot establish
mixed-version binary readiness. The codec tests cover representation only.
Acknowledgement, durability, restart recovery and the disposable three-node
acceptance gate remain open.

## Validation

The acceptance criterion is exact encoded bytes, exact decoded fields,
legacy fixture parity and a rejection from the immediate previous decoder.
Build and run the repository message test translation unit under C++17 and
C++20 with Clang 20.1.5 and GoogleTest 1.15.2. The C++20 run adds
AddressSanitizer and UndefinedBehaviorSanitizer. Compile the same unit
against the previous header using `git show` and run the legacy fixture and
the escaped-format negative control. The legacy fixture must pass and the
escaped-format control must exit 1 with an invalid message type for `escaped1`.

The branch's prior mounted and full CTest results apply to the framing
implementation revision linked above. This compatibility slice exercises
the codec without starting services or mounting FUSE.

## Metaserver replica reads

The metaserver sends the appended `ReadReplica` request type to a storage
node. Existing message numbers and the FUSE-facing request are unchanged.
The first length-prefixed frame is a status. Only `OK` permits a second
frame, which contains the entire file as raw bytes. A zero-length data
frame is a successful empty read. The metaserver applies offset and length
after receiving the file. File contents can equal any status or error text.

A missing file (`ENOENT`), storage or integrity failure (`EIO`), denial
(`Access denied`), unexpected status or incomplete frame causes a retry on
the next replica. If all attempted replicas fail, the read returns `EIO`.
Metadata lookup and empty replica list errors retain their existing codes.

Only the previous node's exact `Unknown request type.` reply triggers a
new connection using legacy `ReadFile`. The legacy reply has no status.
The metaserver retries elsewhere on exactly `Error: File not found.` or
`Access denied`, even if those are the intended bytes. Use updated nodes
for unambiguous reads of these files and newly created empty files.
Older clients can still use raw `ReadFile` replies.
This protocol does not certify replica freshness, sync or restart recovery.

## Replica pulls and healing

A destination handling `ReceiveFileCommand` checks write access and
forwards the caller's UID with `ReadReplica`. The background verifier uses
the same pull path with the node's service UID. Both require a complete
`OK` status and data frame before replacing an existing file. An empty
frame replaces all previous bytes. A legacy peer without status support
cannot supply a repair. Upgrade sources before relying on repair.

A successful pull retains the `Receive command processed.` response.
Local policy denial returns `Access denied`. Other failures, including an
absent destination, return `EIO`. Healing continues to the next peer on
failure. This preserves the existing requirement to create a destination
before writing. The separate source push still uses offset writes. The
metaserver does not require a successful pull to acknowledge a primary
write. Neither command proves freshness, durable replication or recovery.
