# Legacy Pair Risk Consumer Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Make the shared Risk source discovery explicitly report verified LPQ1 legacy blockers while keeping all legacy-pair economic and publication paths fail-closed.

**Architecture:** Add a read-only, shared-lock LPQ1 reader that validates a stable inventory cut and every retained GTB identity. Add one structured fill/cancel source discovery result; verified GTB V1/V2 inventory entries produce `NeedsReconciliation` with no economic work, while malformed/missing/mismatched evidence produces `EvidenceUnavailable`. Existing optional APIs wrap the structured result and remain unavailable unless it is `Ready`.

**Tech Stack:** C++20, CMake, CTest, POSIX file descriptors/flock, existing GTB/LPQ1 and Risk/OMS proof code.

**Spec:** `docs/superpowers/specs/2026-12-05-legacy-pair-risk-consumer-design.md`

## Global Constraints

- Preserve original GTB V1/V2 WALs byte-for-byte; never synthesize V3 route provenance or economic facts from LPQ1.
- A `NeedsReconciliation` or `EvidenceUnavailable` result must expose no pending fills/cancels and must not mutate OMS, Risk, Position, Settlement, or source WALs.
- Missing or malformed inventory is not created by a Risk read; the Risk reader opens only an existing regular file without following symlinks.
- Existing optional fill/cancel discovery APIs keep returning a value only for `Ready`; all existing reconciliation and publication gates remain blocked otherwise.
- All tests are offline/simulated; no live venue, production, or independent physical-host validation.

## Review Focus

- LPQ path replacement, inode replacement, in-place rewrite, truncation, and append during scan — Task 1 pins stable opened/named identity and file cut.
- V1/V2 pair absent from LPQ or conflicting LPQ entries — Task 2 must fail with `EvidenceUnavailable` and return no economic work.
- A valid LPQ blocker alongside unrelated pending external reports — Task 2 must return only `NeedsReconciliation`, never pending fills/cancels.
- Empty inventory with valid GTB V3 route proof — Task 2 must preserve current V3 mapping and `Ready` behavior.
- Callers using old optional APIs — Task 3 must prove reconcilers/checkpoints/handoff remain blocked on either non-ready status.

---

### Task 1: Add a read-only LPQ1 inventory reader

**Files:**
- Modify: `applications/execution_flow/include/gtrader/execution_flow/legacy_pair_quarantine_v1.hpp`
- Modify: `applications/execution_flow/src/legacy_pair_quarantine_v1.cpp`
- Test: `tests/legacy_pair_quarantine_v1_test.cpp`

**Interfaces:**
- Produce `LegacyPairQuarantineReaderV1(std::filesystem::path)` with `healthy()`, immutable `entries()`, `file_cut()`, and `still_valid()` accessors. `still_valid()` rechecks the opened descriptor, named path, stable stat tuple, byte size and whole-file CRC against the captured cut.
- Produce `LegacyPairQuarantineFileCutV1` binding device, inode, byte size, whole-file CRC-32, and nanosecond mtime/ctime.
- The reader opens `O_RDONLY|O_CLOEXEC|O_NOFOLLOW`, does not create files, and holds a nonblocking shared flock for its lifetime. Missing path, writer contention, corrupt framing, duplicate/conflicting entries, changed path identity, or unstable before/after stat/checksum leaves it unhealthy.
- Leave the existing append writer’s exclusive lock and API behavior intact.

- [x] **Step 1: Write failing reader tests** for: missing inventory is not created; valid V1/V2 inventory can be opened and reports exact entries/cut; writer-held exclusive lock returns unhealthy without waiting; corrupt/duplicate/conflicting inventory returns unhealthy; path replacement after open and same-inode content mutation after open make `still_valid()` false.
- [x] **Step 2: Run the targeted test and confirm the expected failures** due to the missing reader API and missing non-creating read behavior.

Run: `cmake --build /tmp/gtrader-issue5-lpq-debug --target gtrader_legacy_pair_quarantine_v1_test -j4`
Expected: test target fails to compile because the reader type and accessors do not exist.
- [x] **Step 3: Implement `LegacyPairQuarantineReaderV1`** by sharing the LPQ frame decoder and source semantic validation while keeping read-only descriptors separate from the writer.
- [x] **Step 4: Run the targeted reader and writer regression.**

