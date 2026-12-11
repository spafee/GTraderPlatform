# GRO2 Route Session Binding Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Bind a simulated Gateway session to a durable GRO2 route plan before `Unknown`, and resolve only an exact session-bound Unknown for execution reconciliation.

**Architecture:** GRO2 V2 reuses the fixed 404-byte frame but puts the expected session ID in reserved field 46 and writes header version 2. The WAL retains mixed V1/V2 recovery and writes an Unknown frame in the same version as its Ready. The direct GRC1 Outbox carries the expected session through Ready, claim, queue publication, and typed Unknown lookup; V1 remains readable but cannot satisfy the bound lookup.

**Tech Stack:** C++20, CMake, CTest, GRO2 WAL, existing GRC1 Outbox and simulated Gateway.

**Spec:** `docs/superpowers/specs/2026-11-29-execution-projection-reconciliation-design.md`, runtime flow step 2 and delivery step 2.

## Global Constraints

- Offline simulated Gateway only. `Unknown` means uncertain handoff, never venue ACK or send authority.
- Keep V1 bytes, size and legacy recovery unchanged; reject unknown versions and V2 Ready without a nonzero session.
- Store the session in the durable Ready before any V2 claim; failed Unknown sync must leave the Gateway queue unpublished.
- Exact route scope includes plan, tenant, account, order/revision, reservation, venue, instrument, side, quantity, risk token and expected session.
- A Ready-only or V1 route cannot yield a session-bound Unknown lookup.

## Review Focus

- A changed session on an existing plan must conflict, not replay.
- A V2 Unknown frame with the wrong version must make WAL recovery corrupt.
- Changed session on recovered Ready must not publish Gateway claim.
- A V1 Unknown must remain readable but never acquire V2 session authority.
- Simulated fill with the wrong session must be unavailable before Ingress.

---

### Task 1: Versioned GRO2 frame and WAL

**Files:**
- Modify: `applications/ems/include/gtrader/ems/gro2_frame_v1.hpp`
- Modify: `applications/ems/src/gro2_frame_v1.cpp`
- Modify: `applications/ems/src/gro2_wal_v1.cpp`
- Test: `tests/gro2_frame_v1_test.cpp`, `tests/gro2_wal_v1_test.cpp`

**Interfaces:**
- `Gro2RecordV1` gains `std::uint16_t version{1}`; V2 Ready requires `fields[46] != 0`, `fields[47] == 0`.
- `Gro2WalV1::append_unknown(plan_id)` writes the Ready version; `append_ready` replays only if both version and fields match.

- [x] Write tests for V1 header compatibility, V2 roundtrip/session validation, unknown version and changed reserved field rejection, mixed WAL recovery, wrong-version Unknown corruption, and changed-session conflict.
- [x] Run targeted build and observe missing `Gro2RecordV1::version` compilation failure.
- [x] Implement V2 encode/decode and version-aware WAL replay/Unknown.
- [x] Run targeted tests: frame and WAL 2/2 passed in Debug.
- [x] Run full Debug build and CTest: 58/58 passed on AppleClang 21; commit Task 1 files.

### Task 2: Direct Outbox and simulated Gateway binding

**Files:**
- Modify: `applications/ems/include/gtrader/ems/route_planner_v1.hpp`
- Modify: `applications/ems/include/gtrader/ems/durable_grc1_route_outbox_v1.hpp`
- Modify: `applications/ems/src/durable_grc1_route_outbox_v1.cpp`
- Modify: `applications/ems/include/gtrader/ems/gateway_claim_queue_v1.hpp`
- Modify: `applications/ems/src/gateway_claim_queue_v1.cpp`
- Modify: `applications/ems/include/gtrader/ems/async_grc1_outbox_worker_v1.hpp`
- Modify: `applications/ems/src/async_grc1_outbox_worker_v1.cpp`
- Modify: `applications/gateway_sim/include/gtrader/gateway_sim/async_simulated_gateway_v1.hpp`
- Modify: `applications/gateway_sim/src/async_simulated_gateway_v1.cpp`
- Modify: `applications/gateway_sim/src/simulated_gateway_v1.cpp`
- Test: `tests/durable_grc1_route_outbox_v1_test.cpp`, `tests/async_grc1_outbox_gateway_v1_test.cpp`

**Interfaces:**
- `RoutePlanV1` gains `expected_venue_session_id{}` with zero retaining V1 simulation behavior.
- Direct `enqueue_ready`, `claim_fresh`, and `claim_recovered` gain a final optional `expected_venue_session_id` argument; nonzero selects GRO2 V2 and must match the persisted Ready exactly.
- `DurableGrc1RouteOutboxV1::session_bound_unknown_plan(plan_id)` returns `std::optional<RoutePlanV1>` only for a healthy V2 Unknown.
- `GatewayClaimQueueV1::bind_consumer(session_id=0)` permits V1 plans under legacy zero but leaves mismatched V2 plans queued; `AsyncSimulatedGatewayV1` binds its configured session and stops without draining an ineligible head.
- `AsyncGrc1OutboxWorkerV1::submit_fresh/submit_recovered` carry a final expected session ID through their preallocated request to direct Outbox methods; zero preserves V1 fixtures.
- `SimulatedGatewayV1::fill` rejects a session different from a nonzero `plan.expected_venue_session_id`.

- [x] Add direct-Outbox tests: session-bound Ready is not resolvable, mismatched claim cannot publish, exact claim publishes with the bound session, restart resolves only its Unknown, V1 Unknown remains unresolvable, wrong-session Gateway retains the claim, and simulated fill rejects mismatched session.
- [x] Run targeted build and observe missing Outbox API and Async Gateway constructor failures.
- [x] Thread the binding through validated Ready record, persisted comparison, queue plan, typed Unknown lookup, Gateway consumer gate and simulated fill.
- [x] Run direct Outbox targeted CTest: 1/1 passed in Debug.
- [x] Carry the session through Async Outbox submissions and verify its published plan and persisted V2 Unknown; targeted test first failed on the missing API and then passed.
- [x] Run full local AppleClang 21 Debug/Release builds and CTest: 58/58 passed in each configuration.
- [x] Commit Task 2 files, obtain independent read-only review, exact-head four-matrix CI, merge, and post-merge main CI.

**Completion evidence (2026-12-09 audit):** PR [#83](https://github.com/spafee/GTraderPlatform/pull/83), reviewed head `1200265fcb0adcbb402617e119cef3c1a27f1352`, merged at `0097b5dc1c57b446273a6144f18110fc195afd1c`. The PR records local Debug/Release full CTest 58/58 each and an independent read-only review with no remaining Critical/Important finding. Exact-head push/PR CI passed Ubuntu/macOS Debug/Release, and post-merge main run `46201661360` passed all four jobs. The PR explicitly leaves nonempty Ingress source integration, shared storage ownership, complete Unknown enumeration and owner Risk/OMS/Position reconciliation for later #73 slices; this plan makes no claim that those boundaries are complete.

Nonempty Ingress source validation and owner projection reconciliation remain later #73 slices; this plan does not claim their acceptance.
