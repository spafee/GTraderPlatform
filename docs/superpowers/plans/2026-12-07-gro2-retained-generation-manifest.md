# GRO2 Retained Generation Manifest

> **历史记录，停止执行。** GRO1、GRO2 外发和专属验收已退役。下列步骤、命令及未勾选事项仅供追溯。参见[当前架构](../../architecture/CURRENT.md)和[交接 #337](https://github.com/spafee/GTraderPlatform/issues/337)。

**Goal** Recover the current continuation from a durable manifest receipt and
the original retirement receipt.

- [x] Exercise competing admission, restart after publication, and a torn final
  manifest record.
- [x] Bind each manifest record to the original retirement, its preceding
  record, the previous seal, and the new generation's initial cut store.
- [x] Select the active generation through ordinary worker recovery, including
  route evidence and activation checks.
- [x] Verify the focused tests, complete suites, and hosted matrix. Exact
  head `098e35f5b2b128b7c83544a552fc3e70a95e7a22` passed local Debug/Release
  CTest (196 each), 12 consecutive Release GRO2 WAL runs, and an installed
  Runtime combination with Host PR #265 (11 selected tests). Push and PR
  workflows each passed Ubuntu/macOS Debug/Release (4/4). See [PR #279](https://github.com/spafee/GTraderPlatform/pull/279),
  [push CI](https://github.com/spafee/GTraderPlatform/actions/runs/47692551155)
  and [PR CI](https://github.com/spafee/GTraderPlatform/actions/runs/47692572269).
  Real venue validation remains separate.


The manifest is a sequence of fixed-size G2M1 records. Retain the manifest
receipt and the original retirement receipt outside the journal. Each record
binds the previous record digest, its generation number, the successor's
initial cut-store identity, and the predecessor's seal. The worker holds
the manifest lease while active and verifies the current active cut and the
complete GRO2 history before enabling route evidence.

Prepare the empty successor and its cut store after sealing a full segment.
Close those handles before calling `advance`. If the process dies after the
manifest commit, reopening selects the new generation. If it dies between
sealing and the commit, the old writer stays retired. Recover the seal and
retry publication with the independently retained successor store receipt.
A short manifest record denies selection until its custody is resolved.
Runtime rotation and real venue validation are separate acceptance steps.
