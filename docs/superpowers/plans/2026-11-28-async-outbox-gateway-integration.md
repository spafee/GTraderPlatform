# Async Outbox and Simulated Gateway Implementation Plan

> **历史记录，停止执行。** GRO1、GRO2 外发和专属验收已退役。下列步骤、命令及未勾选事项仅供追溯。参见[当前架构](../../architecture/CURRENT.md)和[交接 #337](https://github.com/spafee/GTraderPlatform/issues/337)。

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Carry an owner-verified GRC1 Risk/OMS admission through a durable background Outbox to one simulated Gateway handoff, with restart-safe Unknown semantics.

**Architecture:** Keep the owner thread on bounded, preallocated SPSC queues. A background Outbox thread revalidates the exact GRC1 cut and GQD1/GRF1/source evidence, writes a new GRO2 Ready record, then reserves a Gateway queue slot before durably writing HandoffUnknown. A separate simulated Gateway thread receives only published claims. Existing GRO1 kinds 1–4 and their recovery remain unchanged.

**Tech Stack:** C++20, CMake/CTest, local fixed-frame WAL, SPSC atomics, macOS/Linux CI.

**Spec:** `docs/superpowers/specs/2026-11-28-async-journal-commit-gate-design.md`

## Global Constraints

- Offline/simulated trading only. No venue socket, credentials, live order or production deployment.
- The owner performs no file I/O, physical database request, fsync or blocking wait.
- A GRC1 ACK alone is insufficient: BusinessApplied and a verified Outbox Ready/Unknown transition are separate authorities.
- Unknown is never automatically retried; uncertain write/fsync fails closed.
- GRK1/OMJ1/GRO1 files are not migrated, rewritten or removed by this slice.
- Each PR needs independent review, exact-head Ubuntu/macOS Debug/Release CTest, and post-merge main CI.

## Review Focus

- A stale GRC1 ACK with the same token but changed command or file: no Ready record.
- A recovered GRO2 Ready record without fresh owner replay evidence or with a faulted GRC1 worker/gate: no claim.
- A registered source with a durable report not yet consumed by the new Risk/OMS projection: no Ready or claim.
- A Gateway queue full after Ready: no Unknown append and no handoff.
- A short/failed Unknown append or fsync: no queue publication, Outbox unavailable.
- A delayed Gateway completion after restart: no synthetic venue ACK or automatic resend.

---

### Task 1: Replayed owner receipt

**Files:** Modify `applications/trading_sim/include/gtrader/trading_sim/commit_gate_v1.hpp`, `applications/trading_sim/src/commit_gate_v1.cpp`; test `tests/commit_gate_v1_test.cpp`.

**Interfaces:** Add a distinct `ReplayedRiskOmsReceiptV1` containing the verified GRC1 ACK, command, admission and hold, with a private constructor owned by `CommitGateV1`. Add an owner-only lookup for a recovered sequence after successful `initialize()`. This receipt proves the owner replayed BusinessApplied but grants no fresh send eligibility. Keep `VerifiedRiskOmsCutV1` for new ACKs only.

- [x] Add a failing test: a recovered Ready command yields a replay receipt; a rejection, absent sequence, failed initialization and wrong thread yield none; replay never produces `VerifiedRiskOmsCutV1`.
- [x] Run `commit_gate_v1` and observe the expected failure.
- [x] Implement bounded recovered receipt lookup without file I/O or allocation on the owner lookup path.
- [x] Run `commit_gate_v1`, then Debug and Release full CTest.
- [x] Commit Task 1 files with this implementation plan.

### Task 2: GRO2 durable state machine

The GRO2 codec and storage-only WAL are committed as prerequisites. The
typed fresh-cut Ready adapter and source/candidate/reference validation
are implemented in this branch; recovered Ready claim and Gateway gate
remain open.
The fresh claim now reserves an unpublished Gateway SPSC slot, verifies the
issuing Gate and its worker, fsyncs GRO2 Unknown, revalidates the evidence,
then publishes the slot. A failed Unknown fsync or a post-fsync mismatch
leaves the slot unpublished. The separate simulated Gateway consumer is
implemented with a bounded response ring; its response is
only `HandoffObserved`, never a venue acknowledgement. The background Outbox
request worker remains open.
Storage `healthy()` rereads the full WAL
on its background caller; measure the scaling cost under P0-6.

**Files:** Create `applications/ems/include/gtrader/ems/durable_grc1_route_outbox_v1.hpp`, `applications/ems/src/durable_grc1_route_outbox_v1.cpp`, `tests/durable_grc1_route_outbox_v1_test.cpp`; modify `CMakeLists.txt`.

**Interfaces:** A new Outbox instance owns a separate GRO2 WAL and exposes background-thread `enqueue_ready(...)`, `claim_with_reserved_gateway_slot(...)`, `state(plan_id)` and recovery. `enqueue_ready` requires a fresh `VerifiedRiskOmsCutV1`; a replay receipt cannot create Ready. A `ReplayedRiskOmsReceiptV1` may only validate and claim an already recovered, exactly matching GRO2 Ready after a current nonblocking gate/worker health check. Ready binds the canonical `RoutePlanV1`, exact GRC1 identity/sequence/cut/device/inode/frame/prefix CRC, GQD1 receipt fingerprint, GRF1 cut fields and source manifest identity. Until P0-4 reconciles execution into the new Risk/OMS projection, both Ready and claim reject any source with a nonzero durable report sequence; they also verify the complete manifest source set, file identities and durable/classified equality. Unknown references one existing Ready plan ID. Recovery rejects duplicate token or plan ID, invalid ordering, full corruption and identity mismatch; any torn tail stays intact and unavailable because it may be an uncertain Unknown append.

- [x] Add failing tests for durable Ready/replay, Unknown once-only, duplicate token, truncated tail, full corruption, wrong GRC1/GQD1/GRF1 binding, failed fsync and path replacement. Explicitly prove GRC1 replay alone cannot create a new Ready and a nonempty unreconciled source cannot create or claim Ready.
- [x] Retrospectively syntax-check the test from implementation commit `e28fc26` against its parent (`ecba74f942b9`); compilation fails because `durable_grc1_route_outbox_v1.hpp` is absent. This reproduces the missing-interface RED; the original CTest transcript was not retained.
- [x] Implement explicit big-endian GRO2 frames with CRC and commit marker; no native-struct serialization. Reuse `verify_grc1_durable_cut` during Ready and claim, and require the typed owner cut or replay receipt plus exact business/route fields. Do not call the old `RoutePlannerV1::plan` or GRO1 decision-bound methods.
- [x] Run the new target and existing `durable_route_outbox_v1` target in Debug and Release.
- [x] Commit Task 2 files.

### Task 3: Background Outbox and bounded Gateway queue

**Files:** Create `applications/ems/include/gtrader/ems/async_grc1_outbox_worker_v1.hpp`, `applications/ems/src/async_grc1_outbox_worker_v1.cpp`, `applications/gateway_sim/include/gtrader/gateway_sim/async_simulated_gateway_v1.hpp`, `applications/gateway_sim/src/async_simulated_gateway_v1.cpp`, `tests/async_grc1_outbox_gateway_v1_test.cpp`; modify `CMakeLists.txt`.

**Interfaces:** The owner publishes a fixed request with the typed cut or replay receipt, canonical route fields and evidence handles into an unpublished reserved SPSC slot. The Outbox thread alone opens files, verifies source completeness and GQD1/GRF1, calls Task 2 Ready/claim, reserves a Gateway slot before Unknown, and publishes the claim only after successful Unknown fsync. At claim it checks current GRC1 worker fault state, owner gate health and Outbox health; a replay receipt carried in a request is not a current health proof. The Gateway thread alone handles a simulated handoff and emits a distinct response event; Outbox ACK never means VenueAcknowledged.

- [x] Add failing tests: delayed/missing durable ACK cannot queue a request; owner I/O guard sees zero storage calls; queue saturation retains Ready; Unknown fsync failure never publishes; restart of Unknown never resends; fake Gateway response cannot be inferred from Outbox completion.
- [x] Retrospectively syntax-check the test from implementation commit `9a96bc6` against its parent (`a3c747ac15a4`); compilation fails because `async_grc1_outbox_worker_v1.hpp` is absent. This reproduces the missing-interface RED; the original focused-test transcript was not retained.
- [x] Implement bounded queues, worker startup/shutdown outside the owner path, error completions and fail-closed statuses.
- [x] Run the new target and full Debug/Release CTest; repeat the concurrency target 50 times.
- [x] Commit only Task 3 files.

### Task 4: Integrated acceptance and delivery

**Files:** Extend `tests/async_grc1_outbox_gateway_v1_test.cpp`; update the spec only for verified design changes.

- [x] Run one offline Risk → OMS → CommitGate durable ACK → GRO2 Ready → Unknown → simulated Gateway response scenario and restart variants using actual journals.
- [x] Inject wrong ACK, lost ACK, source replacement, GQD1/GRF1 mutation, Outbox fsync failure, Gateway queue saturation and repeated restart; assert no uncommitted send and no Unknown retry.
- [x] Run Debug/Release full CTest and supported owner-thread syscall tracing; record any unsupported trace environment explicitly.
- [x] Obtain independent code review and fix Critical/Important findings.
- [x] Push Draft PR; require exact-head Ubuntu/macOS Debug/Release CI before merge, then verify main CI and update Issue #73 without closing it until broader acceptance is complete.

**Completion evidence (2026-12-09 audit):** The implementation was merged in PR [#80](https://github.com/spafee/GTraderPlatform/pull/80), head `9a96bc6fddaab8e455a8a7f109832ee5fffdde16`, merge `66b518055bb7090053003d0f40798423e9849b32`. PR #80 records Debug/Release CTest 57/57, 50 targeted integration repetitions and independent focused review; exact-head push/PR Ubuntu/macOS Debug/Release checks passed, and post-merge main run `46169832996` passed. Later process-kill/restart evidence is in PR [#87](https://github.com/spafee/GTraderPlatform/pull/87); the full causal owner/outbox/gateway path and positive-control syscall trace are in PR [#101](https://github.com/spafee/GTraderPlatform/pull/101) and `docs/verification/2026-12-02-owner-durable-boundary-acceptance.md`, with independent whole-branch review, full local CTest and exact four-matrix CI. Issue #73 was updated with this broader acceptance while open and closed later on 2026-12-02. The two historical expected-RED command outputs were not retained, so those procedure items remain unchecked. This plan is offline/simulated evidence and does not assert live Gateway or venue acceptance.
