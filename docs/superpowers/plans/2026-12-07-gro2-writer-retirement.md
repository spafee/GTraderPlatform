# GRO2 Writer Retirement Implementation Plan

> **历史记录，停止执行。** GRO1、GRO2 外发和专属验收已退役。下列步骤、命令及未勾选事项仅供追溯。参见[当前架构](../../architecture/CURRENT.md)和[交接 #337](https://github.com/spafee/GTraderPlatform/issues/337)。

**Goal** Retire the original GRO2 writer at an exactly verified split cut
and arbitrate successor admission across local process exits.

**Architecture** The original owner publishes a G2W1 retirement marker beside
its WAL while it holds the existing exclusive lock. The marker binds the
logical origin and the verified split evidence, including paths, file
identities, ordered archive catalog and continuation digest. Standard WAL
opens deny any entry at the reserved marker name, including a partial marker.
Successor admission checks a trusted receipt, verifies the full old history,
and holds the same original file lock.

**Scope** Local files, cooperating versions of the writer, and independently
retained receipts. Use a pre-existing durable parent and a controlled,
stable namespace. Preserve the original WAL file and bytes. Active
continuation append and Gateway Claim use separate acceptance. Product
routing continues to use the existing entry points.

## Implementation

- [x] Add fixtures for successful retirement, stale cut rejection, blocked
  standard reopen, exact successor proof and exclusive admission. Kill a
  process holding the successor lease and reopen using the same receipt.
- [x] Reserve the sibling `.g2w` name and check it before creating or opening
  the legacy WAL and after acquiring its lock. A present entry closes the
  legacy admission path. Resolve the entry relative to the opened parent.
  An overlong basename cannot receive the reserved suffix and retains its
  legacy admission behavior. An indeterminate namespace lookup fails closed.
  Include lookup allocations in the existing constructor failure boundary.
- [x] Publish the retirement marker after exact source and split comparison
  and source sync. Latch retirement immediately after exclusive creation.
  Sync the empty marker and its parent to commit the intent, then write and
  sync the payload. An initial sync failure leaves the durable outcome
  indeterminate and yields no receipt. Recheck both sources before returning
  a receipt. Reconstruct a complete marker receipt under the same lock from
  the trusted split snapshot. A partial marker remains closed to both writer
  paths.
- [x] Add a process-bound RAII lease. Acquire the old WAL's lock before
  validating the marker and exact split against its unchanged bytes. Hold
  that lock until the lease is destroyed. A short marker write or changed
  digest cannot confer a lease. Existing programs from before the new
  marker gate require rollout coordination before activation.
- [x] Run product WAL, Claim, settlement and installed Host regressions, then
  verify the hosted Linux/macOS Debug/Release matrix. Exact head
  `5b7477fa11d781acb4731de3a44829bd57f4dc22` passed local Debug/Release CTest
  (196 each), the installed Runtime combination with Host PR #265 (8 selected
  cases including process-crash recovery and wrong-session settlement), and
  push/PR Ubuntu 24.04 and macOS 15 Debug/Release matrices (4/4 each). See
  [PR #271](https://github.com/spafee/GTraderPlatform/pull/271), [push CI](https://github.com/spafee/GTraderPlatform/actions/runs/47678149999)
  and [PR CI](https://github.com/spafee/GTraderPlatform/actions/runs/47678156275).
  Pre-upgrade rollout coordination and physical power-loss acceptance remain open.
