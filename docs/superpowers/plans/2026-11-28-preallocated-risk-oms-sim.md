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

- [x] Write a failing test for preload/seal, a valid intent and order, successful Risk+OMS allocation, shared lot invariants, and exact retry.
- [x] Confirm the missing-interface failure. The original build output was not retained; PR #75's test source was retrospectively compiled against its first-parent baseline `9abad2e9c9df256c4004086c6332ab7db85f3104` and failed because `gtrader/trading_sim/preallocated_risk_oms_v1.hpp` did not exist.
- [x] Implement fixed tables, owner checks, prepare/apply generation, and result/receipt types.
- [x] Run target Debug and Release tests.

### Task 2: Rejection, identity and capacity boundaries

**Files:** Modify Task 1 source and test.

- [x] Add failing cases for invalid intent, wrong scope/revision, Risk and OMS capacity, duplicate intent, reservation collision, partial command ID reuse, exact rejected replay, full receipts/admissions/holds, token exhaustion, stale preparation, wrong thread, and overflow.
- [x] Implement only the missing bounded logic and confirm each economic rejection leaves both lot balances unchanged.
- [x] Test inside the partition executor callback with allocation counting and guarded storage call count; business rejection remains a handled event.
- [x] Run target test repeatedly for concurrency-sensitive behavior.

### Task 3: Review and integration

**Files:** Task 1/2 files plus spec/plan.

- [x] Run `git diff --check`, full local macOS Debug and Release CTest.
- [x] Request independent review; fix Critical and Important findings.
- [x] Commit task-owned files, push a Draft PR stacked on #74, and verify exact-head Ubuntu/macOS Debug/Release CI.
- [x] Merge only after the authorized CI gate is green, then verify post-merge main CI and update Issue #73; otherwise keep the Draft PR and Issue open with the exact blocker.

**Completion evidence (2026-12-09 audit):** PR [#75](https://github.com/spafee/GTraderPlatform/pull/75), head `4d3ad2ee913cb734965a7bd346e469b0c2eec249`, merged into PR #74's branch at `c707629970a5eb35b880d9b7fd1d217a36b661a0`; the combined implementation merged to main in PR [#74](https://github.com/spafee/GTraderPlatform/pull/74) at `2e9c3b0d452f315a94b5a89e212a872a53a8f6df`. PR #75 records local Debug/Release CTest 50/50 each, 50 repeated target runs, allocation-free fresh apply and independent review fixing the generation race. PR #75 exact-head push/PR CI, PR #74 combined-tree push/PR CI, and post-merge main run `46151213644` all passed Ubuntu/macOS Debug/Release. Issue #73 was updated at https://github.com/spafee/GTraderPlatform/issues/73#issuecomment-7240222959 while open; it was later closed on 2026-12-02 and was not reopened. Scope remains volatile offline simulation without durable ACK/send authority. The original missing-interface output was not preserved; a pre-implementation failure was reproduced as documented below.

**Historical RED reproduction (2026-12-09):** PR #75's test source was compiled with `c++ -std=c++20 -fsyntax-only` against first-parent baseline `9abad2e9c9df256c4004086c6332ab7db85f3104`; it failed at the expected missing `preallocated_risk_oms_v1.hpp` interface. This is a retrospective baseline reproduction, not the original build log.
