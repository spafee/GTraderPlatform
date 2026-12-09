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

- [x] Add failing tests for Replace total 4→3, price-only 4→4, invalid zero/negative price, missing target, revision gap, fork, and changed payload under same source/correction ID. Test changed account/side at the GTR2 and OMS boundaries in Tasks 3-4, where immutable original metadata is available. Final PR #16 HEAD `9e791c415d86414caa8ee2bd1a76037d269a16d1` contains the contract and Replace tests; PR evidence records buy 4→3, sell 4→5, price-only, quantity buckets, idempotency and conflicts.
- [x] Confirm the expected missing-Replace RED. The original build transcript was not retained; PR #16's Replace test source at commit `4222e52eaacbcee0a913ed2fbda3b29569ead149` was retrospectively compiled against its first parent `29bec05855fbdc064179f81437562aca93d5cc0f` and failed because `CorrectionKindV2::Replace` did not exist.
- [x] Add `contracts::ReplacementTradeV2` in `schemas` with `account_id`, `instrument_id`, `side`, `order_id`, `order_revision`, `quantity_lots`, `price_ticks` and an optional `replacement` in `ExecutionCorrectionV2`; include all fields in equality. `valid_event` requires a complete positive Replace payload with revision 0→1 and no payload for Reverse. `ExecutionCorrectionLedgerV2::apply` sets `effective_lots` to replacement total. Implemented in PR #16 commit `4222e52`.
- [x] Run the targeted test; record pass. Keep the partial logical layer in this isolated worktree until the durable vertical path is ready for Draft PR review. PR #16 advanced beyond the logical layer and merged the durable vertical path; exact-head full CTest passed 16/16 in Debug and Release.

## Task 2: Durable GTW/GTC2 Replace receipt

**Files:** `applications/execution_ingress/src/ingress_journal.cpp`, `applications/execution_ingress/src/durable_correction_journal_v2.cpp`, corresponding journal tests.

- [x] Add RED tests that commit/reopen a Replace with every replacement field, replay identical data, reject changed price/quantity under reused IDs, recover a torn final frame, reject complete corrupt frames, and still read legacy Reverse frames. The final PR verification cites repeated-restart, torn/corrupt frame and fsync uncertainty coverage; no original RED transcript is available.
- [x] Add GTW v4 and GTC2 v3 explicit lengths, versions, field encoders and decoders. Reverse may retain old frames; Replace writes the new frames. Keep sequence authority only in GTW. Implemented in PR #16 final tree.
- [x] Run journal tests in Debug and Release; verify CRC/version/length handling and path identity checks. Keep the Draft PR description explicit that no Replace is publishable until Tasks 3-4 pass. PR #16 final HEAD passed full Debug/Release CTest 16/16 each; its body records torn/corrupt journals and fsync uncertainty.

## Task 3: Durable OMS quantity replacement

**Files:** `applications/oms/include/gtrader/oms/reservation_ledger.hpp`, `applications/oms/include/gtrader/oms/durable_reservation_ledger.hpp`, `applications/oms/src/durable_reservation_ledger.cpp`, `tests/oms_durable_commands_test.cpp`.

- [x] Add RED tests for decrease, increase, price-only, insufficient capacity, cancel pending, cancel confirmed, duplicate command, duplicate correction ID with new command, fsync uncertainty and restart replay. Assert `available + external + internal + executed + cancelled == order.lots` after every successful command. `oms_durable_test.cpp` includes Replace quantity and replay cases; original RED transcript was not retained.
- [x] Add `replace_external_fill_v2(command_id, tenant, venue, session, execution_id, correction_id, original_lots, original_price_ticks, const contracts::ReplacementTradeV2&) -> Status` and `external_replacement_recorded(...) -> bool` proof query over the same fields, with a full command payload rather than a lot-only marker. Store original and replacement prices for audit. Implemented in PR #16.
- [x] Add OMJ type 16 in v6 140-byte frames with the spec's 15 arguments. Recover mixed v1-v6 frames by explicit length/version; keep old commands writing v5. Persist first rejected result and scoped correction conflict. Implemented in PR #16.
- [x] Run OMS tests under Debug and Release, including repeated restart; do not mark Replace accepted end to end until Task 4 passes. PR #16 final Debug/Release suite passed 16/16 each and covered durable OMS Replace replay.

