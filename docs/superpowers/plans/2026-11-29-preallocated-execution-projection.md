# Preallocated Execution Projection Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Apply a classified simulated trade to preallocated Risk, OMS, and signed Position state on one owner thread.

**Architecture:** Extend the existing volatile `PreallocatedRiskOmsV1` authority with fixed execution and Position slots and a prepare/apply trade transition. The transition validates a persisted route binding supplied as a value and changes all three views together. Freeze GRC1 admission and route authority after the first fill, while a nonblocking claim lease prevents an Outbox publication from crossing that freeze, until GRC2 causal replay is implemented.

**Tech Stack:** C++20 as built by this repository's CMake targets, CTest, existing `TradeReportV1` and `HotPathIoScopeV1`.

**Spec:** `docs/superpowers/specs/2026-11-29-execution-projection-reconciliation-design.md`, delivery step 1 and GRC1 freeze paragraph.

## Global Constraints

- This is offline simulation only; no production Gateway, live order, or durable business authority follows from the in-memory result.
- Reuse `TradeReportV1`, `oms::Order`, `oms::ReservationView`, and `risk::AdmissionV1`; do not add a duplicate domain schema.
- Owner callback performs no allocation, storage I/O, or durability wait.
- Existing GRC1 record codes and preload fingerprints remain unchanged for instances without fill capacity.
- A GRC1 admission prepared before a fill must be quiescent before the fill is applied; no GRC1 append or fresh claim is authorized afterward.

## Review Focus

- Same execution identity with changed price or event metadata must report conflict without a second fill (Task 1).
- `INT64_MIN` Position sell overflow must reject before changing Risk or OMS (Task 1).
- Wrong plan, venue session, or admission token must reject without touching any view (Task 1).
- Full execution or Position capacity must reject the new identity without partial state (Task 1).
- A previously issued GRC1 cut must lose fresh operational authority after the first fill (Task 2).
- An Outbox claim paused after final validation must finish before the first fill, or be rejected before it begins (Task 3).

---

### Task 1: Owner-only preallocated trade transition

**Files:**
- Modify: `applications/trading_sim/include/gtrader/trading_sim/preallocated_risk_oms_v1.hpp`
- Modify: `applications/trading_sim/src/preallocated_risk_oms_v1.cpp`
- Test: `tests/preallocated_risk_oms_v1_test.cpp`

**Interfaces:**
- Consumes: `execution::TradeReportV1`, `risk::AdmissionV1`, and existing sealed `PreallocatedRiskOmsV1` state.
- Produces: `BoundTradeV1{report,route_plan_id,expected_venue_session_id,risk_token,reservation_id}`, `PreparedTradeV1`, `TradeApplyStatusV1`, `prepare_trade(const BoundTradeV1&) const noexcept`, `apply_trade(const PreparedTradeV1&) noexcept`, `position_lots(tenant,account,instrument) const noexcept`, and `grc1_compatible() const noexcept`.
- Add trailing optional constructor capacities `execution_capacity=0,position_capacity=0`; both must be nonzero together for fills.

- [x] **Step 1: Write the failing tests.** Extend `preallocated_risk_oms_v1_test.cpp` with one admitted buy of 4 lots and a matching 2-lot report: expect `Applied`, Risk 2, OMS external 2/executed 2, hold 2, Position +2. Repeat exact report and expect `Replay` with unchanged views. Change price with the same execution identity and expect `IdempotencyConflict`. Add a sell report resulting in Position -2 in a separately preloaded state. Assert `ScopeMismatch` for wrong plan/session/token, `Overfill` for quantity 5, `Backpressure` for exhausted fixed slots, `ArithmeticOverflow` for signed Position overflow, `WrongThread` off owner, and `StalePrepared` after another apply. Count global allocations and guarded storage calls around prepare/apply; both remain zero.
- [x] **Step 2: Verify the test fails.** Run `cmake --build /tmp/gtrader-p04-debug-20261129 --target gtrader_preallocated_risk_oms_v1_test -j 4`; expect missing trade API compile errors.
- [x] **Step 3: Implement the transition.** Use fixed vectors allocated in the constructor. During prepare, compare the full normalized report for duplicate execution identity `(tenant,venue,session,execution_id)`; verify envelope, correlation to route plan, expected session, admission token, order/revision/account/venue/instrument/side, open external hold, Risk liability, and capacity. Check signed Position arithmetic before mutation. During apply, compare owner and generation, then change Risk reserved, OMS external/executed/hold, Position lots, and store the execution receipt without failure points. Append `RiskOmsStatusV1::CausalCutRequired=17` only if a persistent status is needed; never change existing values. Mark GRC1 incompatible after a successful fill.
- [x] **Step 4: Verify the test passes.** Run `cmake --build /tmp/gtrader-p04-debug-20261129 --target gtrader_preallocated_risk_oms_v1_test -j 4 && ctest --test-dir /tmp/gtrader-p04-debug-20261129 -R preallocated_risk_oms_v1 --output-on-failure`; expect the target and test to pass.
- [x] **Step 5: Commit.** Stage only the three Task 1 files and commit `feat: apply preallocated simulated trade projection`.

### Task 2: Freeze legacy GRC1 authority after fill

