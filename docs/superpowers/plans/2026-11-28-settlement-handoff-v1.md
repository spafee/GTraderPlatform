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

- [ ] Write a failing integration test using an original partial fill, a later fill and a reconciled Reverse or Replace; assert distinct original identities, effective lots, correction revision and aggregate Position agreement.
- [ ] Run the targeted Debug test RED.
- [ ] Implement `read` on top of `PositionDeltaProjectionV2::rebuild_opened` and `DurablePositionCheckpointV2::verify`; enumerate original facts, associate exact correction target/source, check arithmetic and reject duplicates.
- [ ] Run the targeted Debug test GREEN.

### Task 2: Failure and restart acceptance

**Files:** Extend the chosen integration test and the handoff reader only as required by a demonstrated failure.

- [ ] Add rejection cases for pending raw correction, missing/stale GPC2, duplicate target, replaced source/correction file and later registry membership.
- [ ] Reopen every durable file and assert the same semantic lines and no duplicate correction application.
- [ ] Run local full Debug/Release CMake/CTest and `git diff --check`.
- [ ] Obtain independent code review, then commit/push Draft PR linked to Issue #5; verify exact-head four-matrix CI, merge under existing authorization and verify post-merge main CI.
