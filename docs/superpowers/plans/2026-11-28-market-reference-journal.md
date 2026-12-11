# Durable Market Reference Journal Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Persist one versioned local market reference lineage and stop a simulated strategy from issuing new candidates when its pinned current reference becomes stale.

**Architecture:** A bounded GRF1 append-only journal owns publication sequence and exact file cuts. A pinned strategy evaluator checks its cut before each new quote; older prefixes are inspection evidence only. Existing process-local evaluator construction remains available for the older simulation tests.

**Tech Stack:** C++20, CMake/CTest, POSIX file identity/lock/fsync, macOS/Linux.

**Spec:** `docs/superpowers/specs/2026-11-28-market-reference-journal-design.md`

## Global Constraints

- Only offline simulation; no live price or reference authority, money calculation, venue ACK or order send.
- One GRF1 journal is fixed to one tenant/account/book/venue/instrument lineage.
- Invalid, torn, stale, replaced or uncertain evidence returns unavailable; no empty fallback or tail truncation. Every frame binds its local file device/inode. A complete frame surviving failed fsync remains inspection-only until explicit synchronized recovery; a trusted prior cut adds lineage continuity.
- Every successful publication requires file and parent-directory fsync plus path identity recheck.
- Exact-head Ubuntu/macOS Debug/Release CI and post-merge main CI are separate evidence.

## Review Focus

- A torn first frame is corruption, never a fresh empty journal (Task 1).
- Same-content inode replacement invalidates even a cold recovered frame (Task 1).
- A later append preserves historical prefix verification while staling current strategy admission (Tasks 1 and 2).
- Revisions cannot regress even when publication sequence increases (Task 1).
- A failed fsync or partial write must not yield a usable new current cut without explicit anchored reconciliation (Task 1).

---

### Task 1: GRF1 publisher, recovery and cut verifier

**Files:**
- Create: `applications/market_reference/include/gtrader/market_reference/durable_market_reference_v1.hpp`
- Create: `applications/market_reference/src/durable_market_reference_v1.cpp`
- Modify: `CMakeLists.txt`
- Test: `tests/durable_market_reference_v1_test.cpp`

**Interfaces:**
- Consumes: `contracts::MarketReferenceV1` and POSIX local file primitives.
- Produces: inspection-only `MarketReferenceCutV1`, controlled `TrustedMarketReferenceCutV1`, and `DurableMarketReferenceV1` with `publish(sequence,value)`, `current()`, inspection-only `recover_current(path)`, exact-head anchored `recover_current(path,trusted_cut)`, explicit synchronized `recover_trusted(path)`, `reconcile_uncertain(path,trusted_prior)`, `verify_current(trusted_cut)` and `verify_historical(cut)`.

- [x] **Step 1: Write failing tests.** Generation 1/2 publication and cold synchronized restart; exact replay/conflict; gap, overflow, ID and revision rejection; old-prefix historical verification versus current staleness; corruption, torn first/later frame, same-content replacement on cold recovery, fsync/short-write fault injection, and explicit uncertain-frame reconciliation. The implemented coverage is listed in PR #68 and the test source; the original pre-implementation failure transcript was not retained (see Step 2).
- [x] **Step 2: Confirm the missing-interface failure.** The original command output was not retained. Retrospectively compiled the final test sources against verified pre-PR #68 parent `209b8b621e44a0a3f27b88c8f0eb60d17483c461`; both failed at the expected absent `gtrader/market_reference/durable_market_reference_v1.hpp` include. This confirms the implementation interface did not exist at that baseline; it does not claim the original run was preserved.
- [x] **Step 3: Implement bounded GRF1 codec, one-writer lock, path identity guard, fsync publication and fail-closed recovery.** No truncation, no acceptance of a partial tail, no symlink-followed journal path.
- [x] **Step 4: Run focused test and full Debug CTest; require PASS.** PR #68 records macOS Debug and Release full CTest at 46/46 each; its exact-head Ubuntu/macOS Debug/Release CI and post-merge main CI also passed.
- [x] **Step 5: Commit only Task 1 files and the design/plan documents.** GRF1 implementation shipped in the cohesive feature commit for PR #68 together with Task 2; it is now merged and not split retroactively.

### Task 2: Pinned strategy entry point

**Files:**
- Modify: `applications/strategy_sim/include/gtrader/strategy_sim/quote_intent_v1.hpp`
- Modify: `applications/strategy_sim/src/quote_intent_v1.cpp`
- Modify: `CMakeLists.txt`
- Test: `tests/strategy_intent_v1_test.cpp`

**Interfaces:**
- Consumes: Task 1 `MarketReferenceCutV1` and `DurableMarketReferenceV1::verify_current`.
- Produces: explicit `QuoteIntentEvaluatorV1(config, cut)` that uses the cut value and checks currentness before every new observation; a stale cut returns `Unavailable` with a reference-specific reason and locks new decisions. Currentness is a precheck, not an atomic downstream admission guarantee.

- [x] **Step 1: Write failing tests.** Pinned generation 1 candidate; generation 2 append closes the old evaluator for a new quote; new evaluator on generation 2 succeeds; changed bytes/replaced inode close the old evaluator; restarted inspection verifies the prior prefix without claiming prior strategy decision or route. Implemented coverage is recorded in PR #68; the original pre-implementation failure transcript was not retained (see Step 2).
- [x] **Step 2: Confirm the missing-interface failure.** The final `strategy_intent_v1_test.cpp` compilation against PR #68 parent `209b8b621e44a0a3f27b88c8f0eb60d17483c461` failed at the expected missing durable market-reference header.
- [x] **Step 3: Implement pinned constructor and current-cut check at the new-observation gate; preserve existing process-local constructor behavior.**
- [x] **Step 4: Run full macOS Debug and Release CTest.** 46/46 passed in both configurations.
- [x] **Step 5: Commit only Task 2 files.** The pinned evaluator shipped with Task 1 in the cohesive PR #68 feature commit; no historical commit separation is claimed.

### Task 3: Review and delivery

**Files:** No new source files.

**Interfaces:** Consumes Tasks 1 and 2; produces reviewable PR and verified merged main.

- [x] **Step 1: Review full diff and run `git diff --check`; request independent review and fix findings.** PR #68 records initial recovery/authority findings fixed and final independent re-review with no remaining Critical/Important issue.
- [x] **Step 2: Push a `codex/` branch and open a Draft PR referencing Issue #5.** PR #68 references #5 and was merged.
- [x] **Step 3: Verify exact-head four-matrix CI, merge under standing authorization, and verify post-merge four-matrix main CI.** PR head `a74cd9452e9101e7f27c2bd091227a7ce8fc375f` passed exact-head Ubuntu/macOS Debug/Release CI; merge `e8119b70ee3d0471e5bf47dc027490039c6cec92` passed post-merge main CI run `46120701499`.
- [x] **Step 4: Update Issue #5 with SHA, test/CI evidence and remaining limitations.** Issue comments [#7235897216](https://github.com/spafee/GTraderPlatform/issues/5#issuecomment-7235897216) and [#7547051885](https://github.com/spafee/GTraderPlatform/issues/5#issuecomment-7547051885) contain the integration evidence and boundaries.

**Historical RED reproduction (2026-12-09):** Rechecked the missing-interface compile failures by copying the final test sources into a temporary archive of pre-PR #68 parent `209b8b621e44a0a3f27b88c8f0eb60d17483c461` and running `c++ -std=c++20 -fsyntax-only` with that tree's include paths. Both failed because `gtrader/market_reference/durable_market_reference_v1.hpp` was absent. This is a retrospective baseline reproduction, not the original test-run transcript.
