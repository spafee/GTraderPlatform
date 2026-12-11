# Risk/OMS CommitGate V1 Implementation Plan

**Goal:** Bind one owner-thread Risk/OMS preparation to an exact GRC1 durable ACK, then apply business state and emit a typed Outbox eligibility cut only for an accepted external hold. Recovery reconstructs state but grants no send authority.

**Spec:** `docs/superpowers/specs/2026-11-28-async-journal-commit-gate-design.md`

**Constraints:** The owner never calls filesystem/database/network APIs or waits for fsync. The gate is single pending command per partition. Worker ACK and error are separate. Any identity, sequence, status, token, command CRC, byte cut, or prepared-generation mismatch fails closed. No plain Risk token can substitute for a verified cut.

## Task 1: Journal port and recovery

- [x] Add failing tests for preload fingerprint mismatch, bad recovered status/token, multiple ordered recovered records and no replay-derived eligibility.
- [x] Add a fixed function-pointer journal port for the existing worker plus a deterministic fake for fault tests. It exposes identity, recovered records, nonblocking reserve/publish, ACK poll and error poll.
- [x] Initialize on the owner thread: compare actual sealed state fingerprint to worker identity; replay every verified GRC1 record using `prepare/apply`, matching prepared and final results exactly. Record the last byte cut and sequence.

## Task 2: One pending durable gate

- [x] Add failing tests for `TransportAccepted` with no business apply or send cut, Busy, worker-ring backpressure, unrecordable Replay/conflict, and successful rejection journaling without a cut.
- [x] `submit` prepares but does not apply; it publishes one GRC1 request only when recordable. `poll` applies only after exact ACK matching the pending frame and monotonic cut.
- [x] Add failing tests for wrong ACK identity/sequence/status/token/frame CRC/cut, worker error completion, and stale prepared generation. Every such case latches fault with no eligibility.
- [x] For Ready only, return a one-shot typed verified cut carrying GRC1 file identity, prefix CRC, byte cut, command IDs, Risk admission and OMS hold. Rejections return their first result without a cut.

## Task 3: Integrated no-I/O evidence and delivery

- [x] Run a real worker integration test with a paused background thread: no cut before ACK, exact ACK then BusinessApplied/cut; verify owner hot calls perform no allocation or guarded storage operation.
- [x] Run targeted repetition, full local Debug/Release CTest, independent read-only review and `git diff --check`.
- [x] Commit task-owned files, push Draft PR, verify exact-head Ubuntu/macOS Debug/Release CI; merge under standing authorization and verify post-merge main CI.
- [x] Update Issue #73 and leave it open for Outbox/Gateway, P0-4/5/6 and production boundaries.

**Completion evidence (2026-12-09 audit):** PR [#78](https://github.com/spafee/GTraderPlatform/pull/78), head `f8001ea0d1d834bf5f429a04015694b4cbaaf4d7`, merged at `16669974b1611a42f5295c6af790400dd066cb4e`. Its PR description records local macOS Debug/Release full CTest (52/52 each), 50 repeated GRC1/CommitGate runs, independent review findings and fixes; exact-head push/PR CI each passed all four Ubuntu/macOS matrices. Post-merge main run `46158791750` passed all four jobs. Issue #73 comment `https://github.com/spafee/GTraderPlatform/issues/73#issuecomment-7241349876` recorded remaining Outbox/Gateway, P0-4/5/6 and production boundaries while the issue was open; the issue was later closed on 2026-12-02 and was not reopened.
