# Common plugin Strategy effect proof implementation plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [x]`) syntax for tracking.

**Goal:** Make a GPA2 approved common ABI Strategy plugin eligible for the offline GRC2 economic route only through a durable GQP2 proof checked at Ready and Claim.

**Architecture:** Runtime supplies an exact approved evaluation witness. Strategy binds that witness to QD1 in a separate GQP2 journal, with a GQF2 rollback fence for historical candidates. GRO2 V6 persists a distinct GQP2 fingerprint and GRC2 rereads the exact pair at each economic boundary.

**Tech Stack:** C++20 Runtime SDK, C++17 application adapters where configured, POSIX file I/O, CMake/CTest, hosted Linux and macOS Debug/Release.

**Spec:** `docs/superpowers/specs/2026-12-04-common-plugin-runtime-design.md`

## Global Constraints

- Keep GPR1/GPA1/GQP1, QD1, GRO2 V3–V5 bytes and their recovery meanings unchanged.
- Only offline/simulated routes; no live order or external effect.
- The domain owns economic authority. Runtime evaluation evidence alone never grants it.
- Stop and join the old Strategy worker before activating a new GPA2 generation.
- Recheck exact current durable evidence at Ready and Claim; a missing proof fails closed.
- Defer independent physical macOS/Linux host checks until supplied by the operator.

## Review Focus

- A QD1 quote without committed GQP2 after crash remains Unresolved: cover in Task 2.
- A changed GPA2 predecessor or wrong capability cannot select historical promotion: cover in Task 1.
- Rollback with a GQF2 prefix mismatch rejects historical Ready and Claim: cover in Tasks 3 and 5.
- GRO2 V5 field 47 must never be parsed as V6 GQP2 evidence: cover in Task 5.
- A duplicate or conflicting quote sequence cannot append two economic GQP2 outcomes: cover in Task 2.

---

### Task 1: Exact GPA2 selected-generation evidence

**Files:** Modify `runtime/include/gtrader/runtime/approved_plugin_session_v1.hpp`, `runtime/src/approved_plugin_session_v1.cpp`, `runtime/include/gtrader/runtime/durable_plugin_approval_v1.hpp`, `runtime/src/durable_plugin_approval_v1.cpp`; test `runtime/tests/approved_plugin_session_v1_test.cpp` and hosted deployment fixture.

**Interfaces:** Produce a verified selection containing the exact ordered GPA2 chain tip, selected predecessor generation, source sequence and artifact digests. A current Rollback tip may verify a historical PromotionCandidate predecessor only for its original source sequence; it cannot run the plugin for a new sequence.

- [x] Write failing tests for changed predecessor bytes, wrong capability, source sequence after rollback, and exact historical predecessor selection.
- [x] Run focused Runtime CTest and confirm failures are in the new selection API.
- [x] Implement the selection API using the existing ordered GPA2 recovery and operator-owned path gate; keep `evaluate_with_evidence` worker-only.
- [x] Run focused Runtime CTest in Debug and Release, including the hosted root deployment fixture.
- [x] Commit the Runtime selection contract and tests.

### Task 2: Durable Strategy GQP2 pair journal

**Files:** Create `applications/strategy_sim/include/gtrader/strategy_sim/durable_common_plugin_decision_v1.hpp`, `applications/strategy_sim/src/durable_common_plugin_decision_v1.cpp`, `tests/durable_common_plugin_decision_v1_test.cpp`; register in `CMakeLists.txt`.

**Interfaces:** `DurableCommonPluginDecisionV1` appends a fixed-version GQP2 outcome only after a verified QD1 record and `CommonQuoteSignalEvidenceV1` match. It yields a typed receipt for a reread committed prefix. GQP2 header binds QD1 identity/header, Strategy scope/configuration, ABI/capability/schema, helper/module digests and GPA2 selected generation/tip.

- [x] Write failing tests for one signal and no-signal outcome, duplicate replay, conflicting sequence, lost sync, truncated/replaced path, and QD1 without GQP2 after restart.
- [x] Run focused CTest and confirm failures precede implementation.
- [x] Implement exact GQP2 encode/decode, CRC/commit marker, single writer, fsync, recovery and QD1 semantic pair verification. Do not call helper in recovery.
- [x] Run focused Debug/Release CTest and commit.

### Task 3: Durable rollback cut

**Files:** Create `applications/strategy_sim/include/gtrader/strategy_sim/common_plugin_rollback_fence_v1.hpp`, `applications/strategy_sim/src/common_plugin_rollback_fence_v1.cpp`, `tests/common_plugin_rollback_fence_v1_test.cpp`.

**Interfaces:** GQF2 binds prior and rollback GPA2 tip digests plus GQP2 device, inode, byte length and prefix SHA-256. Publication requires quiesced GQP2 writer; verification requires an operator-owned read-only deployment path. A historical GQP2 record must lie inside its prefix.

