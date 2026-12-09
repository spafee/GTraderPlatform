# Offline Settlement Handoff V1 Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Expose a complete, read-only, per-execution offline handoff of immutable fills and reconciled single-revision corrections.

**Architecture:** Require the existing complete Position V2 projection and GPC2 checkpoint before enumerating per-execution lines. Reconcile every line with Position's aggregate lot result, then revalidate all local evidence around the read.

**Tech Stack:** C++20, existing GTW/GTC2/GTR2/OMJ/GTM3/GPC2 components, CMake/CTest.

**Spec:** `docs/superpowers/specs/2026-11-28-settlement-handoff-v1-design.md`

## Global Constraints

- Simulated/offline only; never create a venue ACK, clearing instruction or monetary result.
- Preserve the immutable original fill and expose at most one supported correction revision.
- Return unavailable for an incomplete source set, stale GPC2 or unresolved correction.
- Keep macOS and Linux Debug/Release builds and tests green.

## Review Focus

- A same-key fill in two sources rejects the entire handoff.
- A raw correction ahead of classification rejects the entire handoff.
- A new source registered after GPC2 capture rejects the old cut.
- An identical-content correction file on a new inode is rejected.
- Effective lot totals must match Position V2, including zero after Reverse.

---

### Task 1: Read-only per-execution handoff

**Files:** Create `applications/settlement_handoff/include/gtrader/settlement/settlement_handoff_v1.hpp` and `applications/settlement_handoff/src/settlement_handoff_v1.cpp`; modify `CMakeLists.txt`; extend `tests/risk_correction_combined_acceptance_test.cpp` or create `tests/settlement_handoff_v1_test.cpp` if an independent fixture is clearer.

**Interfaces:** `SettlementFactHandoffV1::read(manifest,registry,oms,position_checkpoint,correction_locations,sources,opened_corrections)` returns `std::optional<SettlementFactHandoffV1>`. The result owns a validated `PositionSnapshotTokenV2`, GPC2 file cut and sorted `SettlementExecutionLineV1` values.

- [x] Write an integration test using an original partial fill, a later fill and a reconciled Reverse or Replace; assert distinct original identities, effective lots, correction revision and aggregate Position agreement. Implemented and reviewed in PR #56; the original pre-implementation failure transcript was not retained (see next item).
- [x] Confirm the missing-interface RED. The original Debug output was not retained; PR #56's `settlement_handoff_v1_test.cpp` was retrospectively compiled against first-parent baseline `c2baf17b8f708d91260a5ef630d831c77ed337dd` and failed because `settlement_handoff_v1.hpp` did not exist.
- [x] Implement `read` on top of `PositionDeltaProjectionV2::rebuild_opened` and `DurablePositionCheckpointV2::verify`; enumerate original facts, associate exact correction target/source, check arithmetic and reject duplicates. PR #56 added the offline per-execution handoff with these boundaries.
- [x] Run the targeted Debug test GREEN. PR #56's local full Debug/Release CTest passed 40/40 in both configurations.

### Task 2: Failure and restart acceptance

**Files:** Extend the chosen integration test and the handoff reader only as required by a demonstrated failure.

- [x] Add rejection cases for pending raw correction, missing/stale GPC2, duplicate target, replaced source/correction file and later registry membership. PR #56 covers the original evidence gates; stacked PR #132 adds pending GTW V7 report rejection and byte-identical GPC2 inode replacement.
- [x] Reopen every durable file and assert the same semantic lines and no duplicate correction application. Restart/rebuild coverage is included in PR #56; PR #132 verifies the prior checkpoint remains the accepted one until correction and checkpoint reconciliation.
- [x] Run local full Debug/Release CMake/CTest and `git diff --check`. PR #56 reports 40/40 each; PR #132's focused settlement target passed in Debug and Release.
- [x] Obtain independent code review, then commit/push Draft PR linked to Issue #5; verify exact-head four-matrix CI, merge under existing authorization and verify post-merge main CI. PR #56 records independent static review, exact-head four-matrix success (`46095881731`), and post-merge main 4/4 (`46096120680`). Stacked regression PR #132 records independent diff review and passed final PR CI run `46981037156` at `7d2cb91b82acd8b67f8c10331b1e66803252630b`; it merged as `a86b643b30d4c07d4020ff2a7e8170f2a2a9bd53`, whose post-merge main run `46987620712` succeeded. These PRs establish only the offline read-only handoff, not settlement amounts, venue ACK or production readiness.

**Historical RED reproduction (2026-12-09):** Compiled PR #56's new settlement test with `c++ -std=c++20 -fsyntax-only` against first-parent baseline `c2baf17b8f708d91260a5ef630d831c77ed337dd`; compilation failed at the expected absent `settlement_handoff_v1.hpp`. This is a retrospective baseline reproduction, not the original test transcript.
