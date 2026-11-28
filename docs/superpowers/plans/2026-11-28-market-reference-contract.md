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

- [ ] Write contract tests for valid values, malformed codes/zones, zero IDs/revisions, cross-reference mismatch, and Gregorian dates.
- [ ] Run targeted test to observe compilation failure.
- [ ] Implement header-only constexpr validation where possible; keep date and ASCII rules explicit.
- [ ] Run targeted test until green.

### Task 2: Bind strategy and quote day

**Files:** Modify `applications/strategy_sim/include/gtrader/strategy_sim/quote_intent_v1.hpp`, `applications/strategy_sim/src/quote_intent_v1.cpp`, `tests/strategy_intent_v1_test.cpp`, `tests/offline_risk_route_test.cpp`.

**Interfaces:** `QuoteIntentEvaluatorV1(StrategyIntentConfigV1, contracts::MarketReferenceV1)` pins the snapshot; `NormalizedTopOfBookV1::trading_day` is an adapter assertion.

- [ ] Extend tests for a valid reference/day and invalid or mismatched values; assert no candidate on failure.
- [ ] Run targeted tests to observe compilation failure.
- [ ] Implement constructor and quote-day validation, preserving duplicate replay and lock semantics.
- [ ] Run targeted tests, then full Debug/Release CTest.
- [ ] Review, commit, push, create Draft PR, verify exact-head CI, merge under existing user authorization, and verify post-merge CI.
