# Materialized Retirement Baseline Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Recover current offline Risk and Position from a durable retired-history baseline plus active sources without opening retired Ingress WAL.

**Architecture:** Archive complete covered-prefix economic evidence and implement a neutral GHB1 codec in execution_flow; source_retirement coordinates publication against original consumer checkpoints. Add baseline-aware recovery and successor checkpoints for Risk and Position, then require a single fenced cut in current reads. Keep retained history and the full-origin path.

**Tech Stack:** C++17, CMake/CTest, existing append-only local journals, macOS/Linux.

**Spec:** `docs/superpowers/specs/2026-11-28-materialized-retirement-baseline-design.md`

## Global Constraints

- GHA1, RetiredLineageProofV1 and the GHB1 core codec/verifier belong to execution_flow; source_retirement coordinates GHB1 publication; Risk/Position must not import source_retirement types.
- Old WAL remains retained and immutable; no live orders, venue claims or physical deletion.
- A missing, corrupt or stale baseline yields unavailable, never zero or a partial quantity.
- Existing GRCP1/GPC2 and origin recovery remain readable.
- No successful publication before file and parent fsync, seal validation and post-seal input recheck.

## Review Focus

- A duplicate scoped execution key across old and new streams must be rejected in Position and Risk (Tasks 1, 4).
- A raw late correction of an old fill must close all baseline read, admission and route gates before GTC2 (Tasks 3, 4, 5).
- A valid active append must advance successor checkpoints without changing the immutable old cut (Tasks 3, 4, 5).
- A replaced GHB1 inode with identical bytes must fail persisted-reference recovery (Tasks 2, 3, 4).
- A torn first frame or fsync-uncertain seal must not be treated as an empty archive/baseline (Tasks 1, 2).

---

### Task 1: Historical fact archive GHA1

**Files:**
- Create: `applications/execution_flow/include/gtrader/execution_flow/historical_fact_archive_v1.hpp`
- Create: `applications/execution_flow/src/historical_fact_archive_v1.cpp`
- Modify: `CMakeLists.txt`
- Test: `tests/historical_fact_archive_v1_test.cpp`

**Interfaces:**
- Consumes: `execution::ExecutionIngressJournal` for every registered source, GTM3/GTS1, and each classified correction's GTC2 journal. GHA1 does not assign a retired role.
- Produces: `HistoricalFactArchiveV1::publish(path, registry, manifest, inputs, before_sync)`, `recover(path, expected_cut)`, `bound_cut()`, `sources()` and `facts()`. Each covered cut includes path, device/inode, byte length/CRC and classified sequence-to-frame boundary; correction records bind GTC2 path, device/inode, byte length and CRC. Task 2 supplies the retired-role/terminal proof and defines `HistoricalBaselineReferenceV1`.

- [x] **Step 1: Write failing archive tests.** Publish one old fill, active fill, cancel and active-epoch revision-linked correction of the old fill; assert recovered facts and per-source covered cuts equal original evidence, without trusting a caller-selected retired role. Pair the byte cut after sequence 1 with a claimed sequence 2 watermark; archive validation rejects. Change active WAL or GTC2 bytes while preserving sequence, replace either inode, or remove either; evidence verification rejects. Assert duplicate key/revision, torn first frame, corrupt checksum, archive inode replacement and failed fsync return unavailable; old WAL bytes/identity unchanged.
- [x] Retrospectively compile the PR that introduced the GHA1 test (`a953a21`) against its parent (`83e6a409be5a`); compilation fails because `historical_fact_archive_v1.hpp` is absent. This reproduces the missing-interface RED; the original CTest transcript was not retained.
- [x] **Step 3: Implement the header, bounded canonical GHA1 codec and sealed publisher/recovery.** Match existing no-follow, CRC and file/parent fsync patterns in source_registry and successor_manifest. Make every fact required by GRK/OMS/Position replay addressable by its scoped key.
- [x] **Step 4: Run archive test, then all Debug CTest; require PASS.**
- [x] **Step 5: Commit only Task 1 files.**

### Task 2: Combined GHB1 publisher and immutable cut

