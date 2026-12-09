# Strategy Plugin Authoritative Promotion Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [x]`) syntax for tracking.

**Goal:** Promote an approved Strategy plugin signal to an offline authoritative decision with durable replay, proof-bound simulated routing, and future-sequence rollback.

**Architecture:** Preserve QD1 as the built-in decision history. Add a versioned GQP1 overlay that binds each selected plugin outcome to an exact QD1 record and approved policy cut. The Strategy worker publishes a promoted receipt only after GQP1 sync; the storage owner verifies both histories before a simulated route.

**Tech Stack:** C++20, POSIX file I/O, existing `Journal File I/O V1`, GPR1/GPA1, QD1, C ABI helper, CMake/CTest.

**Spec:** `docs/superpowers/specs/2026-12-03-strategy-plugin-authoritative-promotion-design.md`

## Global Constraints

- Offline QBO1 and simulated routes only; no real Gateway, external orders, or production deployment.
- Keep QD1's existing built-in records and readers compatible.
- A missing artifact, unapproved cut, uncertain sync, or changed source closes fresh routing.
- The plugin executes only in the isolated helper, never on the owner tick.
- Preserve artifact SHA-256 and exact policy generation through recovery and rollback.
- Verify exact HEAD on Linux/macOS Debug/Release and merged main before claiming integration.

## Review Focus

- QD1 append succeeds and GQP1 append fails: restart must retain a pending quote without a route.
- Plugin artifact changes after approval: worker must return Unavailable and storage must reject the receipt.
- GQP1 has a complete conflicting result for the same QD1 index: recovery must reject it.
- A plugin true signal on an invalid quote must not create an intent.
- Rollback changes the active policy: historical promoted outcomes must remain unchanged and verifiable.

---

### Task 1: Versioned promotion policy and GQP1 storage

**Files:**
- Modify: `applications/strategy_sim/include/gtrader/strategy_sim/durable_rollout_policy_v1.hpp`
- Modify: `applications/strategy_sim/src/durable_rollout_policy_v1.cpp`
- Modify: `applications/strategy_sim/src/durable_rollout_approval_v1.cpp`
- Create: `applications/strategy_sim/include/gtrader/strategy_sim/durable_plugin_decision_v1.hpp`
- Create: `applications/strategy_sim/src/durable_plugin_decision_v1.cpp`
- Test: `tests/strategy_plugin_promotion_journal_v1_test.cpp`
- Modify: `CMakeLists.txt`

**Interfaces:**
- Consume exact `RolloutConfirmationCutV1`, `DurableQuoteDecisionRecordV1`, and expected `ArtifactSha256V1`.
- Produce a `DurablePluginDecisionV1` writer with `append`, `record`, `verified_prefix`, and `recover` operations, plus an outcome containing QD1 index/CRC, quote sequence/time, approval cut, plugin signal, and intent.

- [x] Write a failing storage test for a promoted policy transition, complete outcome replay, duplicate outcome, conflict, torn frame, sync failure, and old-reader rejection.
- [x] Run the targeted test and record the expected failure.
- [x] Add version 2 policy frames to the existing fixed-size GPR1 log, update GPA1 cut verification for mixed versions, and implement GQP1 frame/recovery with an exact approval transition chain.
- [x] Run the targeted test until it passes, then run existing rollout ledger and QD1 tests.
- [x] Commit the storage slice with its compatibility record.

### Task 2: Worker evaluation and crash reconciliation

**Files:**
- Modify: `applications/strategy_sim/src/strategy_quote_event_loop_v1.cpp`
- Modify: `applications/strategy_sim/src/quote_intent_v1.cpp`
- Modify: `applications/strategy_sim/include/gtrader/strategy_sim/strategy_quote_event_loop_v1.hpp`
- Test: `tests/strategy_quote_plugin_promotion_v1_test.cpp`

**Interfaces:**
- Consume Task 1's `DurablePluginDecisionV1` and the existing `QuoteSignalPluginV1` helper.
- Produce completion status and a promoted candidate intent only after both QD1 and GQP1 are durable.

