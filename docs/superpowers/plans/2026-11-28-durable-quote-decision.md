# Durable Offline Quote Decision Journal Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Persist offline quote decisions with exact deterministic replay and a historical GRF1 reference cut.

**Architecture:** Add read-only GRF1 historical inspection, then a GQD1 single-writer append-only journal in strategy_sim. The journal records one fixed config/cut header and every first or terminal deterministic evaluator call; recovery reruns the evaluator and compares exact decisions. Appending requires a matching current trusted GRF1 cut.

**Tech Stack:** C++20, POSIX local file/lock/fsync, CMake, CTest on macOS and Ubuntu.

**Spec:** `docs/superpowers/specs/2026-11-28-durable-quote-decision-design.md`

## Global Constraints

- Offline simulator only; no venue send, trading authority, production feed or cross-host fence.
- GQD1 maximum length 16 MiB; no-follow regular-file open and exclusive local lock.
- File and parent directory fsync precede a returned decision.
- Preserve existing `QuoteIntentEvaluatorV1` in-process behavior.
- A stale GRF1 cut permits historical inspection but no new evaluation.

## Review Focus

- Torn header or first invocation: fail closed, never initialize a new journal over bytes.
- Complete but unsynced invocation after a failed fsync: return no decision; require explicit synchronized recovery.
- Duplicate quote with changed evaluation timestamp: replay first result without another frame.
- Corrupt enum or malformed optional intent: recovery rejects the journal.
- File replacement or GRF1 reference replacement: recovery and append refuse the cut.

---

### Task 1: Historical GRF1 inspection

**Files:** `applications/market_reference/include/gtrader/market_reference/durable_market_reference_v1.hpp`, `applications/market_reference/src/durable_market_reference_v1.cpp`, `tests/durable_market_reference_v1_test.cpp`

- [x] Write a failing test for `recover_historical(path, sequence)`: exact older prefix succeeds after a later publication; zero, missing, torn and replaced files fail.
- [x] Retrospectively compile the PR #68 test against its parent (`532323f7753a4e472473c76be13531a891c45449`); it fails because `recover_historical` is absent. Original expected-red transcript was not retained.
- [x] Implement read-only lookup over fully verified GRF1 frames, returning inspection `MarketReferenceCutV1` only.
- [x] Run the targeted test and commit this task.

### Task 2: GQD1 frame and recovery

**Files:** Create `applications/strategy_sim/include/gtrader/strategy_sim/durable_quote_decision_v1.hpp`, `applications/strategy_sim/src/durable_quote_decision_v1.cpp`, `tests/durable_quote_decision_v1_test.cpp`; modify `CMakeLists.txt`.

- [x] Write failing tests for header scope/config/cut binding, candidate/no-signal persistence and exact recovery of quote, timestamp and decision.
- [x] Retrospectively compile the GQD1 test from PR #70 against its parent (`527c67ddbfba7ec1dc2df1a260a2decf3e2a8c5d`); it fails because `durable_quote_decision_v1.hpp` is absent. Original expected-red transcript was not retained.
- [x] Implement fixed bounded frames, CRC/commit, no-follow file identity, local writer lock, separate file and parent sync hooks, and deterministic recovery comparison. Validate all enum/intent fields.
- [x] Run tests and commit this task.

### Task 3: Current-cut evaluation and failure paths

**Files:** `applications/strategy_sim/include/gtrader/strategy_sim/durable_quote_decision_v1.hpp`, `applications/strategy_sim/src/durable_quote_decision_v1.cpp`, `tests/durable_quote_decision_v1_test.cpp`, `applications/strategy_sim/include/gtrader/strategy_sim/quote_intent_v1.hpp`.

- [x] Write failing tests for current-cut append, stale historical inspection, fresh generation journal, exact duplicate, durable terminal fault/lock, failed sync/write, torn frame, capacity and inode replacement.
- [x] Retrospectively compile the GQD1 failure-path test from PR #70 against the pre-GQD1 baseline (`527c67ddbfba7ec1dc2df1a260a2decf3e2a8c5d`); it fails at the missing GQD1 API/header. The PR grouped the current-cut and failure-path coverage into the same implementation commit, so no separate earlier test-only baseline exists. Original expected-red transcript was not retained.
- [x] Implement current-cut gate and append-before-return semantics. Add `JournalUnavailable` reason only to the new wrapper's result if changing the existing enum would affect independent users.
- [x] Run targeted tests, full macOS Debug/Release CTest and commit.

### Task 4: Review and integration

**Files:** Spec, plan and task-owned code/tests only.

- [x] Independent review and fix important findings.
- [x] Push Draft PR; verify exact-head Ubuntu/macOS Debug/Release Configure/Build/Test.
- [x] Merge only at reviewed exact HEAD under existing user authorization; verify post-merge main CI separately.
- [x] Update Issue #5 with evidence and remaining non-atomic/provenance boundaries.

**Completion evidence (2026-12-09 audit):** Historical GRF1 inspection and the read-only `recover_historical` API shipped in PR [#68](https://github.com/spafee/GTraderPlatform/pull/68), head `a74cd9452e9101e7f27c2bd091227a7ce8fc375f`, merged at `e8119b70ee3d0471e5bf47dc027490039c6cec92`. Exact-head push/PR CI passed Ubuntu/macOS Debug/Release; post-merge main run `46120701499` passed. GQD1 shipped in PR [#70](https://github.com/spafee/GTraderPlatform/pull/70), head `6a5cdd26fe30bc8b27dd6abb1d1a6ed4d34871ea`, merged at `4d6722823870a674f7c583535ecf993d60893910`; exact-head push/PR CI passed all four matrices and post-merge main run `46123325168` passed. PR #68 records local full CTest 46/46 in Debug and Release; PR #70 records 48/48 in each. Both PR descriptions record independent reviews with no remaining Critical/Important findings. Issue #5 evidence and remaining boundaries are recorded at https://github.com/spafee/GTraderPlatform/issues/5#issuecomment-7547051885. Three historical expected-red command outputs were not retained, so those procedure items remain open. This is offline journal evidence, not authenticated market data, Risk/route atomicity or live trading acceptance.
