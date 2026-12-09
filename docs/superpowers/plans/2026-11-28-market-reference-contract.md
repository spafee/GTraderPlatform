# Versioned Market Reference Contract V1 Implementation Plan

> **For agentic workers:** Use superpowers:executing-plans to implement this plan task by task. Steps use checkbox syntax for tracking.

**Goal:** Require a coherent versioned market reference before an offline strategy emits an ExecutionIntentV1.

**Architecture:** Put the logical value contract in schemas and pin one validated snapshot in the strategy evaluator. Quotes carry an asserted trading day bound to that snapshot; no money calculation or live catalog is added.

**Tech Stack:** C++20, CMake, CTest.

**Spec:** `docs/superpowers/specs/2026-11-28-market-reference-contract-design.md`

## Global Constraints

- All values are in-process logical contracts, with no wire or disk ABI.
- No floating point or money conversion; only exact decimal representation and reference validation.
- Only simulated/offline paths may consume this reference.

## Review Focus

- Gregorian leap century: 2000-02-29 valid, 1900-02-29 invalid.
- Reference ID/revision mismatch must reject before intent emission.
- Duplicate quote with a changed trading day must be a conflict.
- Valid reference plus invalid quote day must lock the evaluator without consuming a sequence.
- Existing route test must still require Risk admission before EMS planning.

---

### Task 1: Logical market reference values

**Files:** Create `schemas/include/gtrader/contracts/market_reference_v1.hpp`; create `tests/market_reference_v1_test.cpp`; modify `CMakeLists.txt`.

**Interfaces:** `DecimalV1::valid()`, `CurrencyV1::valid()`, `CalendarV1::valid()`, `TradingDayV1::valid()`, `BookV1::valid()`, `InstrumentV1::valid()`, `MarketReferenceV1::valid()`.

- [x] Write contract tests for valid values, malformed codes/zones, zero IDs/revisions, cross-reference mismatch, and Gregorian dates.
- [x] Confirm the missing-contract RED. The original compiler output was not retained; PR #54's `market_reference_v1_test.cpp` was retrospectively compiled against first-parent baseline `9d9ff3a14b52c21ab68bcd321fb33c933a80c7c2` and failed because `market_reference_v1.hpp` was absent.
- [x] Implement header-only constexpr validation where possible; keep date and ASCII rules explicit.
- [x] Run targeted test until green.

### Task 2: Bind strategy and quote day

**Files:** Modify `applications/strategy_sim/include/gtrader/strategy_sim/quote_intent_v1.hpp`, `applications/strategy_sim/src/quote_intent_v1.cpp`, `tests/strategy_intent_v1_test.cpp`, `tests/offline_risk_route_test.cpp`.

**Interfaces:** `QuoteIntentEvaluatorV1(StrategyIntentConfigV1, contracts::MarketReferenceV1)` pins the snapshot; `NormalizedTopOfBookV1::trading_day` is an adapter assertion.

- [x] Extend tests for a valid reference/day and invalid or mismatched values; assert no candidate on failure.
- [x] Confirm the missing-contract RED. PR #54's `strategy_intent_v1_test.cpp` compiled against the same first-parent baseline failed because `contracts::MarketReferenceV1` did not exist.
- [x] Implement constructor and quote-day validation, preserving duplicate replay and lock semantics.
- [x] Run targeted tests, then full Debug/Release CTest.
- [x] Review, commit, push, create Draft PR, verify exact-head CI, merge under existing user authorization, and verify post-merge CI.

**Completion evidence (2026-12-09 audit):** Logical reference contracts and strategy quote-day binding shipped in PR [#54](https://github.com/spafee/GTraderPlatform/pull/54), head `e419166a800be0bc392d2d0f1c3430c55bb262a6`, merged at `f8383f6d3ca24b2b125daedf19c2e98bf013a61d`. PR #54 records local full CTest 38/38 in Debug/Release and an independent review with no remaining Critical/Important finding; exact-head push/PR Ubuntu/macOS Debug/Release CI and post-merge main run `46091299286` passed. Durable trusted/inspection GRF1 cuts and pinned current-cut evaluation shipped in PR [#68](https://github.com/spafee/GTraderPlatform/pull/68), head `a74cd9452e9101e7f27c2bd091227a7ce8fc375f`, merged at `e8119b70ee3d0471e5bf47dc027490039c6cec92`; it records local full CTest 46/46 in Debug/Release, independent review with no remaining Critical/Important issue, exact-head four-matrix CI, and post-merge main run `46120701499`. PR #53 supplied the preceding deterministic offline quote-to-intent flow and its own passing four-matrix CI. The original pre-implementation outputs were not preserved; the missing-interface failures were reproduced against the PR #54 first-parent baseline below. The reference is an offline logical contract; it does not authenticate a venue calendar/price or prove downstream Risk/route atomicity.

**Historical RED reproduction (2026-12-09):** PR #54's `market_reference_v1_test.cpp` and `strategy_intent_v1_test.cpp` were compiled with `c++ -std=c++20 -fsyntax-only` against first-parent baseline `9d9ff3a14b52c21ab68bcd321fb33c933a80c7c2`. The former failed because `market_reference_v1.hpp` was missing; the latter failed because `contracts::MarketReferenceV1` was undefined. These are retrospective baseline reproductions, not original run logs.
