# Risk Cancel Reconciliation Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Reconcile a simulated, durable external cancel acknowledgment across Ingress, OMS and Risk without double release or unsafe capacity reuse.

**Architecture:** A versioned cancel acknowledgment enters a registered Ingress stream and is classified as an immutable fact. Risk persists its association with one admission and OMS reservation before either economic journal changes. OMS atomically confirms the expected residual, while Risk moves the same active reserved lots into a late-fill liability that continues to consume limit capacity. A scanner and explicit reconciler close crash gaps before EMS routes again.

**Tech Stack:** C++20/23, CMake, CTest, existing GTW/OMJ/GRK append-only local journals and macOS/Linux CI.

**Spec:** `docs/architecture/ADR-0010-RISK-CANCEL-RECONCILIATION.md`.

## Global Constraints

- Simulation and offline validation only; no venue send, live order or production Risk approval.
- Keep OMS, Ingress, Fact Ledger and Risk state authority separate; preserve existing journal read compatibility or fail with a documented version error.
- A missing or replaced registered source, unclassified producer gap, ambiguous binding or unmatched quantity blocks routing.
- Exact combined HEAD needs Linux/macOS Debug/Release CMake/CTest and independent review before integration; local macOS results do not substitute for CI.

## Review Focus

- Fill arrives between cancel validation and OMS confirmation: reject the stale expected residual atomically.
- Cancel acknowledgment replays with changed order, token or lots: reject without another transition.
- Crash after either OMS or Risk write: restart finds the gap and routes remain closed.
- Late fill consumes cancelled quantity: debit the Risk liability once, without freeing or double counting capacity.
- Missing or replaced source after restart: reject scan and any plan even when both economic journals appear consistent.

## Task 1: Versioned cancel fact and durable Ingress classification

Files: add `schemas/include/gtrader/contracts/external_cancel_v1.hpp`; extend `applications/execution_facts/include/gtrader/execution/fact_ledger.hpp`, `applications/execution_facts/src/fact_ledger.cpp`, `applications/execution_ingress/include/gtrader/execution/ingress_journal.hpp` and `applications/execution_ingress/src/ingress_journal.cpp`; add `tests/execution_cancel_ingress_test.cpp` and its CMake target.

- [ ] Write a failing test for one complete cancel acknowledgment, identical replay, changed-payload conflict, producer gap and recovery after a torn tail.
- [ ] Add an explicit versioned record kind and serializer; do not encode a cancel as a zero-lot trade or as `append_non_economic`.
- [ ] Classify the durable cancel fact with its registered stream and immutable event identity. Provide read-only lookup/snapshot needed by recovery.
- [ ] Run the targeted CTest in Debug and Release; document journal compatibility and recovery behavior in ADR-0010.

## Task 2: OMS expected-residual confirmation

Files: `applications/oms/include/gtrader/oms/reservation_ledger.hpp`, `applications/oms/include/gtrader/oms/durable_reservation_ledger.hpp`, `applications/oms/src/durable_reservation_ledger.cpp`, `tests/oms_durable_test.cpp` or a focused new test.

- [ ] Write a failing test that inserts a fill after reading the hold and before confirming a cancel with the stale expected residual; assert no OMS cancellation and stable replay result.
- [ ] Add a versioned durable confirmation command with expected active lots, order/revision and cancel fact identity; perform the quantity check and state transition under the OMS ledger lock.
- [ ] Expose the cancelled-lot state and exact command-result match through read-only queries for recovery; preserve existing command replay semantics.
- [ ] Test duplicate, conflicting command ID, restart and a late fill against confirmed cancelled lots in Debug and Release.

## Task 3: Risk binding and late-fill liability

Files: `applications/risk/include/gtrader/risk/quantity_risk_ledger_v1.hpp`, `applications/risk/src/quantity_risk_ledger_v1.cpp`, `applications/risk/include/gtrader/risk/durable_quantity_risk_ledger_v1.hpp`, `applications/risk/src/durable_quantity_risk_ledger_v1.cpp`, and focused Risk tests.

- [ ] Write failing tests for binding one Ingress-confirmed cancel fact to one token/reservation, retry and conflicting identity, including `fsync` uncertainty and restart.
- [ ] Persist the fact, source identity, expected lots and OMS command ID in a versioned GRK record before OMS or Risk quantity change. On recovery, revalidate the same Ingress fact and source.
- [ ] Move exactly the confirmed active residual to `cancelled_pending_late_fill`; include both active reserved and liability in limit accounting. Preserve admission and command replay results across restart.
- [ ] Add an Ingress-confirmed late-fill transition that consumes active remaining then liability for the same admission and scoped execution identity. Test overfill, duplicate and post-restart replay.
- [ ] Run focused Debug/Release tests and `fsync` fault injection. Do not claim capacity reuse or finality.

## Task 4: Explicit cross-journal reconciliation and route gate

Files: add a focused cancel reconciler under `applications/risk/include/gtrader/risk/` and `applications/risk/src/`; update `applications/ems/src/route_planner_v1.cpp`, `tests/offline_risk_route_test.cpp`, CMake and ADR-0010.

- [ ] Write a failing integration test for Ingress-only, OMS-only, Risk-only and neither-side crash windows on two registered streams. Assert no new route until complete recovery.
- [ ] Preflight every registered source and exact fact binding, then idempotently apply OMS confirmation and Risk transfer. A missing binding or stale OMS expected residual must change neither economic journal in a new attempt.
- [ ] Reopen all journals and verify deterministic gap discovery/retry, duplicate replay, source replacement rejection and late-fill liability reconciliation.
- [ ] Run full local Debug/Release build and CTest, request independent code review, push an isolated Draft PR stacked on the design PR, and record exact-head CI results without bypassing protection.

## Final acceptance

- [ ] Verify every ADR-0010 acceptance case against current source and test output, including quantities at each crash boundary.
- [ ] Record exact commit SHA, PR base/head, four-matrix CI job logs, review findings and unresolved venue protocol/finality decisions in PR and Issue #5.
- [ ] Keep the PR Draft and the Goal active while any required gate or real venue evidence remains missing.
