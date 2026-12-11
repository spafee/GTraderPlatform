# Offline Decision-to-Route Evidence Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Bind a simulated GRO1 Ready plan to one durable GQD1 candidate record and the same GRF1 cut.

**Architecture:** GQD1 issues and verifies local candidate receipts. GRO1 type 4 stores the reference binding and a stable receipt fingerprint with an explicit recovered frame kind. Enqueue and claim require both the current reference cut and matching candidate proof, while preserving legacy type 1/2/3 behavior.

**Tech Stack:** C++20, POSIX local journals, CMake/CTest, macOS and Ubuntu CI.

**Spec:** `docs/superpowers/specs/2026-11-28-decision-route-provenance-design.md`

## Global Constraints

- Offline simulator only; no Risk admission provenance, venue send or cross-journal atomic transaction.
- Preserve existing GRO1 type 1/2/3 on-disk frames and claims.
- Type 4 uses the existing fixed-size GRO1 frame and explicit frame kind.
- Fingerprints are local accidental mismatch checks, not cryptographic tags.

## Review Focus

- Recovered type 4 must remain type 4; legacy claims cannot accidentally issue it.
- Same candidate intent from a different GQD1 inode/record must conflict, not replay.
- Changed GQD1 bytes or GRF1 revision must leave Ready unchanged.
- A Risk token may be added to a candidate intent; any other field change fails.
- Torn type 4 Ready/Unknown tails must retain GRO1's established recovery behavior.

---

### Task 1: GQD1 candidate receipt

**Files:** `applications/strategy_sim/include/gtrader/strategy_sim/durable_quote_decision_v1.hpp`, `applications/strategy_sim/src/durable_quote_decision_v1.cpp`, `tests/durable_quote_decision_v1_test.cpp`.

- [x] Add a failing test for receipt issuance only after durable Candidate, recovery, no-signal rejection and file mutation/replacement rejection.
- [x] Implement receipt with exact GQD1 file identity, one-based record index, frame CRC, GRF1 cut identity and candidate intent; verify under the owning journal's lock.
- [x] Test exact fingerprint over the documented canonical field order and commit the task.

### Task 2: GRO1 type 4 route gate

**Files:** `applications/ems/include/gtrader/ems/durable_route_outbox_v1.hpp`, `applications/ems/src/durable_route_outbox_v1.cpp`, `CMakeLists.txt`, `tests/durable_route_outbox_v1_test.cpp`.

- [x] Add failing tests for enqueue/claim with receipt, restart, changed receipt/intent/cut, legacy refusal, type 1/2/3 compatibility and torn type 4 tail.
- [x] Implement explicit Entry kind, type 4 frame encode/decode and fingerprint match. Verify GQD1 candidate and current GRF1 cut before planning, before Ready append and before claim.
- [x] Run targeted tests, full local Debug/Release CTest and commit the task.

### Task 3: Review and integration

**Files:** Task-owned docs and code/tests only.

- [x] Independent review and fix Critical/Important findings.
- [x] Push Draft PR and verify exact-head Ubuntu/macOS Debug/Release CI.
- [x] Merge at exact reviewed HEAD under existing authorization; verify post-merge main CI.
- [x] Update Issue #5 with evidence and the remaining Risk/cross-journal boundaries.

**Completion evidence (2026-12-09 audit):** Implemented in PR [#71](https://github.com/spafee/GTraderPlatform/pull/71), reviewed head `e4d0fcf5d55726d3e4846eead7106455e52421c7`, merged at `f7ee7268f71a72d1fdf9d2f86e043ed71ec471db`. The PR records local macOS Debug/Release CTest 48/48 and independent review with no Critical/Important findings. Exact-head push and PR CI each passed Ubuntu/macOS Debug/Release; post-merge main run `46147152697` passed. Issue #5 evidence and remaining offline boundaries were recorded at https://github.com/spafee/GTraderPlatform/issues/5#issuecomment-7546876981. This closes only the plan's offline candidate-to-route provenance slice; it makes no Risk admission, cross-journal atomicity, live send or venue acceptance claim.