- [x] Write a failing worker test for built-in no-signal/plugin signal, built-in candidate/plugin veto, invalid quote/plugin signal, missing artifact, and crash after QD1 but before GQP1.
- [x] Run the targeted test and record the expected failure.
- [x] Separate QD1 validation and intent construction from its threshold predicate without changing built-in behavior; append the plugin outcome after QD1 and reconcile pending records on restart.
- [x] Run the targeted test, QD1 recovery tests, shadow/canary tests, and the owner Event Loop tests.
- [x] Commit the worker slice.

### Task 3: Proof-bound simulated routing

**Files:**
- Modify: `applications/strategy_sim/include/gtrader/strategy_sim/durable_quote_decision_v1.hpp`
- Modify: `applications/strategy_sim/src/durable_quote_decision_v1.cpp`
- Modify: `applications/execution_projection/src/owner_durable_simulation_loop_v1.cpp`
- Modify: `applications/execution_projection/include/gtrader/execution_projection/partition_storage_owner_v1.hpp`
- Modify: `applications/execution_projection/src/grc2_route_outbox_v1.cpp`
- Test: `tests/strategy_plugin_promotion_route_v1_test.cpp`

**Interfaces:**
- Consume Task 1's exact GQP1 prefix and Task 2's promoted completion.
- Produce a bounded, process-local promoted receipt tied to QD1, GQP1, approval, artifact, and intent; storage re-reads both prefixes before Ready/Claim/economic admission.

- [x] Write a failing route test for a valid promoted candidate, QD1-only receipt, altered GQP1 bytes, changed artifact, lost completion, and restart without a live receipt.
- [x] Run the targeted test and record the expected failure.
- [x] Implement receipt minting and independent storage-side verification; keep old QD1 built-in routes on their current path.
- [x] Run targeted and combined owner/GRC2/Ingress tests, including wrong-session raw quarantine.
- [x] Commit the route slice.

### Task 4: Rollback and integration gate

**Files:**
- Modify: `applications/strategy_sim/src/durable_rollout_policy_v1.cpp`
- Modify: `applications/strategy_sim/src/strategy_quote_event_loop_v1.cpp`
- Test: `tests/strategy_plugin_promotion_rollback_v1_test.cpp`
- Create: `docs/verification/2026-12-03-strategy-plugin-promotion-acceptance.md`

**Interfaces:**
- Consume the previous approved promotion cut and GQP1 tail; append a later approved rollback transition without rewriting historical outcomes.

- [x] Write a failing test for future-sequence rollback, old promoted replay, missing artifact during recovery, conflicting generation, and upgrade/restart compatibility.
- [x] Run the targeted test and record the expected failure.
- [x] Implement rollback selection and historical verification, then run the full local CTest suite.
- [x] Run the exact PR HEAD Linux/macOS Debug/Release CI; record SHA, run URL, and review outcome.
- [x] Merge after gates and verify the exact merged main CI; keep external-host evidence separate.

### Completion evidence reconciliation (2026-12-09)

- The original versioned GQP1 path was delivered across PRs #176–#194: policy format and compatibility (#177), durable plugin outcomes (#178), worker publication/recovery (#179, #186, #187), proof-bound GRO2 V5 Ready/Claim and storage verification (#180–#191), and integrated rollback/recovery (#194). The final PR #194 body records the targeted old-code failure and post-fix pass, independent combined-diff review, and the later GCC test warning fix.
- Exact final PR #194 head `149f229d43c27c60162f2e591f0f81f2138e000f` passed all Ubuntu 24.04/macOS 15 Debug/Release jobs (4/4): https://github.com/spafee/GTraderPlatform/actions/runs/47136863488. Its PR body records 137/137 local Debug and Release tests on the implementation head; a subsequent test-loop-only commit did not change product code.
- PR #194 merged at `601da0cac9fdb059737c729b6765e3c46f2e2bd8`; post-merge main CI passed all four configurations: https://github.com/spafee/GTraderPlatform/actions/runs/47140341743.
- PR #201 later added the common ABI GQP2/GQF2/GRO2 V6 proof path. It is separate from the historical GQP1/GRO2 V5 formats and has its own exact-head and main CI evidence in [the common plugin effect proof plan](2026-12-04-common-plugin-effect-proof.md). Current full macOS Debug/Release CTest passed 213/213 each.
- Delivery remains offline/simulated only. Physical-host validation is deferred; neither GQP1 nor GQP2 proves a live venue acknowledgement or production deployment.
