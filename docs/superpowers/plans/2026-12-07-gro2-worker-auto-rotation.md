# GRO2 Worker Rotation

> **历史记录，停止执行。** GRO1、GRO2 外发和专属验收已退役。下列步骤、命令及未勾选事项仅供追溯。参见[当前架构](../../architecture/CURRENT.md)和[交接 #337](https://github.com/spafee/GTraderPlatform/issues/337)。

The manifest-backed storage worker rotates a full continuation when it
needs room for a new Ready or Unknown. Entries preserve the logical WAL
identity and offsets across physical generations. Pending route proof
receipts remain with the existing outbox while its WAL is reopened.

- [x] Reproduce exhaustion on Ready and on Unknown in the simulated
  storage worker. Cover restart after sealing and after staging an empty
  successor.
- [x] Complete a physical handoff from the selected full cut. During
  startup, confirm the durable seal, accept only an empty verified
  successor and canonical empty cut store, and publish through G2M1.
- [x] Retry the original append after reopening the validated successor.
  Refresh the correction authority paths and recheck route authority
  before publishing a claim.
- [x] Verify local Debug/Release, combined installed SDK, and both
  exact-head matrices. Exact head `8a588aa8c6d812afbf83e4bb23038ce5c18ed608`
  passed local Debug/Release tests and the installed Runtime combination
  with Host PR #265 (12 selected tests). Its push and PR workflows each
  passed Ubuntu 24.04 and macOS 15 Debug/Release (4/4). See [PR #280](https://github.com/spafee/GTraderPlatform/pull/280),
  [push CI](https://github.com/spafee/GTraderPlatform/actions/runs/47695418854)
  and [PR CI](https://github.com/spafee/GTraderPlatform/actions/runs/47695424079).
  Venue-specific acceptance remains separate.

After the seal, startup can complete a missing successor or adopt a
verified empty WAL and cut store. Incomplete or conflicting stage files
deny publication and remain available for diagnosis. A staged WAL binds
the same predecessor seal that the manifest commits. Route admission
then verifies the selected WAL and the complete historical chain.
