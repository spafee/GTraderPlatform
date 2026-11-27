# Offline V2 Replace Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Apply one simulated external-fill Replace through GTW, GTC2, the correction ledger, OMS, GTR2 recovery and the V2 position projection without double counting.

**Architecture:** Extend the existing immutable correction payload and explicitly version the GTW/GTC2 frames. OMS records a distinct, scoped replacement command with full audit fields; GTR2 checkpoints it only after durable OMS application. The projector publishes the new effective total only when every journal and checkpoint agrees.

**Tech Stack:** C++20, CMake/CTest, POSIX append-only journals, macOS/Linux CI.

**Spec:** `docs/superpowers/specs/2026-11-27-v2-replace-design.md`

## Global Constraints

- Offline simulation only; no real orders, cancels, venue adapter or production enablement.
- Preserve GTW v1-v3, GTC2 v2, OMJ v1-v5 and existing GTR2 Reverse recovery.
- First Replace uses predecessor revision 0, revision 1, and one correction per stream.
- Replacement quantity is the new total effective lots; `price_ticks > 0`.
- Exact PR HEAD requires macOS and Linux Debug/Release CI and review before integration.

## Review Focus

- Complete corrupt new-format frames must fail closed; a torn final frame follows the journal's established recovery rule.
- Same correction ID with a new command ID and changed price or quantity must conflict after restart.
- OMS rejection must leave GTR2 unconsumed and projected position unavailable even on retry.
- Cancel pending and cancel confirmed must preserve the OMS quantity invariant for both increase and decrease.
- Source path replacement between OMS fsync and GTR2 marker must fail closed without a false consumer ACK.

## Task 1: Versioned Replace event and logical chain

**Files:** new `schemas/include/gtrader/contracts/execution_correction_v2.hpp`, `applications/execution_facts/include/gtrader/execution/correction_v2.hpp`, `tests/execution_correction_v2_test.cpp`, `docs/architecture/ADR-0007-EXECUTION-CORRECTION-CONTRACT.md`.

- [ ] Add failing tests for Replace total 4→3, price-only 4→4, invalid zero/negative price, missing target, revision gap, fork, and changed payload under same source/correction ID. Test changed account/side at the GTR2 and OMS boundaries in Tasks 3-4, where immutable original metadata is available.
- [ ] Run `cmake --build /tmp/gtrader-v2-red --target gtrader_execution_correction_v2_test -j4 && ctest --test-dir /tmp/gtrader-v2-red -R '^execution_correction_v2$' --output-on-failure`; confirm RED for new expectations.
- [ ] Add `contracts::ReplacementTradeV2` in `schemas` with `account_id`, `instrument_id`, `side`, `order_id`, `order_revision`, `quantity_lots`, `price_ticks` and an optional `replacement` in `ExecutionCorrectionV2`; include all fields in equality. `valid_event` requires a complete positive Replace payload with revision 0→1 and no payload for Reverse. `ExecutionCorrectionLedgerV2::apply` sets `effective_lots` to replacement total.
- [ ] Run the targeted test; record pass. Keep the partial logical layer in this isolated worktree until the durable vertical path is ready for Draft PR review.

## Task 2: Durable GTW/GTC2 Replace receipt

**Files:** `applications/execution_ingress/src/ingress_journal.cpp`, `applications/execution_ingress/src/durable_correction_journal_v2.cpp`, corresponding journal tests.

- [ ] Add RED tests that commit/reopen a Replace with every replacement field, replay identical data, reject changed price/quantity under reused IDs, recover a torn final frame, reject complete corrupt frames, and still read legacy Reverse frames.
- [ ] Add GTW v4 and GTC2 v3 explicit lengths, versions, field encoders and decoders. Reverse may retain old frames; Replace writes the new frames. Keep sequence authority only in GTW.
- [ ] Run journal tests in Debug and Release; verify CRC/version/length handling and path identity checks. Keep the Draft PR description explicit that no Replace is publishable until Tasks 3-4 pass.

## Task 3: Durable OMS quantity replacement

**Files:** `applications/oms/include/gtrader/oms/reservation_ledger.hpp`, `applications/oms/include/gtrader/oms/durable_reservation_ledger.hpp`, `applications/oms/src/durable_reservation_ledger.cpp`, `tests/oms_durable_commands_test.cpp`.

- [ ] Add RED tests for decrease, increase, price-only, insufficient capacity, cancel pending, cancel confirmed, duplicate command, duplicate correction ID with new command, fsync uncertainty and restart replay. Assert `available + external + internal + executed + cancelled == order.lots` after every successful command.
- [ ] Add `replace_external_fill_v2(command_id, tenant, venue, session, execution_id, correction_id, original_lots, original_price_ticks, const contracts::ReplacementTradeV2&) -> Status` and `external_replacement_recorded(...) -> bool` proof query over the same fields, with a full command payload rather than a lot-only marker. Store original and replacement prices for audit.
- [ ] Add OMJ type 16 in v6 140-byte frames with the spec's 15 arguments. Recover mixed v1-v6 frames by explicit length/version; keep old commands writing v5. Persist first rejected result and scoped correction conflict.
- [ ] Run OMS tests under Debug and Release, including repeated restart; do not mark Replace accepted end to end until Task 4 passes.

## Task 4: GTR2 recovery and position projection

**Files:** `applications/execution_flow/src/durable_correction_recovery_v2.cpp`, `applications/position_projection/src/position_delta_projection_v2.cpp`, `tests/correction_recovery_v2_test.cpp`, `tests/execution_correction_v2_test.cpp`.

- [ ] Add RED end-to-end tests: original 4→replacement 3 yields OMS executed 3 and +3 position; sell 4→5 yields -5 with capacity; replay/restart does not adjust twice. Add crash windows after GTW, GTC2, OMS fsync and uncertain GTR2 marker; mismatched replacement or changed source path remains unavailable.
- [ ] Branch GTR2 reconciliation by correction kind. Verify full replacement against immutable original, GTC2 and OMS proof; issue stable type-16 OMS command; write consumed marker only after durable success. `OmsRejected` remains unconsumed.
- [ ] Branch projector OMS proof by kind and use the replacement's total effective lots; retain sequence completeness and file identity gates.
- [ ] Run targeted tests, then full Debug/Release `cmake --build ... -j4` and `ctest --test-dir ... --output-on-failure`; commit after pass.

## Task 5: Delivery and gate audit

**Files:** ADR-0007 and PR/Issue #5 reports.

- [ ] Review exact diff for unsupported chains, old-format compatibility and quantity invariants. Run `git diff --check` and full local Debug/Release CTest at exact commit.
- [ ] Push only the scoped feature branch, update Draft PR #16 and Issue #5 with commit SHA, exact commands, CTest counts, CI run and unresolved boundaries.
- [ ] Inspect exact-head Linux/macOS Debug/Release job steps and review; keep Draft and Goal active if jobs did not run or any acceptance remains open.
