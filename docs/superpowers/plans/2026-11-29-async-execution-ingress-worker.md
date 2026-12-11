# Async Execution Ingress Worker Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Move durable trade and declared non-economic Ingress commits off the partition owner and return typed classified receipts.

**Architecture:** A single background thread opens one expected-identity GTW WAL and owns its `ExecutionIngressJournal` for its lifetime. The partition owner copies reports into a bounded SPSC request ring and polls a bounded completion ring; only `BusinessApplied` or `ClassifiedNoEconomic` receipts carry the exact classified WAL prefix. Startup exposes an immutable, ordered snapshot of recovered classified records for later owner replay.

**Tech Stack:** C++20, CMake, CTest, existing `ExecutionIngressJournal`, `TradeReportV1`, `IngressClassifiedPrefixCutV1`.

**Spec:** `docs/superpowers/specs/2026-11-29-execution-projection-reconciliation-design.md`, runtime flow steps 1 and 6.

## Global Constraints

- Offline simulated Gateway reports only. This worker is not a route or send authority.
- `TransportAccepted` only means ring ownership; it is never a durability or business ACK.
- One worker owns one writer-locked, expected-file-identity GTW source; do not open a second writer for Outbox validation.
- Owner submit and poll perform no storage I/O, allocation, or durability wait.
- Completion must retain the original report, source stream/file identity, and classified prefix only when business apply succeeded.
- Exact duplicates do not trigger another owner economic transition; changed payload and source gaps fail closed.
- Unsupported cancel/correction recovery is unavailable, not silently treated as non-economic.

## Review Focus

- A durable write followed by failed Fact Ledger apply must never emit `BusinessApplied` (Task 1).
- A replayed report after a lost completion must not be presented as a new owner fill (Task 1).
- A full completion ring must backpressure the worker without dropping an accepted report (Task 2).
- A stop racing submission must identify accepted requests lacking completion (Task 2).
- A recovered WAL with unsupported cancel/correction state must fail startup rather than yield a partial projection (Task 2).

---

### Task 1: Typed background commit and classified receipt

**Files:**
- Create: `applications/execution_ingress/include/gtrader/execution/async_ingress_worker_v1.hpp`
- Create: `applications/execution_ingress/src/async_ingress_worker_v1.cpp`
- Modify: `CMakeLists.txt`
- Test: `tests/async_ingress_worker_v1_test.cpp`

**Interfaces:**
- Consumes: an existing GTW path, `IngressStreamV1`, expected `IngressFileIdentityV1`, `TradeReportV1` or `EventEnvelopeV1`.
- Produces: `AsyncIngressWorkerV1(path,stream,expected_file,request_capacity,completion_capacity,recovery_capacity,hooks={})`, `start()`, `bind_owner()`, `try_submit_trade(report) noexcept`, `try_submit_non_economic(envelope) noexcept`, `try_poll() noexcept`, and `stop() noexcept`.
- `AsyncIngressCompletionV1` contains request identity, original report/envelope, `IngressAppendResult`, `AsyncIngressCompletionStatusV1`, and optional `AsyncIngressSourceCutV1{stream,file,prefix}`. Only `BusinessApplied` and `ClassifiedNoEconomic` may carry a cut.

- [x] Create tests for business receipt, replay, conflict, gap, non-economic classification, and fsync failure.
- [x] Implement preallocated owner rings and a background `ExecutionIngressJournal` writer with typed classified receipts. The owner can distinguish durable-but-unapplied from a business application; `stop()` lists accepted IDs whose completion the owner has not polled.
- [x] Build and run `ctest -R async_ingress_worker_v1` in Debug; 1/1 passed on 2026-11-29.

### Task 2: Recovery, bounded shutdown, and owner isolation

**Files:**
- Modify: `applications/execution_ingress/include/gtrader/execution/async_ingress_worker_v1.hpp`
- Modify: `applications/execution_ingress/src/async_ingress_worker_v1.cpp`
- Test: `tests/async_ingress_worker_v1_test.cpp`

**Interfaces:**
- Consumes: Task 1 worker and WAL source identity.
- Produces: immutable `recovered() const noexcept` span of sequence-ordered `RecoveredIngressEventV1`, optional `recovered_cut() const noexcept`, `unresolved_event_ids() const noexcept` after `stop()`, and explicit startup status for unsupported/over-capacity source state.

- [x] Add recovery, wrong-thread, source-identity, capacity, backpressure, stop, durable-before-apply restart, unsupported-source, and sync-failure tests. Review follow-up covers rejected stale trade with no phantom replay, unpolled completion at stop, and durable-but-unapplied business conflict.
- [x] Publish an immutable recovered snapshot before `Ready`; reject unsupported or inconsistent source state. Stop closes submission, joins the worker, and returns IDs accepted without owner-observed completion.
- [x] Run full local Debug and Release CMake builds and CTest: 58/58 passed in each configuration on AppleClang 21, 2026-11-29.
- [x] Commit the isolated worker slice, obtain independent review, and run exact-head Ubuntu/macOS Debug/Release CI before integration.

This slice provides a worker contract only. Projection/route integration, live Gateway adaptation, and production readiness remain outside its acceptance.

**Completion evidence (2026-12-09 audit):** PR [#82](https://github.com/spafee/GTraderPlatform/pull/82), reviewed head `385432d82bba0376437783f9285c0c2dbb73a973`, merged at `e883aee308f29ff6d223a34fb7392cca4e66ee71`. The PR records local Debug/Release CTest 58/58 after reviewer fixes and an independent read-only review with no remaining Critical/Important issue. Exact-head push and PR CI each passed Ubuntu/macOS Debug/Release; post-merge main run `46176514728` passed. The contract remains limited to offline/simulated reports; projection/route integration and production readiness were follow-on work, not part of this plan's acceptance.