## Task 4: GTR2 recovery and position projection

**Files:** `applications/execution_flow/src/durable_correction_recovery_v2.cpp`, `applications/position_projection/src/position_delta_projection_v2.cpp`, `tests/correction_recovery_v2_test.cpp`, `tests/execution_correction_v2_test.cpp`.

- [x] Add RED end-to-end tests: original 4→replacement 3 yields OMS executed 3 and +3 position; sell 4→5 yields -5 with capacity; replay/restart does not adjust twice. Add crash windows after GTW, GTC2, OMS fsync and uncertain GTR2 marker; mismatched replacement or changed source path remains unavailable. Tests and acceptance are present in PR #16's final tree and PR description; original RED transcript was not retained.
- [x] Branch GTR2 reconciliation by correction kind. Verify full replacement against immutable original, GTC2 and OMS proof; issue stable type-16 OMS command; write consumed marker only after durable success. `OmsRejected` remains unconsumed. Implemented in PR #16.
- [x] Branch projector OMS proof by kind and use the replacement's total effective lots; retain sequence completeness and file identity gates. Implemented in PR #16.
- [x] Run targeted tests, then full Debug/Release `cmake --build ... -j4` and `ctest --test-dir ... --output-on-failure`; commit after pass. Final PR #16 HEAD passed full CTest 16/16 in both Debug and Release; current combined checkout passed full CTest 213/213 in both Debug and Release after the follow-up regressions below.

## Task 5: Delivery and gate audit

**Files:** ADR-0007 and PR/Issue #5 reports.

- [x] Review exact diff for unsupported chains, old-format compatibility and quantity invariants. Run `git diff --check` and full local Debug/Release CTest at exact commit. An independent review of the merged PR #16 implementation found no accounting, recovery, or legacy-format defect and identified two missing regression cases; both have now been added and independently reviewed. `git diff --check` and full current-checkout Debug/Release CTest passed.
- [x] Push only the scoped feature branch, update Draft PR #16 and Issue #5 with commit SHA, exact commands, CTest counts, CI run and unresolved boundaries. PR #16 merged final head `9e791c415d86414caa8ee2bd1a76037d269a16d1`; Issue #5 updates include comments [#7208852758](https://github.com/spafee/GTraderPlatform/issues/5#issuecomment-7208852758) and subsequent correction evidence.
- [x] Inspect exact-head Linux/macOS Debug/Release job steps and review. Exact-head CI passed both workflows (runs `45933179097` and `45933185234`). Independent review is recorded below; the feature is offline-only and downstream Issue #5 boundaries remain explicitly out of scope.

**Follow-up review and regressions (2026-12-09):** Independent read-only review of merged PR #16 head `9e791c415d86414caa8ee2bd1a76037d269a16d1` found two test gaps: a changed payload using a new command ID after replaying a successful Replace after restart, and source-path replacement between OMS fsync and the GTR2 marker. Added both regression cases in `tests/oms_durable_test.cpp` and `tests/execution_correction_v2_test.cpp`. The first confirms `IdempotencyConflict` after restart with executed quantity unchanged at 3. The second swaps the GTW path to a byte-identical new inode during OMS fsync, confirms `Mismatch`, no GTR2 checkpoint and unavailable projection, then restores the original inode and confirms Replay with +3 projection. An independent reviewer inspected the new tests and found no actionable issue. Both focused tests passed in Debug/Release; full current-checkout CTest passed 213/213 in Debug and Release. The original pre-implementation RED transcripts remain unavailable and are not reconstructed retroactively.

**Historical RED reproduction (2026-12-09):** Recompiled the Replace test source from commit `4222e52eaacbcee0a913ed2fbda3b29569ead149` against its pre-Replace parent `29bec05855fbdc064179f81437562aca93d5cc0f` with `c++ -std=c++20 -fsyntax-only`. Compilation failed at the expected absent `CorrectionKindV2::Replace` enum value. This is a retrospective baseline reproduction, not the original build/test transcript.
