# Preallocated Risk/OMS Simulation Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Add bounded, allocation-free Risk admission and OMS external hold transitions for one offline partition using existing public domain types.

**Architecture:** A composition service in `applications/trading_sim` owns fixed Risk, OMS and command receipt tables. Preload occurs before a one-time owner bind; prepare is read-only and apply changes both tables atomically after checking the generation. It confers no send authority.

**Tech Stack:** C++20, CMake/CTest, existing `ExecutionIntentV1`, `AdmissionV1`, `oms::Order/View/ReservationView`, and `InMemoryPartitionExecutorV1`.

**Spec:** `docs/superpowers/specs/2026-11-28-preallocated-risk-oms-sim-design.md`

## Global Constraints

- Offline simulation only; no Gateway send, durable ACK, GRK1/OMJ1 compatibility claim or live order.
- Fixed capacities [1, 65536], no transition-time allocation or storage calls.
- Single owner after `seal()`; no direct concurrency with preload or another writer.
- Full combined payload is keyed by both tenant-scoped Risk and OMS command IDs.

## Review Focus

- One old Risk ID with a new OMS ID must conflict without changing lots.
- Exact retry after a first rejection must return the same rejection after capacity changes.
- A stale preparation must not mutate either economic table or receipt table.
- A full receipt table must return Backpressure without claiming a first result.
- Risk or OMS quantity arithmetic near `UINT64_MAX` must not overflow.

---

### Task 1: Fixed composition state and contract tests

**Files:**
- Create: `applications/trading_sim/include/gtrader/trading_sim/preallocated_risk_oms_v1.hpp`
- Create: `applications/trading_sim/src/preallocated_risk_oms_v1.cpp`
- Create: `tests/preallocated_risk_oms_v1_test.cpp`
- Modify: `CMakeLists.txt`

**Interfaces:**
- `PreallocatedRiskOmsV1(limit_capacity, order_capacity, admission_capacity, hold_capacity, receipt_capacity, first_token=1)`
- `bool preload_limit(risk::QuantityRiskScopeV1, std::uint64_t) noexcept`
- `bool preload_order(const oms::Order&) noexcept`
- `bool seal() noexcept`
- `PreparedRiskOmsV1 prepare(const RiskOmsCommandV1&) const noexcept`
- `RiskOmsResultV1 apply(const PreparedRiskOmsV1&) noexcept`
- Read-only `reserved_lots(scope)`, `order_view(tenant, order)`, `hold_view(tenant, reservation)`.

- [ ] Write a failing test for preload/seal, a valid intent and order, successful Risk+OMS allocation, shared lot invariants, and exact retry.
- [ ] Configure/build the target and confirm the expected missing-interface failure.
- [ ] Implement fixed tables, owner checks, prepare/apply generation, and result/receipt types.
- [ ] Run target Debug and Release tests.

### Task 2: Rejection, identity and capacity boundaries

**Files:** Modify Task 1 source and test.

- [ ] Add failing cases for invalid intent, wrong scope/revision, Risk and OMS capacity, duplicate intent, reservation collision, partial command ID reuse, exact rejected replay, full receipts/admissions/holds, token exhaustion, stale preparation, wrong thread, and overflow.
- [ ] Implement only the missing bounded logic and confirm each economic rejection leaves both lot balances unchanged.
- [ ] Test inside the partition executor callback with allocation counting and guarded storage call count; business rejection remains a handled event.
- [ ] Run target test repeatedly for concurrency-sensitive behavior.

### Task 3: Review and integration

**Files:** Task 1/2 files plus spec/plan.

- [ ] Run `git diff --check`, full local macOS Debug and Release CTest.
- [ ] Request independent review; fix Critical and Important findings.
- [ ] Commit task-owned files, push a Draft PR stacked on #74, and verify exact-head Ubuntu/macOS Debug/Release CI.
- [ ] Merge only after the authorized CI gate is green, then verify post-merge main CI and update Issue #73; otherwise keep the Draft PR and Issue open with the exact blocker.
