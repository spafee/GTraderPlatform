# Reuse GRO2 Rotation Verification

> **历史记录，停止执行。** GRO1、GRO2 外发和专属验收已退役。下列步骤、命令及未勾选事项仅供追溯。参见[当前架构](../../architecture/CURRENT.md)和[交接 #337](https://github.com/spafee/GTraderPlatform/issues/337)。

The rotation recovery path already verifies its predecessor seal and
opens the empty successor. Keep the predecessor cut-store lease and the
verified successor through manifest publication so recovery can reuse them.

- [x] Count reads of an archived segment during staged rotation recovery
  and reproduce the duplicated full-history scan.
- [x] Reuse the verified writer through the shared manifest append, with
  complete content and custody checks before and after publication.
- [x] Verify torn writes, history corruption, logical offsets, restart,
  correction revocation and the next Ready or Unknown.
- [x] Compare the rotation timing pilot with its original fixture and run
  both local configurations and both hosted matrices. Exact candidate
  `ed75fc73ff392d661ed767b55c04977bab14b483` is PR #281. Its same macOS
  Release fixture used four-frame segments and 50 measured samples for each
  version, history size, and rotation trigger; at 0, 32 and 128 historical
  Ready/Unknown pairs, Ready P50 changed 8.19→6.76 ms, 16.66→13.38 ms and
  42.40→33.14 ms, while Claim P50 changed 10.79→9.24 ms, 21.16→17.84 ms and
  52.14→43.10 ms. Local Debug/Release each passed 197 CTests. PR and push
  workflows each passed Ubuntu 24.04 and macOS 15 Debug/Release (4/4 each),
  including the platform, standalone Runtime and installed-SDK tests. See
  [PR #281](https://github.com/spafee/GTraderPlatform/pull/281), [PR CI](https://github.com/spafee/GTraderPlatform/actions/runs/47697604192)
  and [push CI](https://github.com/spafee/GTraderPlatform/actions/runs/47697558016).
  P99/P99.9 select the observed maximum at this sample size; long-history tail
  latency remains open.