**Files:**
- Create: `applications/execution_flow/include/gtrader/execution_flow/materialized_baseline_format_v1.hpp`
- Create: `applications/execution_flow/src/materialized_baseline_format_v1.cpp`
- Create: `applications/execution_flow/include/gtrader/execution_flow/retired_lineage_proof_v1.hpp`
- Create: `applications/execution_flow/src/retired_lineage_proof_v1.cpp`
- Create: `applications/source_retirement/include/gtrader/source_retirement/materialized_baseline_v1.hpp`
- Create: `applications/source_retirement/src/materialized_baseline_v1.cpp`
- Modify: `applications/source_retirement/include/gtrader/source_retirement/retirement_transition_v1.hpp`
- Modify: `applications/source_retirement/src/retirement_transition_v1.cpp`
- Modify: `applications/source_retirement/include/gtrader/source_retirement/successor_manifest_v1.hpp`
- Modify: `applications/source_retirement/src/successor_manifest_v1.cpp`
- Modify: `applications/source_retirement/include/gtrader/source_retirement/current_retirement_view_v1.hpp`
- Modify: `applications/source_retirement/src/current_retirement_view_v1.cpp`
- Modify: `CMakeLists.txt`
- Test: `tests/materialized_baseline_v1_test.cpp`

**Interfaces:**
- Consumes: Task 1 GHA1, `DurableCurrentLineageAnchorV1`, GRCP1/GPC2, OMS/GRK and source cuts.
- Produces: `execution_flow::RetiredLineageProofV1::recover(gtrt_path, gtm4_path, gtm5_path, archive, registry, current_manifest)`, `execution_flow::MaterializedBaselineFormatV1::recover(path, expected_cut, lineage_proof)` and `source_retirement::MaterializedBaselineV1::publish(path, retired, anchor, history, current, archive, before_sync)`, `recover(path, expected_cut)`, `reference()`. The lower proof validates retired role and additive lineage without a source_retirement dependency. The core format exposes neutral `lots()`, `risk_liabilities()` and `covered_cuts()`; consumers use its shared verifier and independently check domain evidence.

- [x] **Step 1: Write failing publication tests.** Independently rebuild GRK/OMS liabilities and Position lots from origin, verify GRCP1/GPC2 bound input cuts, and compare rebuilt values to proposed neutral GHB1 records. Independently recover retired role/GTM4/GTM5 lineage without source_retirement objects. Skewed Risk, Position, OMS, GTM5, active watermark or archive cut rejects. Torn frame, uncertain seal, inode replacement reject. Old WAL bytes remain unchanged.
- [x] Retrospectively compile the PR #64 test (`3c854f7`) against its parent (`338ccda7deda`); compilation fails because `materialized_baseline_v1.hpp` is absent. Original focused-test transcript was not retained.
- [x] **Step 3: Extract pure GTRT1/GTM4/GTM5 lineage codec/semantic verification and implement neutral GHB1 codec/verifier in execution_flow; implement sealed coordinator in source_retirement with post-seal input recheck.** Bind original checkpoint cuts and archive; never infer a current result from stored totals alone.
- [x] **Step 4: Run focused test and full Debug CTest; require PASS.**
- [x] **Step 5: Commit only Task 2 files.**

### Task 3: Baseline-aware Risk replay and GRCP2

**Files:**
- Modify: `applications/risk/include/gtrader/risk/durable_quantity_risk_ledger_v1.hpp`
- Modify: `applications/risk/src/durable_quantity_risk_ledger_v1.cpp`
- Modify: `applications/risk/src/quantity_risk_ledger_v1.cpp`
- Modify: the existing GRCP1 publisher/verifier implementation and header in `applications/risk/`
- Test: `tests/risk_consumer_checkpoint_test.cpp`, `tests/durable_risk_correction_test.cpp`

**Interfaces:**
- Consumes: verified Task 1 archive and Task 2 reference.
- Produces: explicit `recover_from_baseline(..., HistoricalBaselineReferenceV1)` and GRCP2 capture/verify entry points. Preserve existing constructors and live consume APIs.

- [x] **Step 1: Add failing tests.** Instrument old Ingress open as forbidden; recover old fill and cancel liabilities through GHA1, append active fill, advance GRCP2 and restart. Duplicate identity, raw late correction, same-watermark changed active prefix, stale/corrupt baseline, mismatched OMS/GRK and identical-content inode replacement must reject admission, route and read.
- [x] Retrospectively compile the PR #65 test (`04cc7cd`) against its parent (`3c854f753bd8`); compilation fails because `DurableQuantityRiskLedgerV1::recover_from_baseline` is absent. Original focused-test transcript was not retained.
- [x] **Step 3: Refactor internal replay verification to accept a verified fact plus stream; add archive-aware source scan and GRCP2.** Public live `consume_fill` still verifies Ingress. Replay full GRK/OMS; never release capacity from a stored total alone.
- [x] **Step 4: Run focused and full Debug CTest; require PASS.**
- [x] **Step 5: Commit only Task 3 files.**

### Task 4: Baseline-aware Position projection and GPC3

