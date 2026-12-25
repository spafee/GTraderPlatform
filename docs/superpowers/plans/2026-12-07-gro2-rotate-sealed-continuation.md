# GRO2 Continuation Rotation

> **历史记录，停止执行。** GRO1、GRO2 外发和专属验收已退役。下列步骤、命令及未勾选事项仅供追溯。参见[当前架构](../../architecture/CURRENT.md)和[交接 #337](https://github.com/spafee/GTraderPlatform/issues/337)。

**Goal** Seal a full active segment and recover a new writer under the
original lease, preserving canonical records and original logical offsets.

The retained cut store must confirm the full active image before sealing.
A durable seal reserves the retired name and binds the final cut and seal
identity. An independent chain contains the original retirement receipt
and each completed seal. Open uses that chain to verify every prior
activation, seal and frame before enabling the next writer. A complete
seal returned by a killed process can be recovered against the retained
full cut. An incomplete seal denies both admissions.
The next generation binds its predecessor seal, and sealing first
checks that the reserved names for the successor are available.

- [x] Cover successive bounded active generations, normal and interrupted sealing,
  and restart across the generation boundary.
- [x] Validate every sealed generation during startup and live checks.
  Preserve the original WAL identity when returning historical evidence.
- [x] Exercise storage and worker regressions.
- [x] Verify the candidate with the independent SDK and hosted matrix. Exact
  head `ff2b96ca5c99ad4db5f49bfbccd97d94181622eb` passed local Debug/Release
  CTest (196 each), the installed Runtime combination with Host PR #265
  (11 selected tests), and push/PR Ubuntu 24.04 and macOS 15 Debug/Release
  matrices (4/4 each). See [PR #278](https://github.com/spafee/GTraderPlatform/pull/278),
  [push CI](https://github.com/spafee/GTraderPlatform/actions/runs/47690359287)
  and [PR CI](https://github.com/spafee/GTraderPlatform/actions/runs/47690364194).
  Venue-specific validation remains separate.
