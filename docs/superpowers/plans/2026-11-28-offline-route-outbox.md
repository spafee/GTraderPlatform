# Offline Route Outbox Implementation Plan

> **历史记录，停止执行。** GRO1、GRO2 外发和专属验收已退役。下列步骤、命令及未勾选事项仅供追溯。参见[当前架构](../../architecture/CURRENT.md)和[交接 #337](https://github.com/spafee/GTraderPlatform/issues/337)。

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Persist validated offline route plans and prevent automatic duplicate simulator handoff after an uncertain claim.

**Architecture:** A separate single-writer append-only Outbox WAL records a full Ready plan and a later HandoffUnknown marker. The RoutePlanner writes the initial Risk route binding during enqueue; its read-only bound-plan verifier checks the Risk/OMS/source cut during claim. The marker is fsynced before the plan leaves the Outbox API.

**Tech Stack:** C++20, POSIX local files, existing Risk/OMS/GTM3/GTS1/EMS simulator, CMake/CTest.

**Spec:** `docs/superpowers/specs/2026-11-28-offline-route-outbox-design.md`

## Global Constraints

- Offline simulator only; no socket, venue ACK, automatic resend or OMS capacity release.
- Writer lock and exact file identity checks precede any mutation or returned plan.
- Full length/version/CRC/commit frames; torn tail recovery and complete corruption refusal.
- macOS/Linux Debug/Release CI and independent review before integration.

## Review Focus

- A claim fsync failure must never return a plan even if the marker survives.
- Recovered HandoffUnknown must never provide another plan.
- Stale OMS hold or an incomplete/replaced source must leave a Ready entry unclaimed.
- A reused PlanId with any changed intent/admission/route field is a conflict.
- A corrupt full frame must not be mistaken for a torn final frame.

---

### Task 1: Durable multi-plan Ready journal

**Files:** Create `applications/ems/include/gtrader/ems/durable_route_outbox_v1.hpp`, `applications/ems/src/durable_route_outbox_v1.cpp`; modify `CMakeLists.txt`; create `tests/durable_route_outbox_v1_test.cpp`.

**Interfaces:** `enqueue(plan_id,intent,admission,risk,oms,manifest,registry,sources,order_id,revision,reservation_id)` returns an Outbox result with `Ready`, `Replay`, `Conflict` or unavailable. The journal stores complete plan, intent and admission fields, and supports multiple PlanIds.

- [x] Cover strategy candidate → durable Risk/OMS hold → Ready, exact replay, changed PlanId payload conflict and restart.
- [x] Implement fixed versioned frames, writer ownership/path identity, fsync and bounded recovery; validate through `RoutePlannerV1` before writing.
- [x] Run targeted Debug test GREEN.

### Task 2: Claim and uncertain recovery

**Files:** Extend the Outbox implementation and test.

**Interfaces:** `claim(plan_id,risk,oms,manifest,registry,sources)` returns the saved `RoutePlanV1` only after an fsynced HandoffUnknown marker; `state(plan_id)` returns Ready or HandoffUnknown metadata without exposing a dispatch path.

- [x] Cover one claim, replay rejection, restart Unknown, claim fsync injection, torn tail and complete corruption.
- [x] Implement read-only claim revalidation and no automatic resend after unknown recovery.
- [x] Run targeted Debug test GREEN.

### Task 3: End-to-end offline acceptance and delivery

**Files:** Extend `tests/durable_route_outbox_v1_test.cpp` and `docs/architecture/ADR-0009-OFFLINE-RISK-ROUTE.md`.

- [x] After claim, create a simulated fill and reconcile Ingress/OMS/Risk/Position; restart and verify economic quantities and Outbox Unknown.
- [x] Test missing/replaced source, unresolved fact, stale OMS hold and Risk/OMS divergence before claim.
- [x] Run full local Debug/Release CMake/CTest and diff check; obtain independent review.
- [x] Commit, push Draft PR linked to Issue #5; verify exact-head four-matrix CI, merge under existing authorization and verify post-merge main CI.

**Completion evidence (2026-12-09 audit):** PR [#57](https://github.com/spafee/GTraderPlatform/pull/57), head `d3f89e9e687b28a3cf10a7661f287137d8564ed8`, merged at `1235fbff9c1f7117cc64c3fc0fb4633ebba37145`. The PR records local macOS Debug/Release CTest 41/41 each and independent review with no remaining Critical/Important findings. Exact-head push/PR Ubuntu/macOS Debug/Release CI passed, and post-merge main run `46098142538` passed all four jobs. Issue #5 evidence and offline scope are recorded at https://github.com/spafee/GTraderPlatform/issues/5#issuecomment-7547092436.
