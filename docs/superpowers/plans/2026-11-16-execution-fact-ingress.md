# Execution Fact Ingress Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Add a testable process-local C++20 ledger that appends normalized trade reports once and rejects conflicting, duplicate-execution, invalid, or out-of-order input.

**Architecture:** Add `TradeReportV1` and `ExecutionFactLedger` under the execution-facts application. Reuse the existing event envelope and side contract. Store facts by scoped event identity under one mutex; scan the bounded in-memory map for business execution-ID collisions and stream high-water sequence so each accepted append has one state insertion.

**Tech Stack:** C++20, CMake, CTest, standard-library maps and mutexes.

**Spec:** `docs/interfaces/EXECUTION_FACTS_V1.md`; architecture record: `docs/architecture/ADR-0003-EXECUTION-FACT-INGRESS.md`.

## Global Constraints

- No live orders, gateway connectivity, persistent storage, position accounting, or production-readiness claims.
- Reuse `runtime::EventEnvelopeV1` and `contracts::Side`; do not change existing wire or ABI contracts.
- Quantities remain integer instrument lots; prices remain integer instrument ticks.
- Preserve PR #1 and #2 changes; this branch is stacked on PR #2 and must not modify their source.
- Build and test both Debug and Release with CMake/CTest.

## Review Focus

- Exact event retries must not double-append, including after later higher-sequence events.
- Same event identity with different contents must fail closed.
- Venue execution IDs must be scoped by tenant, venue, and venue session.
- Invalid or rejected input must leave all ledger state unchanged.
- Concurrent duplicate appends must produce one append and one replay.
- Sequence gaps are explicitly allowed; this is not a loss-detection or recovery guarantee.

---

### Task 1: Execution report fact ledger

**Files:**
- Create: `applications/execution_facts/include/gtrader/execution/fact_ledger.hpp`
- Create: `applications/execution_facts/src/fact_ledger.cpp`
- Create: `tests/execution_fact_ledger_test.cpp`
- Modify: `CMakeLists.txt`
- Create: `docs/interfaces/EXECUTION_FACTS_V1.md`
- Create: `docs/architecture/ADR-0003-EXECUTION-FACT-INGRESS.md`

**Interfaces:**
- Consumes: `runtime::EventEnvelopeV1`, `runtime::EventIdentityV1`, and `contracts::Side`.
- Produces: `execution::TradeReportV1`, `execution::AppendStatus`, and `execution::ExecutionFactLedger::append`, `find`, and `size`.

- [x] **Step 1: Add contract tests and CTest target before implementation.** Cover valid append/read, exact replay, event-identity collision, venue execution collision, out-of-order stream sequence, validation, and concurrent duplicate append.
- [x] **Step 2: Run the new target and confirm it fails because the ledger interface/implementation is absent.**
- [x] **Step 3: Implement the minimal report type and mutex-serialized ledger with one ordered fact map.**
- [x] **Step 4: Re-run the focused test and confirm all ledger scenarios pass.**
- [x] **Step 5: Run complete CMake build and CTest in Debug and Release.**
- [x] **Step 6: Review the branch diff, record limitations, commit, push the feature branch, and open a stacked PR targeting `feature/oms-reservation-ledger-v1`.**

**Completion evidence (2026-12-09 audit):** Implemented in commit `0b38758` (PR [#3](https://github.com/spafee/GTraderPlatform/pull/3), merged at `8176bf9008efbb105017b2996efa646a03229a54`). PR checks include passing Debug and Release build/test jobs on both the push and PR workflows (runs `43857745928` and `43857784122`). The merged change contains the ledger, contract test, CTest wiring, interface, and ADR named above. The plan's documented process-local and non-durable limitations remain in force.
