# GRO2 Split History Replay Implementation Plan

> **历史记录，停止执行。** GRO1、GRO2 外发和专属验收已退役。下列步骤、命令及未勾选事项仅供追溯。参见[当前架构](../../architecture/CURRENT.md)和[交接 #337](https://github.com/spafee/GTraderPlatform/issues/337)。

**Goal** Recover the same logical Ready and Unknown evidence from a verified
sealed prefix and a bounded continuation snapshot, including a pair split
across the boundary.

**Architecture** Publish the continuation from the locked existing WAL and
match every archived byte to that WAL before returning a receipt. The
continuation is an exclusively created, synchronized file with an exact
size, local identity and digest. The caller retains the combined receipt
independently. The original WAL remains the authoritative writer.

**Scope** Read-only segmented recovery, local files, Issue #4. Both data
parts are fully read and checked. Replay uses the original absolute WAL path
and device/inode with logical offsets. Receipt verification and format
validation must precede evidence publication. Activation of a different
writer requires independent authority that prevents the legacy writer from
reopening and issuing a second Claim.

## Implementation

- [x] Add a test with Ready in the archive and Unknown in the continuation.
  Compare the recovered proof with the original WAL. Reopen in a subprocess
  after moving the original files aside. Show bounded size, duplicate
  publication rejection, missing or corrupt bytes, and safe failure on an
  invalid cross-boundary transition or duplicate Ready token.
- [x] Add `Gro2SplitSnapshotV1` with the existing archive receipt, original
  path, continuation path and file identity, exact continuation byte count,
  and digest. Cap continuation length at the archived segment size. A
  zero-byte continuation uses an empty digest field.
- [x] Add `publish_gro2_split_snapshot_v1`. Match the archive and exact
  source while the caller serializes the WAL. Hold a descriptor for the
  continuation's already durable parent with stable ancestors, use exclusive
  creation and sync the file and directory. Use a fresh name after an attempt
  that leaves an unreceipted file.
- [x] Share canonical frame and route replay rules with existing WAL
  recovery. Add `recover_gro2_split_unknown_v1` and read every segment and
  continuation through verified snapshots. Recheck identities and timestamps
  after reading the complete split. Retain the route index and bounded data
  buffers.
- [x] Verify Debug and Release WAL, Claim and causal recovery, installed Host
  combination, and exact Linux/macOS Debug/Release CI. Exact head
  `a93097481489a1ca3793d59a0f3cb431ce036177` passed local Debug/Release
  CTest (196 each), the installed Runtime combination with Host PR #265
  (8 targeted tests), and push/PR Ubuntu 24.04 and macOS 15 matrices (4/4
  each). All eight jobs passed platform, Runtime, installed-consumer and
  GRC2 sampler tests. See [PR #270](https://github.com/spafee/GTraderPlatform/pull/270),
  [push CI](https://github.com/spafee/GTraderPlatform/actions/runs/47675483796)
  and [PR CI](https://github.com/spafee/GTraderPlatform/actions/runs/47675493237).

The receipt test covers the provenance and logical byte addresses needed
for rollover. A future writable continuation must fence the original
writer and pass the existing complete-history and ACK fault controls.
