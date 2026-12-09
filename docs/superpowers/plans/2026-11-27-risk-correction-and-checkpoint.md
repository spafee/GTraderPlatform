# Risk Correction and Consumer Checkpoint Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:executing-plans to implement this plan task by task. Each task below uses a failing test, implementation, verification, review and commit cycle.

**Goal:** Make offline Risk correction state durable and publish a recoverable Risk consumer checkpoint that can serve as one prerequisite to ADR-0017 retirement.

**Architecture:** Keep Ingress raw order, OMS correction result and GRK Risk liability as separate authorities. Reconcile a correction into Risk only after the exact GTC2/GTR2 and OMS result are durable. A new checkpoint frame binds recovered Risk state and the full manifest source cut; it reports unavailable if any bound file, watermark or correction state changes.

**Tech Stack:** C++17, CMake, CTest, POSIX file identity/locking/fsync; Ubuntu 24.04 and macOS 15 CI in Debug/Release.

**Spec:** `docs/architecture/ADR-0017-SOURCE-RETIREMENT-BARRIER.md`, `docs/architecture/ADR-0018-RISK-CORRECTION-LIABILITY.md`.

## Scope and files

- `applications/risk/include/gtrader/risk/quantity_risk_ledger_v1.hpp` and `src/quantity_risk_ledger_v1.cpp`: process-local reverse/replace liability, revision deduplication and over-limit admission block.
- `applications/risk/include/gtrader/risk/durable_quantity_risk_ledger_v1.hpp` and `src/durable_quantity_risk_ledger_v1.cpp`: versioned GRK correction records, exact external binding and recovery.
- `applications/risk/include/gtrader/risk/external_correction_reconciler_v1.hpp` and `src/external_correction_reconciler_v1.cpp`: offline sequencing across raw Ingress, GTC2, GTR2, OMS and Risk; no venue ACK.
- `applications/risk/include/gtrader/risk/durable_risk_consumer_checkpoint_v1.hpp` and `src/durable_risk_consumer_checkpoint_v1.cpp`: locked, CRC-protected append-only consumer cut and recovery verifier.
- `tests/risk_correction_liability_test.cpp`, `tests/durable_risk_correction_test.cpp`, `tests/risk_consumer_checkpoint_test.cpp`, `CMakeLists.txt`: focused crash/replay and combined-tree coverage.

## Task 1: Risk liability and over-limit debt

- [x] Add failing tests for reverse and replace after a fill; replay/conflict; exact scope; active and confirmed-cancelled holds; over-limit after a second admission.
- [ ] Run the focused target and record the red result. The merged PR records final test results, but the original red-run output was not retained in the plan or PR.
- [x] Add `apply_reverse` and `apply_replace` to `QuantityRiskLedgerV1`, keyed by tenant/venue/session/execution and correction id/revision. Reject changed admission/order fields and a second correction on one execution. Use checked quantity arithmetic and adjust active or cancelled liability exactly as OMS does.
- [x] Make `admit` deny a scope while `reserved > maximum`, including cancelled-pending-late-fill liability; allow replay of an earlier command without creating a new hold.
- [x] Run focused and full local tests; review and commit. Do not change venue or routing interfaces.

## Task 2: Durable Risk correction result

- [x] Add failing tests for GRK replay after restart, torn/corrupt frame, fsync error, duplicate correction id with changed payload, replaced WAL/GTC2/GTR2/OMS files, and wrong scoped execution.
- [ ] Run the focused target and record the red result. The merged PR records final test results, but the original red-run output was not retained in the plan or PR.
- [x] Add a new GRK frame version for the correction kind, exact source/target keys, preceding and resulting effective lots, correction revision, OMS command id, GTC2 file identity and byte position, and GTR2 file identity and byte position. Keep legacy GRK1 recovery valid.
- [x] Append and fsync the GRK result before exposing corrected Risk capacity. On uncertain write, fail closed and require exact-frame recovery; never blindly retry at the same offset.
- [x] Run focused and full local tests; review and commit.

## Task 3: Offline reconciliation

