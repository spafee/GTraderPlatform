# Offline durable settlement inbox implementation plan

> Use the executing-plans and test-driven-development skills. Verify each
> checkpoint before proceeding.

**Goal** Make a verified settlement handoff durable at an offline
downstream consumer.

**Architecture** Keep accepted views and delivery receipts in one append-only
inbox. Recover both from the same checked frames before accepting delivery.

**Tech stack** C++20, POSIX file ownership and sync, CMake and CTest.

**Spec** [Offline durable settlement inbox](../specs/2026-12-03-settlement-durable-inbox-design.md)

## Consumer contract

- [x] Add a CTest using actual `SettlementFactHandoffV1::read` values. Capture
  an original, deliver it twice, reopen the consumer, and repeat the original
  delivery. Advance the same GPC2 with a reconciled correction and assert the
  old receipt is still recoverable and the latest original and correction
  identities, lots and ticks agree with the new view.
- [x] Run the dedicated `settlement_inbox_v1` test and confirm it fails
  because the inbox API has yet to be added.
- [x] Add `durable_settlement_inbox_v1.hpp` under the existing Settlement
  public include directory. Bind the constructor and header to a stable
  consumer ID and expected GPC2 device and inode. Define a receipt value
  containing the accepted checkpoint cut. Provide
  `deliver(const SettlementFactHandoffV1&)` and a const accessor for the latest
  applied lines. Distinguish committed, replay, conflict and unavailable.
- [x] Implement frame encoding, strict replay and receipt transitions in
  `applications/settlement_handoff/src/durable_settlement_inbox_v1.cpp`.
  Add it to `gtrader_settlement_handoff` in `CMakeLists.txt`. Use explicit
  fixed-size integer encoding and bounded variable fields. Compare full
  original, correction and provenance payload on replay. Check source identity,
  canonical execution order, correction lineage and effective values on both
  append and recovery.
- [x] Pass the dedicated test. Add cut conflict, stale-unseen-cut, missing
  original, modified original and missing correction cases. Verify there is
  no new receipt, view change or file growth in any rejection.

## Recovery and failure injection

- [x] Inject a sync error after frame data, and after the commit marker.
  Verify failed delivery returns no acknowledgement. Exercise the two
  possible persisted outcomes, restart, then confirm a safe reattempt
  either appends once or returns the first receipt. A failed recovery sync
  must withhold the replay receipt even when a complete frame is present.
  Cover empty-file initialization, parent sync failure after creation,
  the locked owner rule and pathname replacement.
- [x] Reject a malformed complete length, marker or checksum before
  publishing any recovered view. Corrupt a complete header to declare a
  body beyond EOF and verify no bytes are discarded. Recover and sync a
  genuinely partial suffix under ownership, then redeliver without losing
  the previous receipt.
- [x] Exercise two independently assigned consumer IDs and reject reopening
  one inbox under the other ID. Exercise exact boundary sizes and bound
  carryover of previously accepted views without silent eviction.
- [x] Run Settlement and Position targeted tests, then all local CTests in
  Debug and Release. Review the bounded replay and error paths independently.
  Verify the exact PR four-matrix run and the merged main four-matrix run.

### Completion evidence (2026-12-09)

- PR #134 exact head `e45232e3978585d6c393143151d93e8e1d1d47c` introduced the inbox API and CTest and records coverage for Replace/Reverse, legacy correction tails, duplicate/conflict/stale cuts, sync failures before and after marker, recovery and parent sync, inode replacement, malformed tails, and caller mutation during sync. The plan and implementation landed together; the original RED observation is recorded in the PR's implementation history.
- PR #134's exact-head CI passed Ubuntu 24.04/macOS 15 Debug/Release (4/4): https://github.com/spafee/GTraderPlatform/actions/runs/46986937697. Independent design and implementation reviews are recorded in the PR description.
- Merge commit `7375e1a877d46163c3091d4f22c9b302243416b4` main CI passed all four configurations: https://github.com/spafee/GTraderPlatform/actions/runs/46991527057.
- The current checkout contains the inbox plus later corrected Settlement integration. Current full macOS platform Debug and Release CTest passed 213/213 each, including `settlement_inbox_v1` and Position coverage.
- The consumer remains offline. Its receipt is durable technical delivery evidence, not venue acknowledgement or live settlement authority.
