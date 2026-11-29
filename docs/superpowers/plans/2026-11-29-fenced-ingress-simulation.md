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
- Add `[[nodiscard]] bool durable_report_matches(const TradeReportV1& report) const;` to `ExecutionIngressJournal`. It returns true only for the exact economic report in recovered pending state or applied Ledger, after current WAL path identity and full observed byte-cut/CRC checks. Add `IngressDurableWalCutV1 { std::uint64_t byte_size; std::uint32_t crc32; }` and `[[nodiscard]] std::optional<IngressDurableWalCutV1> durable_wal_cut() const;` to expose only a currently verified named WAL cut. Neither query appends, repairs, creates files or advances state.

- [ ] **Step 1: Write failing proof tests.** Check true immediately after `commit_durable()` and after `apply_committed()`/restart; false for same sequence with changed execution ID, quantity or price, missing report, replaced path and same-inode truncation. Check the cut has the exact observed byte size/CRC before/after replay and becomes unavailable after tampering. Assert file bytes and Ledger size unchanged by every query.
- [ ] **Step 2: Run the red test.** Build `gtrader_execution_ingress_journal_test` in `/tmp/gtrader-fenced-debug`; expect missing method compile failure.
- [ ] **Step 3: Implement the query.** Reuse the Journal's canonical `encode(...)` comparison, recovered `pending_`/Ledger identity lookup, `path_identity_matches()` and `wal_cut_matches()`; do not call `commit_durable()` from this query.
- [ ] **Step 4: Run targeted CTest.** `cmake --build /tmp/gtrader-fenced-debug --target gtrader_execution_ingress_journal_test -j 8 && ctest --test-dir /tmp/gtrader-fenced-debug -R '^execution_ingress_journal$' --output-on-failure` must pass.
- [ ] **Step 5: Commit.** Stage only the Journal header/source/test; commit `feat(ingress): prove exact durable report read-only`.

### Task 2: Durable source binding and serialized simulated effect

**Files:**
- Modify: `runtime/include/gtrader/runtime/simulated_epoch_fence_v1.hpp`
- Modify: `runtime/src/simulated_epoch_fence_v1.cpp`
- Modify: `tests/simulated_epoch_fence_v1_test.cpp`

**Interfaces:**
- Add `SimulatedFenceSourceBindingV1` with fixed scope, stream tenant/producer/partition/epoch, normalized absolute WAL path, device/inode, and first producer sequence; comparison is exact. `bind_source(const SimulatedFenceSourceBindingV1&)` durably appends one new versioned GFE1 kind before the adapter's first grant, or verifies exact replay. A granted/effected legacy log without binding returns unavailable to this method; generic old grant/submit remain compatible.
- Add `submit_durable(token, operation_id, payload, durable_effect, after_effect_hook)` returning `SimulatedFenceSubmitV1`. `durable_effect` is a nonreentrant `std::function<bool()>` called only for a new effect under the same fresh-descriptor lock and validated term as `submit()`. On false/throw, no effect frame is appended; on true the existing effect frame is synced. Prior matching effects return Replay without invoking the callback; conflicting payloads return Conflict. The optional test hook runs after callback success and before effect append under the lock.

- [ ] **Step 1: Write binding and ordering tests.** Exact binding replay succeeds; changed scope/stream/epoch/path/identity/first sequence fails; empty legacy log may bind, granted legacy log cannot; generic grant/submit still replay; stale token rejects before callback; callback false/throw does not append an effect; the hook pause prevents a new grant from overtaking an already-entered callback.
- [ ] **Step 2: Run the red test.** Build `gtrader_simulated_epoch_fence_v1_test`; expect missing binding/callback declarations.
- [ ] **Step 3: Extend GFE1 parser and writer.** Add one canonical binding frame kind with exact length/checksum/commit parsing and stable path bytes; reject duplicate or late binding, symlinks and hard-link aliases. Keep existing frames and tail recovery behavior; validate binding before the adapter grant without changing generic simulator calls.
- [ ] **Step 4: Add the serialized callback method.** Reuse the same `operation_mutex_`, fresh `flock`, `load`, token/payload checks and effect append as `submit()`; catch callback exceptions as unavailable. The callback cannot reenter the simulator.
- [ ] **Step 5: Verify and commit.** Run targeted simulator CTest and its existing fork/partial-write cases, stage only Task 2 files, commit `feat(runtime): bind simulated fence to durable source`.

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

