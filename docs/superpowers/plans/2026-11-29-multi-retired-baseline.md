# Multiple Retired Sources Baseline Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Recover offline Risk and Position from a cumulative materialized baseline after two or more retirements without opening any retired Ingress WAL.

**Architecture:** Preserve GHA1/GHB1 as the full economic snapshot and introduce GHB2 as a compact immutable endorsement chaining retired roles. Establish the entire retired set from immutable evidence before verifying current active WALs; version the successor checkpoints and combined read together.

**Tech Stack:** C++20, CMake/CTest, POSIX file I/O, GitHub Actions Ubuntu 24.04/macOS 15 Debug/Release.

**Spec:** `docs/superpowers/specs/2026-11-29-multi-retired-baseline-design.md`

## Global Constraints

- Simulation/offline only; no real orders, venue ACK, production deployment, old WAL deletion, Secrets, permissions, force push or protection-rule changes.
- Retain the V1 one-retirement wire formats and APIs; GHB2 and its checkpoints use distinct versions and exact file cuts.
- A failed or partial read returns unavailable, never zero, an incomplete source set or an admission/route permission.
- Retired Ingress WALs may be opened during origin publication, but never during GHB2 consumer recovery or current read.
- Keep Risk, Position, OMS, GHA1 and source registry authoritative for their own facts; GHB2 is evidence, not a replacement ledger.

## Review Focus

- Old GHB1 recovery opens a source retired later; the new reader must not call it dynamically for predecessor validation.
- An older archive's timestamps precede a later source's terminal append; check that source against the latest archive instead.
- Refresh after a correction preserves retired membership but changes the full economic snapshot.
- A descendant GTM3 may add a source after publication; require a complete active suffix from sequence zero and paired checkpoints.
- A valid frame with swapped paths or identical bytes at a new inode must fail an exact-cut comparison.

## Task 1: Immutable lineage and GHB1 decoding without Ingress access

**Files:** `applications/execution_flow/include/gtrader/execution_flow/retired_lineage_proof_v1.hpp`, `applications/execution_flow/src/retired_lineage_proof_v1.cpp`, `applications/execution_flow/include/gtrader/execution_flow/materialized_baseline_format_v1.hpp`, `applications/execution_flow/src/materialized_baseline_format_v1.cpp`, `tests/current_retirement_view_v1_test.cpp`.

**Interface:** Add a lower-level immutable inspector that returns the one GTRT1/GTM4/GTM5 role, source identity, terminal sequence and exact file cuts, plus a GHB1 frame inspector that returns its bound archive/proof cuts and neutral payload without opening any Ingress WAL. Keep dynamic `RetiredLineageProofV1::recover` and `MaterializedBaselineFormatV1::recover` behavior unchanged. Neither static result grants a current role. Task 2 owns generalized multi-retired metadata verification because only a validated GHB2 chain may supply that role set.

- [x] Add a test using the existing real GHB1 publication fixture, forbid opening its retired WAL, and assert static frame/payload and role/terminal cuts.
- [x] Run the target test and record the expected red failures from the two missing static APIs.
- [x] Implement bounded static frame and lineage decoding without changing V1 dynamic recovery.
- [x] Rerun the target test and full Debug CTest; both static operations keep the old WAL closed.
- [x] Commit the two independently testable parser slices.

## Task 2: GHB2 cumulative endorsement and verifier

**Files:** `applications/execution_flow/include/gtrader/execution_flow/cumulative_baseline_format_v2.hpp`, `applications/execution_flow/src/cumulative_baseline_format_v2.cpp`, `tests/cumulative_baseline_format_v2_test.cpp`, `CMakeLists.txt`.

**Interface:** `HistoricalBaselineReferenceV2` binds latest GHA1, latest GHB1 and GHB2 paths/versions/exact cuts. `CumulativeBaselineFormatV2::publish_extend` accepts one already verified new retirement and a verified predecessor reference; `publish_refresh` accepts the same retired set and a fresh latest GHA1/GHB1. `recover` derives the complete role set from static predecessor/role frames, then performs generalized metadata-only verification for **all** retired WALs against latest GHA1 and full prefix checks for active WALs. It returns a verified, sorted retired source set only after both phases. Do not call V1 dynamic recovery for older links. Limit chain depth/source count to 256 and reject cycles.

- [x] Add red tests constructing two real retirement/archival generations, then a third, Extend/Refresh, duplicate/omitted source, changed terminal, broken ancestry, swapped file, torn seal and uncertain fsync. Forbid opening every retired WAL on recovery.
- [x] Implement the GHB2 frame, durable two-phase seal and post-seal verification. At publication fully verify older source prefixes; at recovery use static predecessor cuts and latest terminal metadata.
- [x] Run targeted Debug/Release tests and full Debug CTest; verify no old WAL open under the test interposer.
- [x] Commit the format/verifier slice.

