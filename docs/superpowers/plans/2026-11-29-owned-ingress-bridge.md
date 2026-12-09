# Owned Ingress Bridge Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Transfer resolved Ingress values between one background resolver and one business owner through a bounded, allocation-free owner poll.

**Architecture:** A preallocated SPSC ring owns copied `ResolvedIngressEventV1` values. The resolver remains responsible for durable route lookup, while the existing projection remains responsible for domain validation and Risk/OMS/Position mutation.

**Tech Stack:** C++20, CMake, CTest, atomics and `std::optional`.

**Spec:** `docs/superpowers/specs/2026-11-29-owned-ingress-bridge-design.md`.

## Global Constraints

- Simulation/offline only; no real venue or financial order action.
- Business owner does no allocation, WAL open, or storage wait when polling.
- Full capacity must return explicit backpressure without consuming the value.
- The queue does not make a durable ACK or bypass projection validation.

## Review Focus

- A second producer thread cannot publish into the first producer's ring.
- A copied event from a different resolver thread is rejected.
- Ring wraparound after repeated fill/drain preserves order and values.
- Full ring, empty ring, and invalid capacity have distinct outcomes.
- Shutdown with pending values is observable; restart still uses durable facts.

---

### Task 1: Bounded ownership transfer and integration

**Files:** Create `applications/execution_projection/include/gtrader/execution_projection/owned_ingress_bridge_v1.hpp`, `applications/execution_projection/src/owned_ingress_bridge_v1.cpp`, `tests/owned_ingress_bridge_v1_test.cpp`, `docs/verification/2026-11-29-owned-ingress-bridge.md`; modify `applications/execution_projection/include/gtrader/execution_projection/ingress_projection_bridge_v1.hpp`, `tests/ingress_projection_bridge_v1_test.cpp`, `CMakeLists.txt`.

**Interfaces:** `OwnedIngressBridgeV1(std::size_t capacity)`, `healthy() const noexcept -> bool`, `bind_producer() noexcept -> BridgeBindStatusV1 {Bound,WrongThread,Invalid}`, `try_publish(const ResolveIngressResultV1&) noexcept -> BridgePublishStatusV1 {Accepted,Full,NotResolved,WrongThread,Invalid}`, `try_take() noexcept -> BridgeTakeResultV1 {status: Taken/Empty/WrongThread/Invalid, event: optional<ResolvedIngressEventV1>}`, and `pending() const noexcept -> std::size_t`. `bind_producer` is idempotent on the first producer thread; use atomic Unbound/Binding/Bound claim and release/acquire publication of its thread ID. Add `friend class OwnedIngressBridgeV1` to `ResolvedIngressEventV1` for provenance checking. The ring never changes an event. After producer join, `pending()` is the exact queued count, not the number awaiting projection apply; while active it is a snapshot.

- [x] Write failing tests for capacity, producer binding, provenance, full/retry, wraparound, pending count, and owner poll under allocation/storage guards.
- [x] Run the focused test to observe the expected missing-source failure, implement the preallocated SPSC ring, and rerun it green (Debug focused 1/1).
- [x] Replace shared cross-thread result variables in `tests/ingress_projection_bridge_v1_test.cpp` with a capacity-2 bridge; drain on the owner thread before destruction, and verify economic and non-economic owner application and existing rejections (Debug focused 2/2).
- [x] Run complete macOS Debug/Release build and CTest, each 60/60 passed; record exact commands/results in `docs/verification/2026-11-29-owned-ingress-bridge.md`.
- [x] Commit the bridge after resolving review findings.
- [x] Request independent read-only review, fix Critical/Important findings, push Draft PR linked #73, then require exact-head four-matrix CI before authorized merge and post-merge main CI. PR #86 records an independent read-only review with no Critical/Important findings. Its final head `65db5dbdf43794b55107049fda4c615f25ccf53d` passed exact-head push and PR Ubuntu/macOS Debug/Release matrices (workflow runs `46219132514` and `46219127247`) and merged as `ddb823d94e6fa52f8fc291ef69447f53cff766a9`; the post-merge main run `46219426310` succeeded. The earlier billing-gated run was superseded by these successful exact-head runs. Issue #73 is closed, so no after-close comment was added.
