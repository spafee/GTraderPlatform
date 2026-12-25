# GRO2 Mutable Continuation Implementation Plan

> **历史记录，停止执行。** GRO1、GRO2 外发和专属验收已退役。下列步骤、命令及未勾选事项仅供追溯。参见[当前架构](../../architecture/CURRENT.md)和[交接 #337](https://github.com/spafee/GTraderPlatform/issues/337)。

**Goal** Append and recover a bounded writable GRO2 segment under the
retired origin's exclusive lease. Preserve logical offsets and the original
WAL identity for Ready and Unknown evidence.

**Design** The retiring receipt identifies a frozen logical prefix. A
successful activation creates one empty data file at the original WAL's
`.g2s` sibling and a G2N1 record at that file's `.g2w` marker. The marker
binds the retiring receipt, its own identity, and the active inode.
Sync the marker intent before creating the data file. The marker also denies standard
monolithic opens of that data file. Both names are exclusive. Resume only
through a complete marker, the same active file and the original writer
lock. All directory and source names remain in the controlled namespace.

**Scope** Local simulated storage, Issue #4. Keep the complete frozen prefix
and active byte verification before append and after sync. The active segment
capacity is the archive segment frame limit. Preserve all original WAL bytes.
Live Gateway Claim wiring and subsequent segment rotations have separate
acceptance.

**Restart boundary** The activation marker authenticates identity and capacity.
Restart reconstructs the index from complete canonical frames on the current
active inode and relies on local fsync durability. Detecting same-inode,
frame-aligned rollback after restart requires a trusted recorded active cut.
Verify that cut before adopting the successor in durable Gateway Claim.

## Implementation

- [x] Add a fixture that retires an original WAL with an archived Ready,
  activates the next data file, appends its corresponding Unknown and a
  fresh Ready, exercises full and replay outcomes, and reopens with the same
  evidence at the original logical coordinates.
- [x] Add G2N1 activation and explicit successor open modes to `Gro2WalV1`.
  Bind the original receipt, active identity and capacity. Sync the marker
  and active file in order before writer admission. Refuse stale, partial and
  substituted files and maintain the original exclusive lock for the full
  writer lifetime.
- [x] Share the existing canonical grammar and Ready token checks across
  frozen and active bytes. Cache only the active payload bytes. Keep all
  logical offsets in the route index and verify frozen bytes and activation
  markers along the normal pre- and post-append storage gates.
- [x] Test archive mutation, active and marker replacement, torn activation,
  torn active writes, process recovery and the disabled legacy name.
- [x] Run the hosted cross-platform checks on the candidate commit. Exact
  head `ba5c3bde5d8223a205d481085d2dd0232cd93686` passed Ubuntu 24.04 and
  macOS 15 Debug/Release in both push and PR workflows (4/4 each); local
  Debug/Release passed 196/196 platform CTests and the installed Runtime
  combination with Host PR #265 passed 8 targeted cases. See [PR #272](https://github.com/spafee/GTraderPlatform/pull/272),
  [push CI](https://github.com/spafee/GTraderPlatform/actions/runs/47680624896)
  and [PR CI](https://github.com/spafee/GTraderPlatform/actions/runs/47680647193).
  Live Gateway Claim wiring remains separate acceptance.
