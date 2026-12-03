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