**Files:**
- Modify: `applications/trading_sim/include/gtrader/trading_sim/commit_gate_v1.hpp`
- Modify: `applications/trading_sim/src/commit_gate_v1.cpp`
- Modify: `applications/trading_sim/include/gtrader/trading_sim/preallocated_risk_oms_v1.hpp`
- Modify: `applications/trading_sim/src/preallocated_risk_oms_v1.cpp`
- Test: `tests/commit_gate_v1_test.cpp`
- Test: `tests/preallocated_risk_oms_v1_test.cpp`

**Interfaces:**
- Consumes: Task 1 `PreallocatedRiskOmsV1::grc1_compatible() const noexcept`.
- Produces: `CommitGateV1::quiescent() const noexcept`, false `operational()`/`operational_for(...)` and `Unrecordable` submission with `CausalCutRequired` after a fill; `TradeApplyStatusV1::Grc1Pending` while a reserved GRC1 request remains unresolved; no GRC1 reserve/publish call after freeze.

- [x] **Step 1: Write the failing gate test.** Initialize gate and create a durable admitted cut; settle its ACK, assert `quiescent()`. Exercise a pending request and assert `quiescent()==false`, `prepare_trade` and `apply_trade` return `Grc1Pending` before its ACK, and all views stay unchanged. Apply a matching first fill after settling the ACK. Then assert the old cut has no `operational_for` authority, `submit(new_command)` is `Unrecordable` with `CausalCutRequired`, and the worker has no new GRC1 reservation.
- [x] **Step 2: Verify failure.** Build the gate test target; expect missing `quiescent()` or unchanged authority assertions.
- [x] **Step 3: Implement the freeze.** `quiescent()` requires initialized owner, no pending request, and healthy port. The gate sets a state-owned pending flag after reserve and clears it only after validated ACK and owner apply. `prepare_trade` and `apply_trade` reject a new fill while pending. `prepare_submission` checks `grc1_compatible()` before reserve. `operational()` also checks compatibility; `poll()` remains able to consume an already published ACK. Route a post-fill submission to the append-only status without faulting the gate.
- [x] **Step 4: Verify pass and broad regression.** Run the exact gate test, then `ctest --test-dir /tmp/gtrader-p04-debug-20261129 --output-on-failure`; expect 57/57 or the updated count with all passing.
- [x] **Step 5: Commit.** Stage only Task 2 files and its test; commit `fix: freeze GRC1 admission after simulated fill`.

### Task 3: Close Outbox validation-to-publication race

**Files:**
- Modify: `applications/trading_sim/include/gtrader/trading_sim/preallocated_risk_oms_v1.hpp`
- Modify: `applications/trading_sim/src/preallocated_risk_oms_v1.cpp`
- Modify: `applications/trading_sim/include/gtrader/trading_sim/commit_gate_v1.hpp`
- Modify: `applications/trading_sim/src/commit_gate_v1.cpp`
- Modify: `applications/ems/include/gtrader/ems/durable_grc1_route_outbox_v1.hpp`
- Modify: `applications/ems/src/durable_grc1_route_outbox_v1.cpp`
- Modify: `applications/ems/include/gtrader/ems/async_grc1_outbox_worker_v1.hpp`
- Modify: `applications/ems/src/async_grc1_outbox_worker_v1.cpp`
- Test: `tests/async_grc1_outbox_gateway_v1_test.cpp`

**Interfaces:**
- Consumes: Task 2 GRC1 cut validation and owner-only `apply_trade`.
- Produces: move-only `RouteClaimLeaseV1`, `CommitGateV1::try_route_claim(cut|receipt) const noexcept`, `TradeApplyStatusV1::ClaimInFlight`, and optional Outbox test pause hooks immediately before Gateway publication.

- [x] **Step 1: Write a failing deterministic interleaving test.** Pause the Outbox worker after its last GRC1 check and before Gateway publication; have owner call `apply_trade`, expect `ClaimInFlight`, no Risk/OMS/Position change, then release the worker and expect one claim. Retry the same prepared fill, expect `Applied`, then expect a new claim from the old cut to be `Unavailable`.
- [x] **Step 2: Verify the test fails.** Run `cmake --build /tmp/gtrader-p04-debug-20261129 --target gtrader_async_grc1_outbox_gateway_v1_test -j 4 && ctest --test-dir /tmp/gtrader-p04-debug-20261129 -R async_grc1_outbox_gateway_v1 --output-on-failure`; observed assertion failure at the expected `ClaimInFlight` line before implementation.
- [x] **Step 3: Implement the atomic transition.** A single 32-bit atomic holds the permanent frozen bit and in-flight lease count. Gate acquires a move-only lease only for an operational exact cut/receipt. Both Outbox claim paths hold the lease through `GatewayClaimQueueV1::publish_reserved()` or cancellation. Owner `apply_trade` CAS-freezes from zero before releasing Risk liability; a nonzero lease count returns `ClaimInFlight` without mutation.
- [x] **Step 4: Verify the deterministic test passes.** Run the same target and CTest command; expect pass. Then run full Debug/Release CTest after rebuilding both configurations.
- [x] **Step 5: Commit.** Stage only the Task 3 files and this plan/spec update; commit `fix: serialize GRC1 claim with first fill`.
