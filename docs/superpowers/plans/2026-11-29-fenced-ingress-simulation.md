# Offline Fenced Ingress Simulation Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Bind the existing local epoch/fencing simulator to one real Execution Ingress Journal durable commit without granting a stale owner a new simulated durable ACK.

**Architecture:** Keep source authority in the simulator log and GTW6 report authority in the existing Ingress WAL. A new simulator binding frame fixes the exact stream, path and file identity before adapter grants; its serialized callback orders an Ingress commit before an effect frame. A simulation-only adapter verifies the exact report read-only on replay and refuses ACK when either log or named file identity is uncertain.

**Tech Stack:** C++20, POSIX local files/flock/fsync, CMake/CTest, macOS AppleClang and Linux CI.

**Spec:** `docs/superpowers/specs/2026-11-29-fenced-ingress-simulation-design.md`

## Global Constraints

- Simulation/offline only: no real Gateway, venue ACK, order, live leader election, cross-host HA claim, WAL deletion or production deployment.
- One fixed `IngressStreamV1`, normalized absolute non-symlink WAL pathname/device/inode, configured first producer sequence and simulator scope per adapter.
- Preserve existing GTW6 bytes and generic `SimulatedEpochFenceV1::grant()/submit()` behavior; legacy granted logs without source binding are unavailable only to the new adapter.
- A successful adapter result means durable evidence in both logs and unchanged exact WAL path/cut; `BusinessApplied` remains separate.
- A lost or uncertain sync is unavailable, never a speculative durable ACK; complete corrupt frames are not silently skipped.
- Each code PR needs independent review and exact-head Ubuntu/macOS × Debug/Release CI, then post-merge main CI; Issue #4 remains open for real cross-host and full recovery acceptance.

## Review Focus

- A simulator effect that survives while its WAL is replaced or truncated must not replay as a durable report (Task 1 and Task 4 tests).
- A WAL-only durable report after simulator effect failure must be reconciled exactly once by the next valid owner without adding a second economic fact (Task 3 and Task 4 tests).
- An old owner holding the Ingress writer lock after a new term must be fenced through the adapter; the new owner must report WriterBusy until that descriptor closes (Task 4 tests).
- A mismatched source epoch, stream, path alias, file identity or first/next sequence must not invoke Ingress or write a `.gap` sidecar (Task 2 and Task 3 tests).
- Callback throw, partial write and uncertain fsync must not append an acknowledged effect or expose `BusinessApplied` (Task 2 and Task 4 tests).

---

### Task 1: Exact read-only Ingress durable report proof

**Files:**
- Modify: `applications/execution_ingress/include/gtrader/execution/ingress_journal.hpp`
- Modify: `applications/execution_ingress/src/ingress_journal.cpp`
- Modify: `tests/execution_ingress_journal_test.cpp`

**Interfaces:**
- Add `[[nodiscard]] bool durable_report_matches(const TradeReportV1& report) const;` to `ExecutionIngressJournal`. It returns true only for the exact economic report in recovered pending state or applied Ledger, after current WAL path identity and full observed byte-cut/CRC checks. Reuse the existing `validated_wal_cut()` for the verified named WAL byte size and CRC; do not add a second cut API. The new query neither appends, repairs, creates files nor advances state.

- [x] **Step 1: Write failing proof tests.** Check true immediately after `commit_durable()` and after `apply_committed()`/restart; false for same sequence with changed execution ID, quantity or price, missing report, replaced path and same-inode truncation. Check the cut has the exact observed byte size/CRC before/after replay and becomes unavailable after tampering. Assert file bytes and Ledger size unchanged by every query. Added in PR #99 commit `ba07267`; acceptance includes exact replay and file replacement/truncation fail-closed cases. Original pre-implementation output was not retained.
- [x] **Step 2: Confirm the missing-method RED.** Original build output was not retained. PR #99's updated `execution_ingress_journal_test.cpp` was compiled against first-parent baseline `bccdf2d68d8f617262328134b6db2442154d0593` and failed because `ExecutionIngressJournal::durable_report_matches` did not exist.
- [x] **Step 3: Implement the query.** Reuse the Journal's canonical `encode(...)` comparison, recovered `pending_`/Ledger identity lookup, `path_identity_matches()` and `wal_cut_matches()`; do not call `commit_durable()` from this query. Implemented in PR #99 commit `ba07267`.
- [x] **Step 4: Run targeted CTest.** `cmake --build /tmp/gtrader-fenced-debug --target gtrader_execution_ingress_journal_test -j 8 && ctest --test-dir /tmp/gtrader-fenced-debug -R '^execution_ingress_journal$' --output-on-failure` must pass. Full final Debug/Release suites passed 72/72, and the final targeted Journal/simulator/adapter group passed 3/3 in each configuration.
- [x] **Step 5: Commit.** Stage only the Journal header/source/test; commit `feat(ingress): prove exact durable report read-only`. PR #99 contains the scoped commit `ba0726777a2e996cafe8c1bd9d69627a8aa72388`.

