# Current Retirement Lineage Reader Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:executing-plans to implement this plan task by task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Keep a verified retired-history source readable through a later additive source generation and a current complete Risk/Position cut.

**Architecture:** Separate immutable historical-prefix validation of GTM4 from exact current validation of a newer GTM3 generation. The current reader requires lineage and both consumer checkpoints, then returns one fenced local combined cut.

**Tech Stack:** C++20, POSIX local files/locks, CMake/CTest.

**Spec:** `docs/superpowers/specs/2026-11-28-retirement-current-lineage-design.md`

## Global Constraints

- Only simulated/offline adapters and local cooperative locking.
- Retain and reopen the old WAL for all origin rebuilds.
- No venue ACK, WAL deletion, production or cross-host completeness claim.

## Review Focus

- A copied GTM4 file with identical bytes but a different inode must fail.
- A valid append after the old OMS/Risk prefix may pass; a mutated prefix must fail.
- New registration without a current manifest and two current checkpoints must fail.
- A later manifest that is not lineaged from the retirement predecessor must fail.
- A late correction targeting old history must keep the current cut unavailable until both consumers advance.

---

### Task 1: Historical GTM4 prefix validation

**Files:** Modify `applications/source_retirement/include/gtrader/source_retirement/successor_manifest_v1.hpp`, `applications/source_retirement/src/successor_manifest_v1.cpp`, `tests/source_retirement_readiness_test.cpp`.

**Interfaces:** `DurableSuccessorManifestV1::validates_historical_prefix(transition,history)` returns false on any old cut/identity or registration prefix mismatch and never asserts current completeness.

- [x] Add coverage for later registration while preserving historical proof, and reject mutated/replaced old evidence. Current retirement and cumulative-baseline fixtures cover these cases; original standalone RED transcript was not retained.
- [x] Retrospectively compile the PR test from `460b79f` against its parent (`f8383f6d3ca2`); it fails because `validates_historical_prefix` is absent. Original targeted-test transcript was not retained.
- [x] Implement bounded GTM4 frame, registry/OMS/Risk prefix and retained WAL verification.
- [x] Run the targeted test GREEN; later Debug/Release suites include these fixtures (see `docs/verification/2026-11-29-multi-retired-baseline.md`).

### Task 2: Current lineaged consumer view

**Files:** Modify `applications/execution_flow/include/gtrader/execution_flow/source_manifest.hpp`, `applications/execution_flow/src/source_manifest.cpp`; create `applications/source_retirement/include/gtrader/source_retirement/current_retirement_view_v1.hpp`, `applications/source_retirement/src/current_retirement_view_v1.cpp`; modify `CMakeLists.txt`; create `tests/current_retirement_view_v1_test.cpp`.

**Interfaces:** `DurableSourceManifestV1::contains_ancestor(predecessor)` validates lineage membership; `CurrentRetirementViewV1::read_combined(...)` returns a complete local cut or unavailable.

- [x] Add two/three-source restart tests and negative tests for lineage, missing source and stale checkpoints in the cumulative baseline fixture.
- [x] Retrospectively compile the lineaged-view test from `460b79f` against its parent (`f8383f6d3ca2`); it fails because `current_retirement_view_v1.hpp` is absent. Original RED transcript was not retained.
- [x] Implement exact current manifest/subscription and paired-checkpoint verification around the combined read.
- [x] Run targeted and complete Debug/Release tests GREEN and complete independent review; see the linked verification record.
- [x] Commit, push Draft PR, verify exact-head four-matrix CI, merge under existing authorization and verify post-merge main CI. Integrated in PR #94; exact-head and post-merge evidence is recorded in the verification file.

### Task 3: Durable GTM5 lineage anchor and correction acceptance

**Files:** Create versioned GTM5 publisher/recovery in `applications/source_retirement`; extend `tests/current_retirement_view_v1_test.cpp` and `CMakeLists.txt`.

**Interfaces:** GTM5 binds exact GTM4 cut plus later GTM3 cut and source membership, and reopens the old GTM4 only with its saved cut.

- [x] Test close/reopen without retaining the GTM4 object or expected cut; identical-content inode replacement fails in the cumulative fixture.
- [x] Test a late correction from a later epoch against old history. Reads remain unavailable through partial reconciliation and reopen only after Refresh and paired checkpoints.
- [x] Implement GTM5 frame publication/recovery with sealed durability and exact lineage checks.
- [x] Run targeted and full Debug/Release regression, independent review and exact-head remote CI before integration; evidence is in the verification file and PR #94.

The implementation and acceptance scope of this plan was subsequently integrated
and extended by the cumulative multi-retired baseline. The remaining unchecked
RED items are historical process evidence that was not preserved; they are not
claims of a current code or acceptance gap.
