# Reuse the Synced GRO2 Image When Retaining Its Cut

> **历史记录，停止执行。** GRO1、GRO2 外发和专属验收已退役。下列步骤、命令及未勾选事项仅供追溯。参见[当前架构](../../architecture/CURRENT.md)和[交接 #337](https://github.com/spafee/GTraderPlatform/issues/337)。

**Goal** Keep the retained-cut acknowledgement boundary and avoid reading the
same frozen history again while preparing an already-verified cut.

Verified recovery and append both sync the active descriptor and compare the
full frozen and active bytes immediately before the retained writer can build
a cut. Build the cut from that checked in-memory image under the same lease.
After the retention callback, recheck the complete files before returning
success. Explicit cut capture retains its separate sync and verification.

- [x] Exercise an archive mutation during cut retention and prove the
  simulated queue remains empty.
- [x] Share cut construction while preserving recovery, append and explicit
  capture ordering.
- [x] Measure the same local storage cases before and after the change and
  run the targeted offline regressions.
- [x] Run SDK integration and hosted regressions on the candidate commit.
  Exact head `82d52f2b62ded163663d6bf39542e92a0dbcf982` passed targeted
  WAL/Claim/wrong-session/owner-recovery tests in Debug and Release, full
  local platform CTest (196 each), and the installed Runtime combination
  with Host PR #265 (8 selected cases). Push and PR Ubuntu/macOS Debug/Release
  matrices passed 4/4 each. See [PR #275](https://github.com/spafee/GTraderPlatform/pull/275),
  [push CI](https://github.com/spafee/GTraderPlatform/actions/runs/47683187426)
  and [PR CI](https://github.com/spafee/GTraderPlatform/actions/runs/47683236598).
  The timing probe is storage-only; full Gateway performance acceptance remains open.
