# In-memory Partition Executor Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Establish a bounded, allocation-free hot-loop runtime primitive with one partition owner and an injectable storage I/O guard.

**Architecture:** A preallocated power-of-two SPSC ring accepts contiguous `EventEnvelopeV1` messages for one tenant/partition/producer. The owner drains FIFO through noexcept prepare/commit function pointers; failed prepare retains the head and latches Faulted. A thread-local scope and injected storage port reject test storage calls from owner callbacks.

**Tech Stack:** C++20, `std::atomic`, CMake, CTest, macOS and Ubuntu.

**Spec:** `docs/superpowers/specs/2026-11-28-in-memory-partition-executor-design.md`

## Global Constraints

- Offline runtime primitive only; no Risk/OMS/Gateway integration or durable ACK claim.
- Capacity is a power of two from 2 through 65536, preallocated before hot-loop calls.
- One registered producer thread, one registered owner thread, one tenant/partition.
- No storage syscall tracing claim; only injected guarded-port evidence in this slice.

## Review Focus

- SPSC release/acquire ordering under producer/owner concurrency.
- Queue-full retry does not consume producer sequence.
- `UINT64_MAX` sequence exhaustion does not wrap to sequence zero.
- Failed prepare leaves the head event and latches fault across threads.
- Storage attempt inside hot-path scope is blocked before downstream call.

---

### Task 1: Bounded partition executor

**Files:** Create `runtime/include/gtrader/runtime/in_memory_partition_executor_v1.hpp`, `runtime/src/in_memory_partition_executor_v1.cpp`, `tests/in_memory_partition_executor_v1_test.cpp`; modify `CMakeLists.txt`.

- [x] Write failing tests for capacity validation, FIFO, sequence gap/duplicate/exhaustion, partition mismatch, backpressure retry and wrong-thread calls.
- [x] Implement preallocated ring, one-time thread binding, SPSC release/acquire head/tail and explicit submission/drain statuses.
- [x] Test failed prepare retaining head and atomic Faulted; verify fixed callbacks do not allocate in submit/drain.
- [x] Run targeted test and commit.

### Task 2: Hot-path I/O guard

**Files:** Create `runtime/include/gtrader/runtime/hot_path_io_guard_v1.hpp`, `runtime/src/hot_path_io_guard_v1.cpp`; extend executor and test; modify `CMakeLists.txt`.

- [x] Write failing test for one forbidden storage attempt inside owner callback, zero downstream calls, and permitted background call outside scope.
- [x] Implement thread-local scope and guarded injected port; scope only the owner callback.
- [x] Run targeted and full local Debug/Release CTest and commit.

### Task 3: Review and integration

**Files:** Task-owned docs/code/tests only.

- [x] Independent review and fix important findings.
- [x] Push Draft PR linked to #73; verify exact-head Ubuntu/macOS Debug/Release CI.
- [x] Merge at reviewed exact HEAD under existing authorization; verify post-merge main CI.
- [x] Update #73 with evidence and remaining syscall-trace, business-state, ACK and recovery gaps.

**Completion evidence (2026-12-09 audit):** Preallocated Risk/OMS state was delivered in PR [#75](https://github.com/spafee/GTraderPlatform/pull/75) and integrated with the bounded executor and hot-path guard in PR [#74](https://github.com/spafee/GTraderPlatform/pull/74), merged at `2e9c3b0d452f315a94b5a89e212a872a53a8f6df`. PR #75 records exact local Debug/Release CTest 50/50 each, 50 targeted repetitions and independent review fixing the generation race; the combined PR #74 tree records independent review and full CTest 50/50 each. Exact-head push/PR matrices for both changes passed Ubuntu/macOS Debug/Release; post-merge main run `46151213644` passed all four jobs. Issue #73 was updated at https://github.com/spafee/GTraderPlatform/issues/73#issuecomment-7240222959 with scope and remaining gaps while open; it was closed on 2026-12-02 and was not reopened. This primitive is process-local offline simulation, not a durable ACK, send authority or live order path.
