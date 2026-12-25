# Crossing GRO2 Single Owner Implementation Plan

> **历史记录，停止执行。** GRO1、GRO2 外发和专属验收已退役。下列步骤、命令及未勾选事项仅供追溯。参见[当前架构](../../architecture/CURRENT.md)和[交接 #337](https://github.com/spafee/GTraderPlatform/issues/337)。

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [x]`) syntax for tracking.

**Goal:** Route a Crossing residual through GRO2 using its original OMS hold, with one durable route owner across GRO1/GRO2 and fail-closed economic recovery.

**Architecture:** An additive OMJ command reserves the Crossing external hold and fixes one route kind and plan ID atomically. CRO1 records an EMS witness of that choice, and a separate Crossing handoff binds the original OMJ/GRK cuts and three-source proof. A new GRO2 Ready version references the handoff; typed claim and Ingress verification reopen it. The joint publication gate validates the route after restart.

**Tech Stack:** C++20/23, CMake/CTest, append-only CRC/fsynced WALs, offline simulator.

**Spec:** `docs/superpowers/specs/2026-12-04-crossing-gro2-single-owner-design.md`

## Global Constraints

- Keep existing GRO2 V1–V6 records readable and their typed claim behavior intact.
- Keep `DurableReservationLedger` as the only quantity owner for this Crossing order; never call GRC1 reserve for its residual.
- Preserve raw/classified Ingress and Risk/OMS/Position/Settlement authority boundaries.
- No real venue order, production deployment, funds instruction, Secrets/permissions change, or WAL deletion.
- Independent physical macOS/Linux host validation is deferred by the operator.

## Review Focus

- Same hold chosen by GRO1 and GRO2 concurrently: exactly one durable winner; loser never claims.
- Same hold with two GRO2 plan IDs: second Ready/Unknown must be unavailable across restart.
- OMJ/GRK advances after legitimate fills: historical prefix verifies while current liability stays consistent.
- Three-source registry: wrong external stream or unproven internal pair cannot classify a report.
- Unknown sync uncertainty: never publish an unproven claim or blind retry.

---

### Task 1: Atomic OMS route choice and secondary EMS witness

**Files:** Modify `applications/oms/include/gtrader/oms/reservation_ledger.hpp`, `applications/oms/include/gtrader/oms/durable_reservation_ledger.hpp`, `applications/oms/src/durable_reservation_ledger.cpp`; create `applications/ems/include/gtrader/ems/crossing_route_owner_v1.hpp`, `applications/ems/src/crossing_route_owner_v1.cpp`; modify `CMakeLists.txt`; test `tests/crossing_route_owner_v1_test.cpp` and an OMS recovery test.

**Interfaces:** `DurableReservationLedger::reserve_crossing_external(command_id, tenant, order, revision, reservation, lots, route_kind, plan_id)` atomically holds quantity and fixes the kind/plan in OMJ. `external_route_choice(tenant,reservation)` reads it. `CrossingRouteOwnerV1(path, open_mode, sync)` owns the secondary single-writer CRC WAL. `choose(tenant, reservation, kind, plan_id)` mirrors only the exact OMJ choice; `matches_prefix` verifies its historical witness. A valid CRO1 record alone cannot grant Gateway send authority.

- [x] Write a failing test for atomic original OMS hold/choice, exact replay, conflicting plan/kind, torn tail, replaced inode, uncertain fsync, restart and two writers.
- [x] Build and run `crossing_route_owner_v1` to confirm RED.
- [x] Implement the append, recovery and read-only witness contract without changing either route adapter.
- [x] Run the targeted test and commit the isolated registry slice.

### Task 2: Crossing handoff and GRO1 participation

**Files:** Create `applications/ems/include/gtrader/ems/crossing_hold_handoff_v1.hpp`, `applications/ems/src/crossing_hold_handoff_v1.cpp`; modify `applications/ems/include/gtrader/ems/durable_route_outbox_v1.hpp`, `applications/ems/src/durable_route_outbox_v1.cpp`; test `tests/crossing_hold_handoff_v1_test.cpp`.

**Interfaces:** `CrossingHoldHandoffV1::capture/read` binds original OMJ/GRK cuts, Risk admission and route, GTB V3/GIR1 internal pair, exact external stream, manifest/registry and Task 1 owner witness. New typed GRO1 enqueue and Gateway handoff require the exact OMJ choice and CRO1 witness. Legacy GRO1 entry points reject any hold with an OMJ Crossing choice; a bare `RoutePlanV1` is not a send permit.

- [x] Write RED tests for one original hold, three registered sources, GRO1 versus GRO2 conflict, changed file identity, and legitimate OMJ/GRK advancement after Unknown.
- [x] Implement a retained, fsynced handoff with historical prefix verification and current monotonic reconciliation checks.
- [x] Implement typed GRO1 participation, then run targeted tests and commit.

### Task 3: GRO2 typed Ready and Gateway claim

**Files:** Modify `applications/ems/include/gtrader/ems/gro2_frame_v1.hpp`, `applications/ems/src/gro2_frame_v1.cpp`, `applications/ems/include/gtrader/ems/gateway_claim_queue_v1.hpp`; create `applications/ems/include/gtrader/ems/crossing_gro2_route_outbox_v1.hpp`, `applications/ems/src/crossing_gro2_route_outbox_v1.cpp`; test `tests/crossing_gro2_route_outbox_v1_test.cpp`.

**Interfaces:** New GRO2 version and typed outbox take Task 2 handoff and Task 1 owner witness. `enqueue_ready` returns an existing GRO2 status; `claim_fresh/claim_recovered` return `Gro2ClaimStatusV1`. They accept no GRC1 `VerifiedRiskOmsCutV1` and never reserve OMS quantity. Queue access remains private to the typed outbox.

- [x] Write RED tests for legacy V1–V6 decoding, new Ready replay/conflict, queue backpressure, both sync failures, Unknown recovery, lost result, wrong owner and concurrent plan IDs.
- [x] Implement additive frame validation and typed Ready/Unknown claim with pre/post proof checks.
- [x] Run targeted old and new GRO2 tests and commit.

### Task 4: Ingress, joint publication and complete recovery

**Files:** Modify `applications/crossing_recovery/include/gtrader/crossing_recovery/joint_economic_handoff_v1.hpp`, `applications/crossing_recovery/src/joint_economic_handoff_v1.cpp`; create a typed Crossing GRO2 report verifier in `applications/ems`; extend `tests/crossing_external_residual_test.cpp`; update `docs/architecture/ADR-0022-CROSSING-ROUTE-PROVENANCE.md` and verification record.

**Interfaces:** Report verifier takes raw `TradeReportV1`, named external source, GRO2 Unknown evidence, handoff and owner witness; returns false on ambiguity. Joint gate takes the new route evidence and refuses publication if the historical prefix, owner choice, pair proof or current reconciliation fails.

- [x] Write RED integrated tests for wrong session/source/hold/price, raw pending, two partial fills, cancel-pending late fill, restart, replaced historical prefix and exact four-fact publication.
- [x] Implement strict admission and route-aware joint gate; run targeted tests.
- [x] Run local full Debug/Release CTest, independent review, exact-head Ubuntu/macOS Debug/Release CI, Draft PR, merge after gates, postmerge main CI, and Issue #5 evidence update.


### Completion evidence reconciliation (2026-12-09)

- PR #208 exact head `b2eb8815b30b41aaf7cdabe4103fb4a1e7456f00` delivers OMJ V9 route choice, CRO1 witness, CHH1 historical handoff, GRO2 V7 Ready/Unknown and typed claim, strict report verification, and Risk-aware joint publication. PR #206/#207 supply the durable session/source-bound GRO1 route and joint publication gate prerequisites.
- PR #208 records local macOS Debug/Release CTest at 161/161 each. Exact-head CI passed Ubuntu 24.04/macOS 15 Debug/Release (4/4): https://github.com/spafee/GTraderPlatform/actions/runs/47286900525. Independent review found a post-Unknown authority gap; the fix was re-reviewed with no remaining important finding.
- PR #208 merged at `179532bb41660c1cbbf2363397dc2447b9e734c5`; post-merge main CI passed all four configurations: https://github.com/spafee/GTraderPlatform/actions/runs/47288229715.
- Current source full macOS Debug/Release CTest passed 213/213 each. The integrated test covers original-hold uniqueness, wrong route/source/session/price, identity replacement, two partial fills, cancel-pending late fill, restart, and four-fact Position/Settlement publication. Existing generic GRO2 tests retain V1-V6 compatibility and uncertainty cases.
- Updated [the verification record](../../verification/2026-12-04-crossing-gro2-single-owner.md) and [Issue #5](https://github.com/spafee/GTraderPlatform/issues/5#issuecomment-7546185230). Broader Issue #5 acceptance and independent physical-host validation remain outstanding; no live venue or production claim is made.
