# GRO2 Prefix Checkpoint Implementation Plan

> **历史记录，停止执行。** GRO1、GRO2 外发和专属验收已退役。下列步骤、命令及未勾选事项仅供追溯。参见[当前架构](../../architecture/CURRENT.md)和[交接 #337](https://github.com/spafee/GTraderPlatform/issues/337)。

> **For agentic workers:** Use superpowers:executing-plans for the steps below.

**Goal** Capture and durably persist local evidence for an exact, retained GRO2 prefix.

**Design** A G2P1 sidecar records the source device, inode, positive frame-aligned byte cut, and SHA-256 of the prefix. A successful publication returns a receipt with the sidecar path and file identity. Reopening requires the independently retained receipt. GRO2 still validates its complete live byte image when the checkpoint is verified. Later contiguous appends can extend the same file.

**Constraints** Call on the journal worker or offline recovery path, with the existing WAL owner serialized. Reject calls in an owner I/O guard. Preserve original WAL bytes, acknowledgement and Claim gates. A checkpoint verifies a local byte cut. Routing and archival authority require their own witnesses.

## Capture and publication

- [x] Add a recovery case in `tests/gro2_wal_v1_test.cpp`. Publish a nonempty checkpoint, reject an existing path and guarded calls, append beyond the cut, reopen both files, then verify the retained receipt.
- [x] Add the prefix and receipt values, `publish_gro2_prefix_checkpoint_v1` and `verify_gro2_prefix_checkpoint_v1` to the GRO2 WAL interface. Encode a fixed 64-byte G2P1 frame using big-endian integers. Reuse the Runtime SHA-256 and exact I/O primitives.
- [x] Compare the source before and after syncing. Create the sidecar exclusively, lock it, sync its contents and parent directory, and recheck source and sidecar before returning a receipt.
- [x] Verify corruption under the original source inode, source replacement with equivalent bytes, sidecar replacement, short sidecar framing, and a pure source fsync failure. Confirm the test uses real WALs and no historical bytes are rewritten by checkpoint publication itself.

## Acceptance

- [x] Run Debug and Release tests, product route regressions, and the exact hosted CI matrix. Validate this change in combination with the Host process-crash and wrong-session convergence paths. Exact head `f67578e3bfcb71844a347464e149437d78e2ddce` passed local Debug/Release platform CTest (196 each), focused product-route/WAL regressions, and the installed Runtime combination with Host PR #265 (8 targeted cases; twelve isolated repetitions of previous and joint trees after an initial overlapping-run timeout). Push and PR Ubuntu 24.04/macOS 15 Debug/Release matrices each passed 4/4; each job passed platform 196/196, Runtime 24/24, installed consumer 7/7 and nine GRC2 sampler tests. Linux owner traces detected injected storage access. See [PR #267](https://github.com/spafee/GTraderPlatform/pull/267), [push CI](https://github.com/spafee/GTraderPlatform/actions/runs/47669488675) and [PR CI](https://github.com/spafee/GTraderPlatform/actions/runs/47669497562). Physical power-loss and segmented-storage equivalence remain separate acceptance.

## Follow-up for segmented storage

The checkpoint proves one local prefix, including changes that survive CRC and
canonical frame validation. Verification continues to read all current GRO2
bytes. Keeping a hash beside mutable segments does not by itself provide
equivalence to reading old history on each Claim. A bounded active segment
with an immutable sealed prefix would need a durable, authorized segment
manifest and an integrity mechanism that preserves the original fail-closed
behavior on old data and I/O failures. Validate interrupted segment sealing,
reopening and retained history against the current exact comparison before
changing the Claim gate.

Publication assumes the source name and the sidecar directory path already
exist durably and their ancestor directories stay stable. It syncs the
source file, the sidecar and the sidecar's immediate directory. File and
directory sync use the platform's local filesystem contract. The current
tests inject source sync failure and short sidecar writes, and exercise
normal sidecar and directory sync. Verification reads current bytes and does
not sync any file. The subprocess test receives an independently held receipt
value from its parent. Storage and delivery of trusted receipts are caller
responsibilities. Physical power loss and injected sidecar or directory sync
failures require separate evidence.

The existing runtime SHA-256 backend is required for publication and
verification. On macOS, inputs beyond CommonCrypto's one-shot length
stream through one SHA-256 context. The caller still needs the full live
WAL byte image. The receipt checks local device and inode plus the exact
contents. Inode numbers can be reused after removal. Verifying copied
history independently requires archive authority.