Run: `ctest --test-dir /tmp/gtrader-issue5-lpq-debug --output-on-failure -R '^legacy_pair_quarantine_v1$'`
Expected: 1/1 test passed.
- [x] **Step 5: Commit** the reader, tests, and type declaration as `Add read-only legacy pair quarantine reader`.

### Task 2: Make internal pair scanning produce explicit disposition

**Files:**
- Modify: `applications/risk/include/gtrader/risk/durable_quantity_risk_ledger_v1.hpp`
- Modify: `applications/risk/src/durable_quantity_risk_ledger_v1.cpp`
- Test: `tests/crossing_external_residual_test.cpp`

**Interfaces:**
- Produce `RiskSourceDiscoveryStatusV1::{Ready,NeedsReconciliation,EvidenceUnavailable}`.
- Produce `RiskSourceDiscoveryOutcomeV1` containing the status, `pending_fills`, `pending_cancels`, and exact verified `legacy_blockers` entries.
- Add optional final constructor parameter `legacy_quarantine_inventory_path` after the existing pair/route directory parameters. It is explicit and never inferred.
- Refactor `verified_internal_pair_facts` to return status, verified V3 internal facts, and V1/V2 blockers. A V1/V2 file is a blocker only when exactly matched to one inventory entry by normalized path/device/inode/size/CRC and the inventory remains stable. It is never emitted as an internal fact.
- Produce `discover_unreconciled_sources(oms, sources)` as the single structured fill/cancel scan. If there is any verified legacy blocker, it returns `NeedsReconciliation` with blockers only. Any missing/unregistered/ambiguous/corrupt/replaced evidence returns `EvidenceUnavailable` with empty economic vectors. No blocker and all existing proofs valid returns `Ready` with the existing vectors.

- [x] **Step 1: Write failing Risk tests** for valid quarantined V1 and V2 pairs; a missing inventory; an unregistered legacy file; conflicting or changed inventory identity; a legacy blocker plus unrelated external pending fill/cancel; and a valid V3 pair with an empty inventory.
- [x] **Step 2: Run `crossing_external_residual_v1` and confirm failures** specifically show the structured result is missing and current scan cannot distinguish a verified blocker.

Run: `ctest --test-dir /tmp/gtrader-issue5-lpq-debug --output-on-failure -R '^crossing_external_residual_v1$'`
Expected: test target fails to compile because the structured result and method do not exist.
- [x] **Step 3: Implement structured outcome and verified legacy disposition** and feed the same verified snapshot into fill and cancel discovery so they share one status and blocker set.
- [x] **Step 4: Run the internal pair disposition regression.**

Run: `ctest --test-dir /tmp/gtrader-issue5-lpq-debug --output-on-failure -R '^crossing_external_residual_v1$'`
Expected: 1/1 test passed with V1/V2 blocker-only outcomes and unchanged V3 Ready behavior.
- [x] **Step 5: Commit** the Risk source discovery result and scan changes as `Report quarantined legacy pairs in Risk discovery`.

### Task 3: Preserve fail-closed behavior through every compatibility gate

**Files:**
- Modify: `applications/risk/include/gtrader/risk/durable_quantity_risk_ledger_v1.hpp`
- Modify: `applications/risk/src/durable_quantity_risk_ledger_v1.cpp`
- Modify: `applications/risk/src/durable_risk_consumer_checkpoint_v1.cpp`
- Modify as needed: `applications/risk/src/external_fill_reconciler_v1.cpp`, `applications/risk/src/external_cancel_reconciler_v1.cpp`, `applications/crossing_recovery/src/joint_economic_handoff_v1.cpp`, `applications/ems/src/route_planner_v1.cpp`
- Test: `tests/crossing_external_residual_test.cpp`, `tests/risk_consumer_checkpoint_test.cpp`, `tests/crossing_gro2_route_outbox_v1_test.cpp`, `tests/offline_risk_route_test.cpp`

