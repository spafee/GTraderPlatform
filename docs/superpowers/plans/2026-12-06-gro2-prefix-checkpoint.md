# GRO2 Prefix Checkpoint Implementation Plan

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

- [ ] Run Debug and Release tests, product route regressions, and the exact hosted CI matrix. Validate this change in combination with the Host process-crash and wrong-session convergence paths.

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
verification. The one-shot CommonCrypto input is limited to 4 GiB minus one
byte on macOS, so larger cuts fail closed through this API. The receipt
checks local device and inode plus the exact contents. Inode numbers can be
reused after removal, so they cannot attest a file's lifetime or authorize an
archive. Verifying copied history independently requires archive authority.