### Task 2: Durable source binding and serialized simulated effect

**Files:**
- Modify: `runtime/include/gtrader/runtime/simulated_epoch_fence_v1.hpp`
- Modify: `runtime/src/simulated_epoch_fence_v1.cpp`
- Modify: `tests/simulated_epoch_fence_v1_test.cpp`

**Interfaces:**
- Add `SimulatedFenceSourceBindingV1` with fixed scope, stream tenant/producer/partition/epoch, normalized absolute WAL path, device/inode, and first producer sequence; comparison is exact. `bind_source(const SimulatedFenceSourceBindingV1&)` durably appends one new versioned GFE1 kind before the adapter's first grant, or verifies exact replay. A granted/effected legacy log without binding returns unavailable to this method; generic old grant/submit remain compatible.
- Add `submit_durable(token, operation_id, payload, durable_effect, after_effect_hook)` returning `SimulatedFenceSubmitV1`. `durable_effect` is a nonreentrant `std::function<bool()>` called only for a new effect under the same fresh-descriptor lock and validated term as `submit()`. On false/throw, no effect frame is appended; on true the existing effect frame is synced. Prior matching effects return Replay without invoking the callback; conflicting payloads return Conflict. The optional test hook runs after callback success and before effect append under the lock.

- [x] **Step 1: Write binding and ordering tests.** Exact binding replay succeeds; changed scope/stream/epoch/path/identity/first sequence fails; empty legacy log may bind, granted legacy log cannot; generic grant/submit still replay; stale token rejects before callback; callback false/throw does not append an effect; the hook pause prevents a new grant from overtaking an already-entered callback. The acceptance record documents these cases; original RED output was not retained.
- [x] **Step 2: Confirm the missing-binding RED.** PR #99's updated `simulated_epoch_fence_v1_test.cpp` was compiled against first-parent baseline `ba0726777a2e996cafe8c1bd9d69627a8aa72388` and failed because `SimulatedFenceSourceBindingV1` was not declared.
- [x] **Step 3: Extend GFE1 parser and writer.** Add one canonical binding frame kind with exact length/checksum/commit parsing and stable path bytes; reject duplicate or late binding, symlinks and hard-link aliases. Keep existing frames and tail recovery behavior; validate binding before the adapter grant without changing generic simulator calls. Implemented in PR #99 commit `3f9d4cf`.
- [x] **Step 4: Add the serialized callback method.** Reuse the same `operation_mutex_`, fresh `flock`, `load`, token/payload checks and effect append as `submit()`; catch callback exceptions as unavailable. The callback cannot reenter the simulator. Implemented in PR #99 commit `3f9d4cf`.
- [x] **Step 5: Verify and commit.** Run targeted simulator CTest and its existing fork/partial-write cases, stage only Task 2 files, commit `feat(runtime): bind simulated fence to durable source`. Exact-head Debug/Release full CTest passed 72/72 each; targeted final tests passed 3/3 in both configurations.

### Task 3: Simulation-only Ingress adapter and canonical payload

**Files:**
- Create: `applications/ingress_fencing_sim/include/gtrader/ingress_fencing_sim/fenced_ingress_simulation_v1.hpp`
- Create: `applications/ingress_fencing_sim/src/fenced_ingress_simulation_v1.cpp`
- Create: `tests/fenced_ingress_simulation_v1_test.cpp`
- Modify: `CMakeLists.txt`

**Interfaces:**
- Add simulation-only `FencedIngressSimulationV1`, linked in a separate target `gtrader_fenced_ingress_sim` against `gtrader_fencing_sim` and `gtrader_execution_ingress`; no normal Ingress/production target links back to it.
- Constructor fixes a `SimulatedEpochFenceV1&`, `ExecutionIngressJournal&`, expected `SimulatedFenceSourceBindingV1`, and a test-only callback-to-effect hook. `grant(owner_id)` binds/verifies source before calling the simulator grant. `commit(token, TradeReportV1)` returns `Applied`, `Replay`, `Fenced`, `Conflict` or `Unavailable`, with only the first two proving exact durable report evidence. `apply_committed()` is not called by this adapter.
- Canonical payload version 1 is little-endian: a version byte, binding byte length and CRC32 fingerprint, then `EventEnvelopeV1` fields `event_id, tenant_id, partition_key, producer_id, producer_sequence, correlation_id, causation_id, schema_version`, then report fields `execution_id, order_id, order_revision, account_id, venue_session_id, venue_id, instrument_id, side, quantity_lots, price_ticks` with fixed widths and no C++ padding; reject payload beyond 1024 bytes. The fingerprint is computed over the exact canonical binding bytes; it never substitutes for an exact source/path comparison.

