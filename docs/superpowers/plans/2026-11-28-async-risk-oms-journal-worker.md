# Async Risk/OMS Journal Worker Implementation Plan

**Goal:** Implement the bounded background GRC1 journal worker and verified recovery in Issue #73 P0-3. The partition owner must only enqueue and poll fixed-size values; this slice grants no external-send authority.

**Spec:** `docs/superpowers/specs/2026-11-28-async-journal-commit-gate-design.md`

**Constraints:** Keep all filesystem calls on startup, shutdown or the worker thread. Preserve existing GRK1/OMJ1 authorities. Use fixed SPSC rings, release/acquire publication, explicit big-endian GRC1 frame encoding, CRC and marker, one real fsync before success ACK, and fail-closed recovery. Record exact file identity and cut. Test under macOS and Linux CI.

## Task 1: Wire format and identity

- [x] Specify the exact GRC1 field order and frame length in code comments, using full `RiskOmsCommandV1` fields plus partition, epoch, preload fingerprint, sequence, prepared status and prospective token.
- [x] Add failing encode/decode tests for round trip, wrong version, CRC, marker, identity, sequence and truncated final frame.
- [x] Implement fixed-size encode/decode helpers and CRC without native-struct serialization.

## Task 2: Background durable writer and fixed queues

- [x] Add failing tests for owner `try_submit`/`try_poll` backpressure, FIFO ACKs and proof that guarded file operations execute only on a worker thread.
- [x] Implement preallocated request/ACK SPSC rings. The worker owns the open descriptor and validates named-path identity before and after append/fsync.
- [x] On an uncertain write, fsync or path check, latch failure and produce no success ACK. Test a failed sync and short write with injected worker-side hooks.
- [x] Test ACK queue saturation directly with a paused owner; it must never overwrite an ACK or claim success on the hot thread.

## Task 3: Recovery

- [x] Add failing restart tests: fsynced frame with missing ACK, exact replay in order, torn final tail repair, corrupt complete frame, wrong fingerprint/partition/epoch and changed file path identity.
- [x] Recover only a verified committed prefix on the worker/control plane, bounded by configured receipt capacity. Return fixed command/status/token/cut records for owner replay.
- [x] Require real sync after torn-tail truncation and parent-directory sync after new-file creation. No recovered record grants send eligibility by itself.

## Task 4: Delivery

- [x] Run `git diff --check`, targeted repetition and full Debug/Release CTest; obtain independent code review.
- [ ] Commit only task-owned files, create Draft PR, verify exact-head Ubuntu/macOS Debug/Release CI and then merge under standing authorization.
- [ ] Verify post-merge main CI and update Issue #73, leaving it open for `CommitGateV1`, Outbox/Gateway, P0-4/5/6 and production boundaries.
