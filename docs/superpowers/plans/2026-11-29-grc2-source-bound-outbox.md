# GRC2 Source-Bound Outbox Implementation Plan

> **历史记录，停止执行。** GRO1、GRO2 外发和专属验收已退役。下列步骤、命令及未勾选事项仅供追溯。参见[当前架构](../../architecture/CURRENT.md)和[交接 #337](https://github.com/spafee/GTraderPlatform/issues/337)。

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Let a simulated GRC2 admission after a classified fill durably create and claim a GRO2 V3 route only when the current single-source cut remains exact.

**Architecture:** The GRC2 gate mints a typed, process-local permit after durable ACK and owner business apply. A single background storage owner holds the active Ingress journal and verifies its complete classified prefix, the GRC2 witness, one frozen GQD1/GRF1 pair, and manifest/registry before writing GRO2 V3 Ready and Unknown. It publishes a reserved simulated Gateway slot only after Unknown is durable and resolves later V2/V3 fills on the same storage thread.

**Tech Stack:** C++20, CMake/CTest, existing GTW6/GRC2/GRO2/GQD1/GRF1 formats, POSIX file identity/fsync, preallocated SPSC rings.

**Spec:** `docs/superpowers/specs/2026-11-29-grc2-source-bound-outbox-design.md`

## Global Constraints

- Simulation/offline only; no real venue, order or financial command.
- One active registered Ingress source and one preconfigured, quiesced GQD1/GRF1 pair per partition.
- Business owner route submission has no storage I/O, allocation, or synchronous wait; queue full is explicit backpressure.
- A raw GRC2 ACK, volatile cut or decoded GRO2 frame never grants Gateway send authority.
- GRO2 V1/V2 bytes and empty-source rules remain compatible; V3 requires positive source cut and session.
- Unknown is durable before claim publication and is never automatically retried.
- No merge until independent review, exact-head Ubuntu/macOS Debug/Release CI and post-merge main CI.

## Review Focus

- Source advances between GRC2 apply and route request: Ready and claim remain unavailable with zero Gateway publication (Task 2/3 tests).
- GQD1/GRF1 writer still active or evidence mutated: route startup/claim fails closed (Task 2/3 tests).
- GRO2 Unknown fsync fails after bytes appear: no claim escapes, and restart treats the result as uncertain or Unknown without auto retry (Task 2/4 tests).
- Gateway queue fills between Ready and Unknown: backpressure leaves Ready durable and no claim (Task 2/4 tests).
- V3 Unknown report arrives after restart: verified historical source/GRC2 binding resolves once, wrong session or changed plan never changes Risk/OMS/Position (Task 4 tests).

---

### Task 1: Typed GRC2 route permit and witnessed ACK verifier

**Files:** Modify `applications/execution_projection/include/gtrader/execution_projection/grc2_commit_gate_v1.hpp`, `applications/execution_projection/src/grc2_commit_gate_v1.cpp`, `applications/trading_sim/include/gtrader/trading_sim/grc2_transition_anchor_v1.hpp`, `applications/trading_sim/src/grc2_transition_anchor_v1.cpp`; test `tests/grc2_commit_gate_v1_test.cpp`, `tests/grc2_transition_anchor_v1_test.cpp`.

**Interfaces:** `Grc2RoutePermitV1` has a private constructor, copies an exact `Grc2JournalAckV1`, `risk::AdmissionV1` and `oms::ReservationView`, and exposes const accessors. `Grc2GateCompletionResultV1` gains `std::optional<Grc2RoutePermitV1> route_permit`, present only for a Ready command with `BusinessApplied`. `Grc2TransitionAnchorV1::verifies_witnessed_ack(const Grc2JournalAckV1&) const noexcept` checks healthy current witness, matching GRC2 file identity and a verified ordered journal prefix through the ACK.

- [x] Write tests that reject permit creation on transport-only, stale-cut, failed ACK, rejected prepared result and wrong thread; require exact permit contents only after Ready business apply. Test anchor with changed GRC2 bytes/path and a prior valid ACK after later append.
- [x] Run focused Debug test targets and observe the new assertions fail before implementation.
- [x] Implement the minimal permit and verifier; preserve current `Grc2GateCompletionResultV1` status and ACK behavior for old callers.
- [x] Run focused Debug/Release tests, `git diff --check`, then commit the task-owned files.

### Task 2: Source-bound GRO2 V3 Ready, Unknown and simulated claim

**Files:** Create `applications/execution_projection/include/gtrader/execution_projection/grc2_route_outbox_v1.hpp`, `applications/execution_projection/src/grc2_route_outbox_v1.cpp`; modify `applications/ems/include/gtrader/ems/gateway_claim_queue_v1.hpp`, `CMakeLists.txt`; test `tests/grc2_route_outbox_v1_test.cpp`.

**Interfaces:** `Grc2RouteOutboxV1` owns `ems::Gro2WalV1` on its construction thread and borrows the active `execution::ExecutionIngressJournal`, `trading_sim::Grc2TransitionAnchorV1`, one recovered `strategy_sim::DurableQuoteDecisionV1`, trusted GRF1 cut, manifest and registry. `enqueue_ready(plan_id, permit, candidate_index, expected_session)` returns `ems::Gro2ReadyStatusV1`; `claim_fresh(..., ems::GatewayClaimQueueV1&)` returns `ems::Gro2ClaimStatusV1`; `session_bound_unknown_plan_for_source(plan_id, source_cut)` returns `std::optional<ems::RoutePlanV1>` for background resolution only. That lookup accepts persisted V2 under the existing GRC1 evidence rules and V3 only with GRC2 witness and historical source prefix proof. The queue friends this adapter for reserve/publish/cancel. An injected pause after durable Unknown and before publication supports process-kill testing.

- [x] Write a standalone fixture with one active GTW source, witnessed GRC2 Ready admission, fixed GQD1/GRF1 pair and GRO2 V3; assert encoded field equality and V1/V2 recovery compatibility. The fixture first stops the storage owner, then reopens the same Ingress and anchor files with exclusive ownership for adapter-only checks; Task 3 keeps them on one worker thread in the running path. Add changed source prefix, file replacement, manifest/registry drift, wrong candidate/reference/session, Unknown fsync failure and full queue cases with zero published claims. The final PR #90 acceptance record covers these conditions and the process-kill Unknown window.
- [x] Run the focused Debug test and observe failures before adapter implementation. Verification record reports the initial test failed on the missing Outbox API.
- [x] Implement exact current classified prefix check before Ready, before Unknown and after Unknown; verify GRC2 witness and all durable evidence each time. Reserve the Gateway slot before Unknown, cancel on every failure, and publish only after durable Unknown. Implemented and merged in PR #90.
- [x] Run focused Debug/Release tests and `git diff --check`; commit only this adapter and its tests. Full Debug/Release CTest passed 68/68 each; focused owner and route evidence is recorded in the verification document.

### Task 3: One storage owner for route requests and V2/V3 resolution

**Files:** Modify `applications/execution_projection/include/gtrader/execution_projection/partition_storage_owner_v1.hpp`, `applications/execution_projection/src/partition_storage_owner_v1.cpp`, `applications/execution_projection/include/gtrader/execution_projection/ingress_projection_bridge_v1.hpp`, `applications/execution_projection/src/ingress_projection_bridge_v1.cpp`, `CMakeLists.txt`; test `tests/partition_storage_owner_v1_test.cpp`, `tests/ingress_projection_bridge_v1_test.cpp`.

**Interfaces:** `PartitionRouteWiringV1` fixes GRO2 path, GQD1 path and strategy config, GRF1 path/trusted cut, and a borrowed `GatewayClaimQueueV1*` before `start()`; it is optional in `PartitionStorageConfigV1`. The worker recovers the quiesced GQD1/GRF1 pair and owns the GRO2 writer, then accepts preallocated `RouteReady` and `RouteClaim` requests containing a permit, plan ID, candidate index and session. Add `PartitionStorageCompletionStatusV1::{RouteReady,RouteClaimed,RouteBackpressure,RouteUnavailable,RouteIoError}`. Economic Ingress completions carry `std::optional<ResolvedIngressEventV1>` produced by the same worker; the old no-route configuration remains compatible.

- [x] Add tests for owner-thread submit with injected hot-path I/O/allocation guard, full request/completion rings, wrong producer, GQD1 lock busy, and V2/V3 Unknown source/session binding. Exercise a later Ingress append ahead of the applied cut before route processing. The final acceptance record includes these fixtures and the later-source-cut rejection.
- [x] Retrospectively syntax-check the Task 3 test source from PR #90 implementation commit `7031d5e` against its parent (`40135f13ad3cbe8ce64a8702fca41c32c962a8a3`); compilation fails because `PartitionStorageConfigV1::route`, `PartitionRouteWiringV1`, and worker-resolved completion fields are absent. The original RED transcript was not retained.
- [x] Implement bounded request/completion handling and worker-owned GRO2 lookup without reopening the active Ingress WAL or a second GRO2 writer. Implementation and tests are present in PR #90.
- [x] Run focused Debug/Release tests, `git diff --check`, and commit. PR #90 full Debug/Release CTest passed 68/68 each, and independent review fixes are recorded in its acceptance evidence.

### Task 4: Interleaved restart and complete simulated route chain

**Files:** Modify `applications/execution_projection/src/causal_recovery_v1.cpp`, `tests/grc2_causal_flow_v1_test.cpp`; add fault cases in `tests/grc2_route_outbox_v1_test.cpp`; update `docs/verification/2026-11-29-grc2-source-bound-outbox.md`.

**Interfaces:** Recovery consumes worker-resolved V2/V3 Unknown plans at their classified source cuts and mints a recovered route permit only after replayed Ready GRC2 admission matches its journal ACK and business result. It never reclaims an Unknown.

- [x] Add admit-A/fill-A/admit-B/Ready-B/Unknown-B/simulated-send-B/fill-B/restart assertions, including exact quantities and no second Gateway publication. Add process-kill after durable Unknown, wrong-session B report, raw source ahead of owner, changed source/manifest/registry, and a recovered Ready claimed only with the reconstructed permit. These are documented in the PR #90 verification record.
- [x] Retrospectively configure the Task 4 test source from `92a4783` against its pre-implementation parent (`7031d5eee59d664879bb437fff140eae6bd86ff4`) and build `gtrader_grc2_route_outbox_v1_test`; compilation fails because the recovery-validation pause hooks and `CausalRecoveryV1::recovered_route_permit` are absent. This is a baseline build RED, not a runtime CTest failure; the original RED transcript was not retained.
- [x] Implement worker resolution/recovery ordering and pass focused Debug/Release and repeated crash/fault tests. PR #90 records the fault/restart cases and 68/68 full suites in both configurations.
- [x] Run full macOS Debug/Release CMake/CTest, independent read-only review, exact-head four-matrix CI; record actual latency samples separately from durable wait and Gateway response. Keep PR Draft until gates pass, then merge under existing user authorization and verify post-merge main CI. PR #90 head `5d2f52e2b07b6b0714d091fb11a183356fe2c42d` passed exact-head runs `46228219047` and `46228222366`, with the independent-review findings/fixes and local phase samples recorded above. It merged as `db40bf4e786fa8704e0abfeec48d2f81cc4df67e`; main run `46228626525` passed 4/4. Issue #73 was updated while open at [comment #7251244917](https://github.com/spafee/GTraderPlatform/issues/73#issuecomment-7251244917), then later closed; no after-close update was made. Explicit single-source, offline, no-kernel-trace and no-live-venue boundaries remain.

## Explicit remaining boundaries

This plan does not cover multiple decision journals, continuing strategy
evaluation after the GQD1 handoff, corrections, multiple active Ingress
sources, cross-host fencing, actual venue ACK or production orders. Those
require further Issue #73/#4/#5 work and separate evidence.