- [x] **Step 1: Add failing assertions** that each legacy optional API returns `nullopt` for `NeedsReconciliation` and `EvidenceUnavailable`; `apply_all_discovered`/cancel equivalent apply zero; Risk consumer checkpoint capture/verify and Crossing joint handoff do not produce a cut; and the route planner does not advance a plan.
- [x] **Step 2: Run the affected targeted CTests and confirm** any missing gate assertion fails before implementation.

Run: `ctest --test-dir /tmp/gtrader-issue5-lpq-debug --output-on-failure -R '^(crossing_external_residual_v1|risk_consumer_checkpoint_v1|crossing_gro2_route_outbox_v1|offline_risk_route_v1)$'`
Expected: at least one new assertion fails before compatibility and checkpoint integration.
- [x] **Step 3: Implement optional API wrappers** that return only their pending vector for `Ready`, and make combined consumer/checkpoint code use the structured status explicitly while preserving the existing public boolean/optional contract.
- [x] **Step 4: Run all affected targeted CTests** and verify blockers prevent fills, cancels, checkpoints, handoffs, and route advancement without state changes.

Run: `ctest --test-dir /tmp/gtrader-issue5-lpq-debug --output-on-failure -R '^(crossing_external_residual_v1|risk_consumer_checkpoint_v1|crossing_gro2_route_outbox_v1|offline_risk_route_v1)$'`
Expected: all selected tests pass and non-ready results leave economic state and durable cuts unchanged.
- [x] **Step 5: Commit** gate regressions as `Keep Risk publication blocked by legacy disposition`.

### Task 4: Document boundary and verify the complete branch

**Files:**
- Modify: `docs/interfaces/LEGACY_PAIR_QUARANTINE_V1.md`
- Modify: `docs/architecture/ADR-0022-CROSSING-ROUTE-PROVENANCE.md`
- Test: full configured CTest suite

- [x] **Step 1: Update interface and ADR text** to describe the read-only Risk consumer result, lock/cut checks, blocker-only semantics, and unchanged migration/retirement requirement.
- [x] **Step 2: Run `git diff --check`** and review the whole diff for unintended files.

Run: `git diff --check`
Expected: exit status 0 with no whitespace diagnostics.
- [x] **Step 3: Run full Debug and Release builds and serial CTest**; report every failure by name, rerun intermittent failures serially, and preserve any unresolved timing observation.

Run: `cmake --build /tmp/gtrader-issue5-lpq-debug -j4 && ctest --test-dir /tmp/gtrader-issue5-lpq-debug --output-on-failure -j1`
Expected: Debug build succeeds and all registered tests pass.

Run: `cmake -S . -B /tmp/gtrader-issue5-lpq-release -DBUILD_TESTING=ON -DCMAKE_BUILD_TYPE=Release && cmake --build /tmp/gtrader-issue5-lpq-release -j4 && ctest --test-dir /tmp/gtrader-issue5-lpq-release --output-on-failure -j1`
Expected: Release configure/build succeeds and all registered tests pass.
- [x] **Step 4: Obtain an independent whole-branch code review** and resolve every Critical/Important finding with a test-first fix; rerun the affected and full suites.
- [x] **Step 5: Commit** final docs/tests if needed, push the feature branch, open/update the Issue #5 Draft PR, and wait for exact-head Ubuntu/macOS Debug/Release CI before marking the PR ready. Exact head `b368a16fbfe04e1542a078c8ee03e65c3ef772e0` was published as [PR #217](https://github.com/spafee/GTraderPlatform/pull/217), independently reviewed, and merged as `b1c12f8eb8c9783dcc246cdb71d2d1d623903031`. Local Debug/Release each passed 163/163; exact-head push CI passed all four Ubuntu/macOS Debug/Release jobs. The PR merge-preview workflow's macOS Release was cancelled, so the merge was additionally checked by post-merge main CI, which passed all four configurations. See [push CI](https://github.com/spafee/GTraderPlatform/actions/runs/47385545555), [PR CI](https://github.com/spafee/GTraderPlatform/actions/runs/47385596039) and [post-merge main CI](https://github.com/spafee/GTraderPlatform/actions/runs/47391028073).