- [x] Add failing tests for raw correction durable but GTC2 missing, GTC2 durable but OMS pending, OMS durable but Risk pending, a late correction from a new epoch targeting an old fill, and crash/restart at each step.
- [ ] Run the focused target and record the red result. The merged PR records final test results, but the original red-run output was not retained in the plan or PR.
- [x] Implement `ExternalCorrectionReconcilerV1::reconcile(...)` with an explicit outcome enum. Validate the same target, predecessor revision and scoped identity in Ingress, GTC2, GTR2 and OMS; then invoke Task 2's durable Risk transition. Return unavailable for unmatched or conflicting evidence.
- [x] Keep the old WAL readable and retain its original fill identity. No source retirement or automatic live action.
- [x] Run focused and full local tests; review and commit.

## Task 4: Risk consumer checkpoint

- [x] Add failing tests for a complete two-source cut after all fills/cancels/corrections reconcile; recovery after restart; changed source membership/watermark; new pending correction; replaced/truncated Risk, OMS, GTC2 or GTR2 file; torn/uncertain checkpoint fsync.
- [ ] Run the focused target and record the red result. The merged PR records final test results, but the original red-run output was not retained in the plan or PR.
- [x] Introduce `RiskConsumerCheckpointV1` with consumer id/version, manifest lineage identity, full source stream/WAL identities and durable/classified watermarks, Risk and OMS `(device,inode,size)` cuts, and per-correction GTC2/GTR2 identities, sizes and applied revision. Store one length/version/CRC/commit-marked frame per cut under a single-writer file lock.
- [x] Capture only after `discover_unreconciled` and `discover_unreconciled_cancels` return empty, `oms_consistent` holds, and every GTR2 correction is checkpointed in Risk. Recheck manifest membership and all observed cuts before and after checkpoint fsync; a changed input makes publication unconfirmed.
- [x] Recovery must reopen every bound input and verify the recorded immutable prefix and same economic state. A newer correction requires a new Risk checkpoint; the old one does not certify a later cut.
- [x] Run focused and full local tests; review and commit.

## Task 5: Combined acceptance and delivery

- [x] Execute ADR-0018 acceptance cases in a combined offline test, including cancelled-hold over-limit debt, correction from a successor epoch, and restart with exact journal identities.
- [x] Run macOS Debug and Release CMake build plus full CTest locally. Push an isolated feature branch and obtain exact-HEAD Ubuntu/macOS Debug/Release CI; do not infer cross-platform success from local macOS.
- [x] Request independent review, fix important findings, and merge only with the user's existing authorization and all PR checks green. Verify the merged `main` commit's four CI jobs.
- [x] Report that this is one consumer prerequisite only. ADR-0017 stable registry/source cut, Position checkpoint upgrade, transition frame and active/retired manifest state remain separate acceptance work.

**Completion evidence (2026-12-09 audit):** Implementation progressed through PRs [#37](https://github.com/spafee/GTraderPlatform/pull/37), [#38](https://github.com/spafee/GTraderPlatform/pull/38), [#40](https://github.com/spafee/GTraderPlatform/pull/40), [#41](https://github.com/spafee/GTraderPlatform/pull/41), [#42](https://github.com/spafee/GTraderPlatform/pull/42), and the sealed-baseline/GRCP2 extension [#65](https://github.com/spafee/GTraderPlatform/pull/65). The PR descriptions record focused/full local test counts, independent review outcomes, and the ADR-0018 combined acceptance. All PR/push Ubuntu/macOS Debug/Release jobs passed; main commits `ae00312038a91c9499aa75f4bfeef61c9bed1110` (#42) and `04cc7cd88031998edf1a9bc4639024a4249bce30` (#65) have successful push workflows. The four original red-run outputs are not preserved, so those four historical procedure checkboxes remain open. This remains offline evidence for one consumer prerequisite, not full ADR-0017 retirement acceptance.

## Review focus

- Recovery must never confuse a valid tail with an fsync-confirmed business application.
- Risk over-limit debt includes cancelled-pending-late-fill liability.
- Scoped execution IDs in different venue sessions remain independent.
- A correction in a new epoch may target retained old history without retiring that history.
- Concurrent membership or watermark changes invalidate checkpoint publication.
