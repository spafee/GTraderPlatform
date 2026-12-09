# Dual Execution Durable Parallel Validation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Verify two independent Execution partitions run their full simulated durable route chains concurrently in one Host Group and recover without cross-partition effects or duplicate Unknown publication.

**Architecture:** Add a focused mode to the existing GRC2 route fixture, reusing its durable owner and recovery helpers while giving each Execution partition an independent source registry/manifest, journals, Risk/OMS state, route plan and Gateway queue. Register both as Execution owners in one `TradingApplicationHostGroupV1`; pause the second storage worker at the durable Unknown Gateway publication barrier.

**Tech Stack:** C++20, CMake/CTest, existing Execution Projection and Runtime Host Group fixtures.

**Spec:** [Dual Execution durable parallel validation](../specs/2026-12-09-dual-execution-durable-parallel-design.md).

## Global Constraints

- Offline/simulated only; no venue connection, order, funds command or venue-acknowledgement claim.
- No production behavior, journal format, or durability contract changes.
- Each partition owns distinct Ingress, GRC1/GRC2, GQD1/GRF1, GRO2, Risk/OMS and Gateway state.
- A failure in either partition fails acceptance; no cross-partition fallback or shared economic state.
- Unknown remains durable and is never automatically retried after restart.

## Review Focus

- Partition key, source identity or route path accidentally shared: assert independent identities and distinct persistent paths.
- Slow worker causes head-of-line blocking in the other partition: hold partition 10 at the durable Unknown publication barrier and require partition 7 to durably complete.
- One partition's fill mutates the other's Risk/OMS/Position: snapshot both states before and after each completion.
- Restart reclaims or republishes Unknown: inspect both recovered GRO2 records and assert zero Gateway publications after recovery.
- Overlap comes from controller timing only: record per-owner thread identity and owner-side command submit/completion windows.

### Task 1: Independent durable partition fixture

**Files:**
- Modify: `tests/grc2_route_outbox_v1_test.cpp`
- Modify: `CMakeLists.txt`

- [x] Add a focused scenario and CTest entry for two Execution owner contexts with distinct source streams, GRC1/GRC2 bindings, Risk/OMS state, route evidence, GRO2 paths and Gateway queues.
- [ ] Run the focused CTest and confirm it fails on the missing dual-owner scenario/acceptance assertions. (Not run before implementation.)
- [x] Implement fixture setup using existing durable owner and route helpers without changing production code.
- [x] Run the focused Debug test and confirm both owners start and their partition identities remain distinct.

### Task 2: Same-HostGroup parallel durable execution

**Files:**
- Modify: `tests/grc2_route_outbox_v1_test.cpp`

- [x] Register both Execution owners in one Host Group; concurrently submit one command per partition and require distinct owner threads plus overlapping owner-side submit/completion intervals.
- [x] Pause partition 10's storage worker at the durable Unknown Gateway publication barrier; require partition 7 to finish while partition 10 remains at Position 0, reservation 4 and zero Gateway claims.
- [x] Resume partition 10; require its full route chain to complete and verify isolated Risk/OMS/Position quantities and distinct route plan IDs.
- [x] Run the focused dual-owner Debug CTest 10 times.
- [x] Run full Debug CTest (214/214).
- [x] Run full Release CTest (214/214).

### Task 3: Independent restart and final evidence

**Files:**
- Modify: `tests/grc2_route_outbox_v1_test.cpp`
- Add: `docs/verification/2026-12-09-dual-execution-durable-parallel/README.md`

- [x] Stop both owners, recover each from its own durable paths and assert exact economic state, Unknown route status and no extra Gateway claim or handoff.
- [x] Run full local Debug/Release CTest and `git diff --check`.
- [x] Record source revision, binary SHA, host/build mode, per-owner thread/timing, durable identity/path separation and recovery results in the verification README.
- [ ] Verify exact-head Ubuntu/macOS Debug/Release CI after pushing this change; keep PR Draft and report any runner queue or failure accurately.
