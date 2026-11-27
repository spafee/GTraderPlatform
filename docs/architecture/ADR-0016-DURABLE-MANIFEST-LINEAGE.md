# ADR-0016: Persist the predecessor binding of additive source generations

Status: Proposed offline format and recovery contract.

## Requirement

ADR-0015 checks a caller-supplied predecessor at publication and recovery, but its GTM2 successor bytes do not identify that predecessor. Two distinct generation-1 files with the same source set can both satisfy the subset checks after restart, so a later generation may be paired with a different lineage from the one used when it was published.

## Decision

Keep generation 1 in the existing GTM2 frame. Publish later additive generations as GTM3: the versioned, length and CRC protected header adds the predecessor generation, manifest device, inode and frame CRC before the sorted stream/WAL entries. The successor frame remains immutable and synced with its parent directory. `recover()` decodes GTM2 and GTM3 for inspection, but a generation above 1 is unusable by `matches()` until `recover_next()` verifies its encoded predecessor against the caller-supplied, still valid predecessor file. The in-memory lineage list continues to recheck every ancestor pathname and frame checksum when a later manifest is used. A legacy unbound GTM2 generation above 1 may decode for inspection but cannot satisfy this recovery gate.

This is local file lineage, not a cryptographic signature or venue source authority. A CRC collision or a hostile writer with control of the files is outside this format's guarantee. A complete GTM3 frame whose publication acknowledgment was lost can be reconciled by reading the frame and validating its exact predecessor and all current WAL identities. Source retirement, consumer barriers, cross-source atomic cuts and cross-host fencing remain separate work.

## Verification

Publish two distinct generation-1 manifests over the same source set. A generation-2 manifest bound to one must reject `recover_next()` with the other after restart; the intended predecessor and a generation-3 chain still recover. Inject EIO at the successor file `fsync`: publication returns no acknowledgment, a surviving complete GTM3 remains inspection-only through direct `recover()`, and `recover_next()` with the exact predecessor restores usability after process restart. The same pathname cannot be blindly republished. This models the surviving-frame branch of an uncertain sync; a real power loss may instead lose the frame. Run the full macOS Debug/Release CTest suite and exact-head Ubuntu/macOS CI.
