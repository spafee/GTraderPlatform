# GRO2 Trusted Active Cut

> **历史记录，停止执行。** GRO1、GRO2 外发和专属验收已退役。下列步骤、命令及未勾选事项仅供追溯。参见[当前架构](../../architecture/CURRENT.md)和[交接 #337](https://github.com/spafee/GTraderPlatform/issues/337)。

**Goal** Reject frame-aligned rollback and canonical frame substitution when
reopening a mutable continuation from a trusted committed cut.

Capture the physical active identity, the activation marker identity, the
original logical base, and the exact synced active prefix. A zero-byte cut has
a zero digest. Callers keep their latest cut independently and load it before
opening the continuation. Complete canonical records can extend a cut. Reads,
capture and verification stay off the owner hot path.

The cut covers the captured prefix. Durable custody and freshness of the cut
are caller requirements for a future Gateway Claim integration.

- [x] Test capture after process recovery, verified reopen, valid extension,
  same-inode aligned rollback, and replacement by a different canonical frame.
- [x] Capture under the existing lease and fsync gate. Verify the retained cut
  during explicit continuation recovery before returning a usable writer.
- [x] Run local WAL and installed SDK integration regressions.
- [x] Run the hosted cross-platform checks on the candidate commit. Exact
  head `8f8642491492db07413e60319b036efc4a4dcd71` passed local Debug/Release
  CTest (196 each), installed Runtime integration, and push/PR Ubuntu 24.04
  and macOS 15 Debug/Release matrices (4/4 each). Each job passed platform,
  Runtime, installed-consumer and GRC2 sampler tests. See [PR #273](https://github.com/spafee/GTraderPlatform/pull/273),
  [push CI](https://github.com/spafee/GTraderPlatform/actions/runs/47681273296)
  and [PR CI](https://github.com/spafee/GTraderPlatform/actions/runs/47681295194).
  Independent cut custody remains a caller requirement.