- [x] **Step 1: Write adapter red tests.** Grant then commit one economic report; same report replay does not change WAL bytes or Ledger size; same operation ID with changed field conflicts before Ingress; stale token, wrong stream/epoch/scope/path/file and skipped sequence invoke no Ingress callback and create no `.gap` file. The final acceptance record covers these negative and replay cases; original RED output was not retained.
- [x] **Step 2: Confirm the missing-adapter RED.** PR #99's new `fenced_ingress_simulation_v1_test.cpp` was compiled against first-parent baseline `3f9d4cffd49a8a57d5c678854e3f51f9edab9ffc` and failed because `fenced_ingress_simulation_v1.hpp` did not exist.
- [x] **Step 3: Implement canonical encoding and source preflight.** Use `report.envelope.producer_sequence` as operation ID, exact expected file identity and `journal.stream()/path()/file_identity()`, first/next sequence checks, the existing `validated_wal_cut()` for the exact byte cut, and `durable_report_matches()` for WAL-only or prior-effect replay. Implemented in PR #99 commit `8badc7f`.
- [x] **Step 4: Implement commit mapping.** Call `submit_durable()` with a callback that returns true only for exact `DurableCommitted` or existing exact Replay evidence; after effect sync recheck named WAL identity and byte cut before returning Applied. On uncertain Journal/simulator outcome or callback exception, close this adapter until explicit recovery; a simple stale-token rejection does not poison authority. Implemented in PR #99 commit `8badc7f`.
- [x] **Step 5: Verify and commit.** Run targeted adapter, simulator and Journal tests; stage only Task 3 files; commit `feat(sim): fence offline Ingress durable commit`. PR #99 records the exact implementation commit and final Debug/Release verification.

### Task 4: Deterministic fault/restart acceptance and integration

**Files:**
- Modify: `tests/fenced_ingress_simulation_v1_test.cpp`
- Create: `docs/verification/2026-11-29-fenced-ingress-simulation-acceptance.md`

**Interfaces:**
- Tests use barriers/pipes and injected write/sync hooks, not sleeps as race decisions. The evidence records simulator term/effect count, WAL path/device/inode/cut/sequence, ACK level and exact fault/restart result.

- [x] **Step 1: Add two-owner race tests.** If old callback/effect sync precedes grant, effect is in prior term; if grant precedes old callback, stale token cannot enter it. While old Journal holds writer lock, successor is WriterBusy/unavailable; after old-owner close/restart it may reconcile the exact WAL. The final acceptance record verifies both ordering outcomes.
- [x] **Step 2: Add fault-window tests.** Inject failure before Ingress fsync, WAL-only commit before simulator effect, uncertain simulator sync, ACK loss after both durable, torn effect frame, complete corrupt frame, WAL and authority path replacement, same-inode WAL truncation, and callback-to-effect replacement pause. Verify no false ACK, no second economic fact, and fail-closed replay when WAL proof is absent. See the final acceptance record's fault/restart matrix.
- [x] **Step 3: Add business-boundary tests.** Confirm `commit()` never reports `BusinessApplied`, pending report blocks a different report until `journal.apply_committed()` or verified recovery, and mismatched scope/source/sequence makes no sidecar or external effect. The acceptance record verifies the adapter result remains separate from business application and that no mismatched source writes a `.gap` sidecar.
- [x] **Step 4: Run affected Debug/Release tests and full CTest.** Use separate `/tmp/gtrader-fenced-final-debug` and `-release` CMake builds; run full `ctest --output-on-failure` and repeat the targeted fault test with bounded repetitions. Record actual commands and counts. Final full CTest: 72/72 Debug and Release; targeted adapter test repeated 20/20 before review fixes, then final targeted Journal/simulator/adapter tests 3/3 in each configuration.
- [x] **Step 5: Record evidence and commit.** State the two-file atomicity and cross-host limits, exact local test results and SHA; stage only test/evidence files, commit `test(sim): exercise fenced Ingress recovery windows`. Final branch head `b17fe47b0c989642a4ce01d58f83b98a2eb48e40`; acceptance record states the remaining two-file and cross-host limits.
- [x] **Step 6: Review and integrate.** Obtain independent review, push updated Draft PR #99, require exact-head Ubuntu/macOS × Debug/Release Configure/Build/Test success, then merge under existing authorization and verify post-merge main CI. Update Issue #4 with proven and unproven acceptance; leave it open for real HA and broader recovery requirements. Independent read-only review findings and fixes are recorded in the PR body; final exact-head run `46274818690` passed all four jobs. PR #99 merged as `b579cbaf31c1d05ed60a1d23276e7df3d7f08188`; post-merge main run `46275305178` passed four configurations. Issue #4 was updated while open in comments [#7254757037](https://github.com/spafee/GTraderPlatform/issues/4#issuecomment-7254757037) and [#7257709951](https://github.com/spafee/GTraderPlatform/issues/4#issuecomment-7257709951). Real HA and broader recovery remain open.

**Historical RED reproduction (2026-12-09):** Compiled each PR #99 task's test source against the first-parent baseline of its implementation commit with `c++ -std=c++20 -fsyntax-only`. Task 1 failed on missing `durable_report_matches`; Task 2 failed on missing `SimulatedFenceSourceBindingV1`; Task 3 failed on missing `fenced_ingress_simulation_v1.hpp`. The original build logs remain unavailable; these are retrospective baseline reproductions.