## Task 3: Cumulative publisher from origin

**Files:** `applications/source_retirement/include/gtrader/source_retirement/cumulative_materialized_baseline_v2.hpp`, `applications/source_retirement/src/cumulative_materialized_baseline_v2.cpp`, the existing real retirement fixture in `tests/cumulative_baseline_format_v2_test.cpp`, `CMakeLists.txt`.

**Interface:** A coordinator publishes fresh GHA1/GHB1 and then GHB2 under one local retirement fence. It derives the new role from a GTRT1/GTM4/GTM5 proof for Extend, or preserves the set for Refresh. It independently rebuilds Risk/OMS and Position from all retained origin sources, captures their checkpoint and correction cuts, and returns no success until all mutable inputs are rechecked after GHB2 seal.

- [x] Add a failing two-retirement origin-parity test and a late correction Refresh test; capture old WAL identities/bytes before and after.
- [x] Implement Extend/Refresh coordinator with exclusive new paths and no in-place replacement.
- [x] Run targeted tests and full Debug CTest, including prepared/seal/fsync failure and retry at a new path.
- [x] Commit the publisher slice.

## Task 4: Risk/Position recovery and successor checkpoints

**Files:** `applications/risk/src/durable_quantity_risk_ledger_v1.cpp`, `applications/risk/include/gtrader/risk/durable_quantity_risk_ledger_v1.hpp`, `applications/risk/src/durable_risk_consumer_checkpoint_v1.cpp`, `applications/position_projection/src/position_delta_projection_v2.cpp`, `applications/position_projection/include/gtrader/positions/position_delta_projection_v2.hpp`, `applications/position_projection/src/durable_position_checkpoint_v2.cpp`, associated headers and the real multi-generation fixture in `tests/cumulative_baseline_format_v2_test.cpp`.

**Interface:** New explicit `recover_from_cumulative_baseline` and `rebuild_from_cumulative_baseline` entry points take the verified GHB2 reference and opened active journals. Replace one optional retired index in shared replay internals with a verified set, without changing the V1 public API. GRCP3/GPC4 bind the same GHB2 cut and exact active source watermarks.

- [x] Add a red test forbidding both retired WAL opens while comparing Risk liabilities, Position lots and all identities to full-origin after an active append.
- [x] Implement generic retired-set replay, revalidating the baseline on every Risk admission, route and Position read gate.
- [x] Add red then green tests for missing active source, duplicate identity, raw pending correction, one-sided checkpoint advance and new-source suffix from zero.
- [x] Run targeted Debug/Release and full Debug CTest; commit the consumer/checkpoint slice.

## Task 5: Fenced combined read and integration delivery

**Files:** `applications/source_retirement/src/current_retirement_view_v1.cpp`, `applications/source_retirement/include/gtrader/source_retirement/current_retirement_view_v1.hpp`, `tests/cumulative_baseline_format_v2_test.cpp`, `docs/verification/2026-11-29-multi-retired-baseline.md`. The existing real multi-generation fixture covers the combined read without duplicating its origin setup in a second test file.

**Interface:** Add an explicit cumulative `read_combined` overload that verifies GHB2, Risk GRCP3, Position GPC4, registry/manifest and all source cuts under one local fence. Report each retired source as `RetiredHistory`, and return unavailable for any skew.

- [x] Add red end-to-end tests for two and three retirements, active append, later registration, raw late correction before classification, partial reconciliation and Refresh reopening.
- [x] Implement the combined read and post-read recheck; require no opens of any retired WAL in the interposed fast path.
- [x] Run full macOS Debug and Release CTest plus focused fault injection; record exact commands, counts and boundaries.
- [x] Request independent read-only review, address findings, push Draft PR and verify exact-head Ubuntu/macOS Debug/Release CI. PR #94's independent read-only review found no confirmed fail-open path; exact-head `c69d604a5cc1dd29ac5a29c9abe313259575aece` passed all four jobs in run `46244528381`.
- [x] Under the existing merge authorization, merge only after review and exact-head checks, then verify main CI and update Issue #4 with evidence and remaining boundaries. PR #94 merged at `7f16cd6a7b050c9c3471394737038a7c02608d88`; post-merge main run `46249931570` passed 4/4. Issue #4 comment [#7254276109](https://github.com/spafee/GTraderPlatform/issues/4#issuecomment-7254276109) recorded evidence while open. The remaining cross-host, venue source termination and physical retention boundaries are explicit in the verification record.

## Completion check

V1 origin and one-retirement paths still pass; V2 passes all acceptance cases in the spec. CI and tests prove an offline local protocol only. Keep Issue #4 open for cross-host Fencing, venue source termination and physical retention policy until those separate requirements have their own evidence.