- [x] Write failing tests for valid fenced historical record, missing fence, altered prefix, replaced path and record beyond cut.
- [x] Run focused CTest and confirm failures.
- [x] Implement one-time GQF2 publish/recover and exact prefix verification, with no new route authorization from an unfenced rollback.
- [x] Run focused Debug/Release CTest and commit.

### Task 4: Strategy worker activation and proof production

**Files:** Modify `applications/strategy_sim/include/gtrader/strategy_sim/strategy_quote_event_loop_v1.hpp`, `applications/strategy_sim/src/strategy_quote_event_loop_v1.cpp`, `applications/strategy_sim/src/common_quote_signal_plugin_v1.cpp`; test `tests/strategy_quote_rollout_v1_test.cpp` and a distinct common ABI fixture.

**Interfaces:** Configure one exact GPA2 chain before `start()`. Shadow observes, CanaryVetoOnly only vetoes, PromotionCandidate appends GQP2 and returns its typed receipt. Restart quiesces and joins the old worker, compares QD1/GQP2 recovered prefixes, then selects the next generation. Accepted QD1 without GQP2 remains Unresolved.

- [x] Write failing tests for shadow parity, canary veto, promotion proof, unresolved accepted quote, controlled restart and future-only rollback.
- [x] Run the focused tests and confirm failures.
- [x] Implement worker-side common ABI selection, GQP2 append, receipt mint and recovery without altering the legacy GQP1 path.
- [x] Run focused Debug/Release CTest and commit.

### Task 5: GRO2 V6 and GRC2 Ready/Claim

**Files:** Modify `applications/ems` GRO2 codec/WAL and `applications/execution_projection` route admission, proof types and storage owner; test `tests/grc2_route_outbox_v1_test.cpp` with V5 regression and V6 cases.

**Interfaces:** GRO2 V6 uses its existing fixed frame layout, with field 47 assigned only to the typed GQP2 fingerprint. Ready persists it after exact QD1/GQP2 reread. Claim repeats the same pair and persisted fingerprint check, including GQF2 after rollback. V5 remains GQP1-only.

- [x] Write failing tests for V6 encode/recovery, valid Ready/Claim, changed GQP2 between boundaries, wrong field-47 type, rollback fence missing/mismatch and historical candidate inside cut.
- [x] Run focused CTest and confirm failures.
- [x] Implement V6 codec, WAL recovery, typed route evidence and exact Ready/Claim gates; keep old versions byte-compatible.
- [x] Run focused Debug/Release CTest and commit.

### Task 6: Whole-chain verification

**Files:** Update the PR body, `docs/architecture/TRADING_RUNTIME_FOUNDATION.md`, and the relevant Issue handoff only with observed evidence.

- [x] Run local macOS platform Debug/Release full CTest and standalone Runtime installed-consumer checks on the exact final commit.
- [x] Run hosted Linux/macOS Debug/Release CI on the same PR head; inspect every required job and fixture step.
- [x] Obtain independent code review and fix Critical/Important findings.
- [x] Keep PR Draft until all GQP2 and V6 acceptance evidence is complete; merge only under the standing user authorization and verify main's exact merge commit CI.

### Completion evidence (2026-12-09)

- PR #201 exact head `87462fb684df0a3bd917f081ec105ae39d438385` delivered the Runtime GPA2 evaluation witness, durable Strategy GQP2 pair journal, operator-owned GQF2 rollback prefix fence, Strategy worker lifecycle, distinct GRO2 V6 proof fingerprint and GRC2 Ready/Claim/Settlement revalidation. The PR commit history contains the task slices and review-driven fixes.
- Exact PR-head CI passed all four Ubuntu 24.04/macOS 15 Debug/Release jobs and ran the operator-owned plugin deployment fixture in each: https://github.com/spafee/GTraderPlatform/actions/runs/47243877052. The fixture covered live/fenced V6 Ready/Claim, simulated fill, rollback recovery, unresolved accepted quote, subsequent Shadow history, and path replacement/tamper rejection.
- The PR records local macOS full CTest at 157/157 in Debug and Release on the final source sequence, plus an independent review and follow-up review. A post-rollback Shadow history gap was fixed before merge. Independent physical-host validation remains deferred.
- PR #201 merged at `2795fd9341d77fad3b0e17721893b8aa6537344b`; exact merge commit main CI passed four configurations: https://github.com/spafee/GTraderPlatform/actions/runs/47245415642.
- Current source full macOS Debug and Release CTest passed 213/213 each. Relevant Runtime, Strategy, GQF2 and GRO2 V6 test targets are included in the platform suite and the hosted deployment fixture.
- Updated [TRADING_RUNTIME_FOUNDATION.md](../../architecture/TRADING_RUNTIME_FOUNDATION.md) with the Runtime-witness / Strategy-proof / business-owner authorization boundary. Added a factual handoff comment to open Issue #5: https://github.com/spafee/GTraderPlatform/issues/5#issuecomment-7546098749.
- Scope remains offline simulation only; no live order or external effect is authorized. Physical-host validation is deferred, and broader Issue #5 acceptance remains open.