**Files:**
- Modify: `applications/position_projection/include/gtrader/positions/position_delta_projection_v2.hpp`
- Modify: `applications/position_projection/src/position_delta_projection_v2.cpp`
- Modify: `applications/position_projection/include/gtrader/positions/durable_position_checkpoint_v2.hpp`
- Modify: `applications/position_projection/src/durable_position_checkpoint_v2.cpp`
- Test: `tests/position_cross_source_correction_test.cpp`, `tests/current_retirement_view_v1_test.cpp`

**Interfaces:**
- Consumes: verified Task 1 archive, Task 2 reference and active watermark floor.
- Produces: explicit `rebuild_from_baseline(..., HistoricalBaselineReferenceV1)` and GPC3 capture/verify entry points. Preserve origin projection and GPC2.

- [x] **Step 1: Add failing tests.** Prohibit old Ingress open; recover old lots, append active fill and advance GPC3. Reject duplicate scoped identity, unclassified active event, raw old-target correction, same-watermark changed active prefix, stale baseline and replaced inode; compare full-origin lots and identities.
- [x] Retrospectively compile the PR #66 test (`dc643ed`) against its parent (`04cc7cd88031`); compilation fails because `DurablePositionCheckpointV2::capture_baseline` and `verify_baseline` are absent. Original focused-test transcript was not retained.
- [x] **Step 3: Implement archive-seeded projection and successor checkpoint verification.** Only apply facts after saved active floors; recheck raw active correction targets at read and checkpoint gates.
- [x] **Step 4: Run focused and full Debug CTest; require PASS.**
- [x] **Step 5: Commit only Task 4 files.**

### Task 5: Current combined read and correction rollover

**Files:**
- Modify: `applications/source_retirement/include/gtrader/source_retirement/current_retirement_view_v1.hpp`
- Modify: `applications/source_retirement/src/current_retirement_view_v1.cpp`
- Modify: `applications/source_retirement/include/gtrader/source_retirement/successor_manifest_v1.hpp`
- Modify: `applications/source_retirement/src/successor_manifest_v1.cpp`
- Test: `tests/current_retirement_view_v1_test.cpp`

**Interfaces:**
- Consumes: Task 2 GHB1, Task 3 GRCP2 and Task 4 GPC3.
- Produces: explicit baseline-aware `read_combined` overload returning the same `CurrentRetirementReadV1` with a shared fenced Risk/Position/manifest/source cut.

- [x] **Step 1: Add failing end-to-end tests.** Old Ingress open prohibition; compare full origin after active append. Reject all one-sided consumer skew and raw old-target correction before/after GTC2. Reconcile through origin, publish new GHA1/GHB1 covering the active correction and its GTC2/OMS/GRK cuts, advance checkpoint pair, then restart from the new active watermarks without replaying the correction twice.
- [x] Retrospectively compile the PR #67 test (`209b8b6`) against its parent (`dc643ed3fd4d`); compilation fails because the baseline has no current combined-read overload with the cumulative evidence arguments. Original focused-test transcript was not retained.
- [x] **Step 3: Add baseline-aware historical prefix and combined cut gates.** Never auto-fallback when an expected baseline fails; explicit origin recovery remains available.
- [x] **Step 4: Run macOS Debug and Release CTest; require all tests pass.**
- [x] **Step 5: Commit only Task 5 files.**

### Task 6: Exact-head delivery

**Files:** No new source files.

**Interfaces:** Consumes all five task commits; produces reviewable Draft PR and verified merged main.

- [x] **Step 1: Inspect full diff, scope and all local tests; request independent review and resolve findings.**
- [x] **Step 2: Push a `codex/` branch and create a Draft PR.**
- [x] **Step 3: Verify exact-head Ubuntu/macOS Debug/Release CI, merge under the existing authorization, then verify post-merge main CI.**
- [x] **Step 4: Report exact commits, test evidence, Issue updates and remaining offline/live boundaries.**

## Reconciliation with merged implementation

The implementation plan above was delivered as an evolving sequence of PRs and was extended by the cumulative multi-retired baseline. In particular, PR #94 subsumes the one-retired GHB1/GTM5 path and adds multi-retired GHB2, paired GRCP3/GPC4 checkpoints, correction Refresh, and the current combined read. See `docs/verification/2026-11-29-multi-retired-baseline.md` for source-level scope, local Debug/Release results, independent review, exact-head CI, post-merge CI, and explicit boundaries.

The checked functional, test, review, and delivery items are supported by that merged implementation and its recorded evidence; the unchecked RED-run items remain unchecked because their historical output was not retained. These historical transcript gaps do not indicate an outstanding implementation acceptance gate.
