# Retryable Partition Drain Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Let a partition retain its head event on temporary async request-ring backpressure without faulting or applying business state.

**Architecture:** Keep V1 drain semantics stable. Add a V2 prepare outcome with Ready, RetryLater and Fatal; only Ready invokes the existing infallible commit callback. Expose immutable prepared Risk/OMS metadata for a later GRC1 worker request.

**Tech Stack:** C++20, CMake/CTest, existing `InMemoryPartitionExecutorV1` and `PreallocatedRiskOmsV1`.

**Spec:** `docs/superpowers/specs/2026-11-28-async-journal-commit-gate-design.md`

## Global Constraints

- No file/database/network calls or waits on the partition owner hot path.
- RetryLater retains queue head and sequence without fault; Fatal retains head and latches fault.
- V1 callback and status values remain compatible; new V2 values append to enums.
- `commit` remains noexcept and infallible; no economic state is applied before a future durable ACK.

## Review Focus

- RetryLater repeated many times must never consume or duplicate an event.
- A V2 callback must not publish a request in prepare and then return RetryLater.
- Invalid callback or wrong owner must not enter the hot scope or move queue state.
- A prepared rejection with valid IDs must expose recordable true, no token.
- A Ready preparation must expose its exact prospective token, including near token exhaustion.

---

### Task 1: Retryable executor drain

**Files:**
- Modify: `runtime/include/gtrader/runtime/in_memory_partition_executor_v1.hpp`
- Modify: `runtime/src/in_memory_partition_executor_v1.cpp`
- Modify: `tests/in_memory_partition_executor_v1_test.cpp`

**Interfaces:**
- `enum class PartitionPrepareStatusV2 { Ready, RetryLater, Fatal }`
- `struct PartitionTransitionV2 { void* context; PartitionPrepareStatusV2 (*prepare)(void*, const EventEnvelopeV1&) noexcept; void (*commit)(void*, const EventEnvelopeV1&) noexcept; }`
- `PartitionDrainStatusV1::Backpressure` appended; `drain_one_v2(PartitionTransitionV2) noexcept`.

- [x] Add failing test for retry, FIFO retention, repeated retry, eventual commit and Fatal latch.
- [x] Build target to confirm missing V2 interface.
- [x] Implement V2 path with same SPSC publication and hot scope as V1; leave V1 unchanged.
- [x] Run target Debug/Release and repeat target.

### Task 2: Prepared Risk/OMS metadata

**Files:**
- Modify: `applications/trading_sim/include/gtrader/trading_sim/preallocated_risk_oms_v1.hpp`
- Modify: `applications/trading_sim/src/preallocated_risk_oms_v1.cpp`
- Modify: `tests/preallocated_risk_oms_v1_test.cpp`

**Interfaces:**
- `PreparedRiskOmsV1::recordable() const noexcept -> bool`
- `PreparedRiskOmsV1::prospective_token() const noexcept -> std::optional<std::uint64_t>`

- [x] Add failing tests for Ready, recordable rejection, Backpressure, Replay, wrong thread and token exhaustion metadata.
- [x] Implement read-only accessors and set the prospective token during owner preparation only.
- [x] Run target Debug/Release tests.

### Task 3: Integration evidence

**Files:** Task 1/2 files plus this plan and design.

- [x] Test a V2 callback that returns RetryLater while a simulated request slot is unavailable, then publishes exactly once in commit; no business apply.
- [x] Run `git diff --check`, full local Debug/Release CTest and independent review.
- [x] Commit only task-owned files; push Draft PR referencing #73; require exact-head Ubuntu/macOS Debug/Release CI before merge.
- [x] After authorized merge, verify main CI and update Issue #73; keep it open for worker, gate, Outbox/Gateway, recovery, tracing and performance.

**Completion evidence (2026-12-09 audit):** PR [#76](https://github.com/spafee/GTraderPlatform/pull/76), reviewed head `7fa5a21cda29a7e479eabb6cef1d1f6629847cd9`, merged at `0d78d3844c68d13149b00f2cd5916d39fb53a75a`. PR and push workflows each passed Ubuntu/macOS Debug/Release; the PR records local Debug/Release CTest 50/50 and an independent read-only review with no remaining Critical/Important findings. Post-merge main run `46152845204` passed all four jobs. Issue #73 comment `https://github.com/spafee/GTraderPlatform/issues/73#issuecomment-7240445689` records the merge and follow-up scope while the issue was open; Issue #73 was later closed on 2026-12-02 and was not reopened.