- [ ] **Step 1: Write adapter red tests.** Grant then commit one economic report; same report replay does not change WAL bytes or Ledger size; same operation ID with changed field conflicts before Ingress; stale token, wrong stream/epoch/scope/path/file and skipped sequence invoke no Ingress callback and create no `.gap` file.
- [ ] **Step 2: Run the red test.** Configure/build `gtrader_fenced_ingress_simulation_v1_test` in `/tmp/gtrader-fenced-debug`; expect missing target/header failure.
- [ ] **Step 3: Implement canonical encoding and source preflight.** Use `report.envelope.producer_sequence` as operation ID, exact expected file identity and `journal.stream()/path()/file_identity()`, first/next sequence checks, `durable_wal_cut()` for the exact byte cut, and `durable_report_matches()` for WAL-only or prior-effect replay.
- [ ] **Step 4: Implement commit mapping.** Call `submit_durable()` with a callback that returns true only for exact `DurableCommitted` or existing exact Replay evidence; after effect sync recheck named WAL identity and byte cut before returning Applied. On uncertain Journal/simulator outcome or callback exception, close this adapter until explicit recovery; a simple stale-token rejection does not poison authority.
- [ ] **Step 5: Verify and commit.** Run targeted adapter, simulator and Journal tests; stage only Task 3 files; commit `feat(sim): fence offline Ingress durable commit`.

### Task 4: Deterministic fault/restart acceptance and integration

**Files:**
- Modify: `tests/fenced_ingress_simulation_v1_test.cpp`
- Create: `docs/verification/2026-11-29-fenced-ingress-simulation-acceptance.md`

**Interfaces:**
- Tests use barriers/pipes and injected write/sync hooks, not sleeps as race decisions. The evidence records simulator term/effect count, WAL path/device/inode/cut/sequence, ACK level and exact fault/restart result.

- [ ] **Step 1: Add two-owner race tests.** If old callback/effect sync precedes grant, effect is in prior term; if grant precedes old callback, stale token cannot enter it. While old Journal holds writer lock, successor is WriterBusy/unavailable; after old-owner close/restart it may reconcile the exact WAL.
- [ ] **Step 2: Add fault-window tests.** Inject failure before Ingress fsync, WAL-only commit before simulator effect, uncertain simulator sync, ACK loss after both durable, torn effect frame, complete corrupt frame, WAL and authority path replacement, same-inode WAL truncation, and callback-to-effect replacement pause. Verify no false ACK, no second economic fact, and fail-closed replay when WAL proof is absent.
- [ ] **Step 3: Add business-boundary tests.** Confirm `commit()` never reports `BusinessApplied`, pending report blocks a different report until `journal.apply_committed()` or verified recovery, and mismatched scope/source/sequence makes no sidecar or external effect.
- [ ] **Step 4: Run affected Debug/Release tests and full CTest.** Use separate `/tmp/gtrader-fenced-final-debug` and `-release` CMake builds; run full `ctest --output-on-failure` and repeat the targeted fault test with bounded repetitions. Record actual commands and counts.
- [ ] **Step 5: Record evidence and commit.** State the two-file atomicity and cross-host limits, exact local test results and SHA; stage only test/evidence files, commit `test(sim): exercise fenced Ingress recovery windows`.
- [ ] **Step 6: Review and integrate.** Obtain independent review, push updated Draft PR #99, require exact-head Ubuntu/macOS × Debug/Release Configure/Build/Test success, then merge under existing authorization and verify post-merge main CI. Update Issue #4 with proven and unproven acceptance; leave it open for real HA and broader recovery requirements.
