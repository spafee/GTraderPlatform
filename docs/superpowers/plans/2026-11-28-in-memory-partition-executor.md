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

- [ ] Write failing tests for capacity validation, FIFO, sequence gap/duplicate/exhaustion, partition mismatch, backpressure retry and wrong-thread calls.
- [ ] Implement preallocated ring, one-time thread binding, SPSC release/acquire head/tail and explicit submission/drain statuses.
- [ ] Test failed prepare retaining head and atomic Faulted; verify fixed callbacks do not allocate in submit/drain.
- [ ] Run targeted test and commit.

### Task 2: Hot-path I/O guard

**Files:** Create `runtime/include/gtrader/runtime/hot_path_io_guard_v1.hpp`, `runtime/src/hot_path_io_guard_v1.cpp`; extend executor and test; modify `CMakeLists.txt`.

- [ ] Write failing test for one forbidden storage attempt inside owner callback, zero downstream calls, and permitted background call outside scope.
- [ ] Implement thread-local scope and guarded injected port; scope only the owner callback.
- [ ] Run targeted and full local Debug/Release CTest and commit.

### Task 3: Review and integration

**Files:** Task-owned docs/code/tests only.

- [ ] Independent review and fix important findings.
- [ ] Push Draft PR linked to #73; verify exact-head Ubuntu/macOS Debug/Release CI.
- [ ] Merge at reviewed exact HEAD under existing authorization; verify post-merge main CI.
- [ ] Update #73 with evidence and remaining syscall-trace, business-state, ACK and recovery gaps.
