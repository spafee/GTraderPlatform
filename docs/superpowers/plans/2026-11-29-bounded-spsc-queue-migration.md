# Shared Bounded SPSC Queue Migration Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Replace the duplicated ring transport in Execution Projection and EMS with one bounded, preallocated SPSC queue while retaining each domain's authorization and recovery behavior.

**Architecture:** A header-only runtime queue owns slots, atomic indices, thread binding, and reserve/publish/abort visibility. `OwnedIngressBridgeV1` and `GatewayClaimQueueV1` adapt their existing status and provenance contracts to the queue; their business checks and durable Outbox ordering remain local. Migrate and verify the first domain before the second.

**Tech Stack:** C++20, CMake/CTest, AppleClang and Linux GCC/Clang, Python 3 for trace and benchmark harnesses.

**Spec:** `docs/superpowers/specs/2026-11-29-bounded-spsc-queue-migration-design.md`

## Global Constraints

- Simulated/offline only; no real orders, production Gateway, WAL format change, file deletion, or permission/Secrets change.
- No allocation, storage syscall, mutex, condition wait, or durable ACK wait in producer/consumer operations; construction may allocate.
- Queue has one producer and one consumer, no live ownership transfer, and requires joined threads before destruction.
- Preserve GRC1 mismatched-session Unknown behavior; GRC2 rejects mismatched session before claim.
- Preserve reserve capacity → persist Outbox Unknown → publish claim, with abort on failure.
- Each code PR requires review, exact-head Ubuntu/macOS × Debug/Release CI, then post-merge main CI; do not treat a design-only CI as implementation evidence.

## Review Focus

- A paused reservation while the consumer closes must not appear in `try_pop()` and must release the in-flight close bit on publish or abort (Task 3 tests).
- A full ring at the final representable index must return sequence exhaustion without advancing or corrupting a published entry (Task 1 tests).
- Rebinding from a wrong producer thread must not read an incompletely published `thread::id` (Task 1 and Task 2 tests).
- A stale GRC1 venue session must retain an already durable Unknown claim at the queue front; GRC2 must still reject before the claim (Task 3 tests).
- A consumer that sees empty while the producer is reserving must never observe the unpublished slot, including after abort and retry (Task 1 and Task 3 tests).

---

### Task 1: Runtime queue contract and benchmark baseline

**Files:**
- Create: `runtime/include/gtrader/runtime/bounded_spsc_queue_v1.hpp`
- Create: `tests/bounded_spsc_queue_v1_test.cpp`
- Create: `tests/spsc_migration_benchmark.cpp`
- Create: `tools/benchmark_spsc_migration.py`
- Create: `tests/spsc_migration_benchmark_test.py`
- Modify: `CMakeLists.txt`

**Interfaces:**
- Produce `template<class T,class Index=std::uint64_t> class BoundedSpscQueueV1` in `gtrader::runtime`, with `Index` an unsigned integer for deterministic narrow-index tests.
- Constructor `explicit BoundedSpscQueueV1(std::size_t capacity)`; `valid() const noexcept`; `bind_producer() noexcept`, `bind_consumer() noexcept`; `try_emplace(Args&&...) noexcept`, `try_reserve(Args&&...) noexcept`, `publish_reserved() noexcept`, `abort_reserved() noexcept`; `front() noexcept` returning status and a consumer-only `const T*` valid until that consumer's next take; `try_take() noexcept` returning status and `std::optional<T>`; `pending() const noexcept` returning one bounded snapshot.
- Common status `QueueStatusV1` distinguishes `Ok`, `Empty`, `Full`, `WrongThread`, `InvalidConfig`, `AlreadyReserved`, `NoReservation`, and `SequenceExhausted`. Producer and consumer binding each publish a thread ID once; repeated binding on the same thread returns `Ok`. Domain wrappers keep their own rebind rules.
- `T` must have nothrow move construction/destruction; each producer emplacement must be nothrow constructible. No type-dependent allocation in queue operations.

- [x] **Step 1: Write the failing queue tests.** Assert capacity 0 and capacity beyond `Index` representability invalid; capacity 1/2 FIFO across wraps; full/empty unchanged indices; reserve invisible until publish; abort then retry retains prior entries; abort after publish preserves the published value; wrong-thread producer/consumer and concurrent bind attempts; bounded `pending()` under progress; `std::uint8_t` index exhaustion after repeated push/take; joined-thread destruction and two-thread monotonic stress with bounded timeout.
- [x] **Step 2: Confirm the missing-interface failure.** The original command output was not retained. Retrospectively compiled PR #98's queue test against its first-parent baseline `2297dd1c754a64923b6464bd81d24632d56a6f2e`; compilation failed because `gtrader/runtime/bounded_spsc_queue_v1.hpp` was absent.
- [x] **Step 3: Implement the queue.** Use `std::vector<std::optional<T>>` fixed at construction, release/acquire publication and recycling, nonwrapping `Index` checks, atomic bind state and bounded one-shot `pending()`; preserve a reserved slot until publish or abort. Add the test target to CMake.
- [x] **Step 4: Verify queue and benchmark fixture.** Run `cmake --build /tmp/gtrader-spsc-debug --target gtrader_bounded_spsc_queue_v1_test gtrader_spsc_migration_benchmark -j 8 && ctest --test-dir /tmp/gtrader-spsc-debug -R '^bounded_spsc_queue_v1$' --output-on-failure && python3 tests/spsc_migration_benchmark_test.py`. Where the compiler supports it, separately build/run the queue stress test with ThreadSanitizer; record unavailability rather than a pass. The executable accepts `--scenario bridge|grc1_claim --capacity N --iterations N` and emits JSON lines: bridge publish/take or Outbox Ready/claim and Gateway take, with durable timing separate. The Python script retains raw samples and reports P50/P99/P99.9, bounded fixture throughput, allocations, CPU, capacity, repetitions, compiler, host and available NUMA layout; parser tests reject missing or malformed samples. Capture the pre-migration baseline on unchanged wrappers with explicit command/host/build flags.
- [x] **Step 5: Commit the queue, tests, and baseline harness.** Stage only the listed files and raw baseline JSON under `docs/verification/data/`; commit `feat(runtime): add bounded SPSC transport contract`.

### Task 2: Execution Projection consumer migration

**Files:**
- Modify: `applications/execution_projection/include/gtrader/execution_projection/owned_ingress_bridge_v1.hpp`
- Modify: `applications/execution_projection/src/owned_ingress_bridge_v1.cpp`
- Modify: `tests/owned_ingress_bridge_v1_test.cpp`
- Modify: `tests/grc2_causal_flow_v1_test.cpp`
- Create: `tools/check_spsc_hot_path_trace.py`
- Create: `tests/spsc_hot_path_trace_parser_test.py`
- Modify: `.github/workflows/cpp.yml`
- Create: `docs/verification/2026-11-29-bounded-spsc-execution-projection.md`

**Interfaces:**
- `OwnedIngressBridgeV1` retains all public signatures and status enums. Replace only `slots_`, `head_`, `tail_` with `BoundedSpscQueueV1<ResolvedIngressEventV1>`; preserve owner-at-construction, producer provenance, repeated same-producer bind, invalid capacity 1, and `Full` mapping for index exhaustion.

- [x] **Step 1: Extend the bridge tests before migration.** Require exact order after full→take→retry; wrong resolver provenance and wrong-thread calls remain rejected; owner take/apply has zero allocation; shutdown joins producer before bridge destruction.
- [x] **Step 2: Run characterization tests on the old wrapper.** `cmake --build /tmp/gtrader-spsc-debug --target gtrader_owned_ingress_bridge_v1_test -j 8 && ctest --test-dir /tmp/gtrader-spsc-debug -R '^(owned_ingress_bridge_v1|grc2_causal_flow_v1)$' --output-on-failure`. Record existing behavior before the transport refactor; a passing old-wrapper characterization is expected.
- [x] **Step 3: Replace bridge transport only.** Keep `ResolveStatusV1`, `resolver_thread_`, `Bridge*StatusV1`, and owner-thread checks in the bridge. Bind queue consumer in the constructor, queue producer in `bind_producer()`, translate queue status without changing domain statuses; remove old ring indices and slots.
- [x] **Step 4: Verify and measure.** Run the targeted tests and full Debug CTest, then the same benchmark executable and script as Task 1 with identical capacity and repetitions; record before/after raw samples and explain regressions. Add test-only markers around bridge `try_take()` plus projection apply; a new Linux per-thread `strace` helper and synthetic parser tests must reject a deliberate `/dev/null` open within that window before accepting the clean trace. Keep the existing six-window GRC2 check unchanged; macOS records syscall trace unavailable rather than pass.
- [x] **Step 5: Commit and review PR #98.** Stage only Task 2 files plus verification artifacts; commit `refactor(execution-projection): use shared SPSC transport`, push #98, obtain independent review and exact-head four-matrix CI. Merge under existing authorization only after review and green checks, then verify main four-matrix CI before Task 3.

### Task 3: EMS Gateway claim migration

**Files:**
- Modify: `applications/ems/include/gtrader/ems/gateway_claim_queue_v1.hpp`
- Modify: `applications/ems/src/gateway_claim_queue_v1.cpp`
- Modify: `tests/gateway_claim_queue_v1_test.cpp`
- Modify: `tests/durable_grc1_route_outbox_v1_test.cpp`
- Modify: `tests/grc2_route_outbox_v1_test.cpp`
- Create: `docs/verification/2026-11-29-bounded-spsc-ems.md`

**Interfaces:**
- `GatewayClaimQueueV1` keeps all public and friend-only signatures. Replace only slot/index/reservation transport with `BoundedSpscQueueV1<RoutePlanV1>`. Keep consumer active/session checks and the `consumer_state_` in-flight close protocol in EMS; its bit releases after queue publish or abort. Use `front()` to check session before `try_take()` so a mismatched claim remains queued.

- [x] **Step 1: Write failing EMS tests.** Assert durable Unknown precedes visibility, sync failure aborts without a visible claim, close during reservation waits then drains, GRC1 session mismatch remains queued, GRC2 mismatch rejects before durable claim, saturation/backpressure and stop/restart/ACK loss do not duplicate simulated effects.
- [x] **Step 2: Run old-wrapper characterization.** On a new branch from verified post-#98 main, configure/build Debug and run `ctest --test-dir /tmp/gtrader-spsc-ems-debug -R '^(gateway_claim_queue_v1|durable_grc1_route_outbox_v1|grc2_route_outbox_v1|async_grc1_outbox_gateway_v1)$' --output-on-failure`; record which new assertions pass as existing behavior and investigate any actual failure.
- [x] **Step 3: Replace EMS transport.** Map `Full` to `Backpressure`, index exhaustion to `SequenceExhausted`, wrong-thread/invalid plan/consumer unavailable to existing statuses. Preserve reserve→durable Unknown→publish, cancellation, in-flight close and expected-session behavior; remove old ring indices and slots.
- [x] **Step 4: Verify and measure.** Run targeted and full Debug/Release CTest; run the Task 1 benchmark with the same EMS fixture/capacity/load as pre-migration. Record actual queue and simulated Gateway intervals separately; Task 4 owns the Gateway consumer thread trace.
- [x] **Step 5: Commit EMS migration on the dependent branch.** Stage only EMS files, tests and evidence; commit `refactor(ems): use shared SPSC claim transport`. Task 4 finishes the branch's trace gate before opening its Draft PR, review and integration.

### Task 4: Combined-tree acceptance and remaining #73 boundary

**Files:**
- Modify: `tools/check_spsc_hot_path_trace.py`
- Modify: `tests/spsc_hot_path_trace_parser_test.py`
- Modify: `applications/gateway_sim/include/gtrader/gateway_sim/async_simulated_gateway_v1.hpp`
- Modify: `applications/gateway_sim/src/async_simulated_gateway_v1.cpp`
- Modify: `tests/durable_grc1_route_outbox_v1_test.cpp`
- Modify: `.github/workflows/cpp.yml`
- Create: `docs/verification/2026-11-29-bounded-spsc-two-domain-acceptance.md`

**Interfaces:**
- Trace helper follows the existing `check_grc2_hot_path_trace.py` marker and per-thread parser conventions but runs each migrated fixture separately. Task 2 established the bridge window; this task adds the Gateway consumer claim window. Add an optional, test-only `AsyncGatewayTraceHookV1` with two `noexcept` function pointers and a `void*` context, called immediately before/after `claims_.try_pop()` on the Gateway thread; absent hooks add no syscall. Each trace rejects storage syscalls inside while allowing Outbox worker storage I/O outside. Existing six-window GRC2 parser remains unchanged.

- [x] **Step 1: Add parser tests for the two migrated windows and negative cases.** Each fixture must have exactly its expected window on one consumer/owner thread; missing, malformed, split-thread and injected storage syscalls fail closed, while legitimate background worker I/O outside the window is allowed.
- [x] **Step 2: Check the parser behavior against the pre-PR #100 baseline.** Contrary to the expected RED, PR #100's parser test passes against first-parent baseline `b579cbaf31c1d05ed60a1d23276e7df3d7f08188`. The existing helper already accepts generic window labels, including `gateway_claim`; therefore no parser RED exists for this case. PR #100 separately adds and verifies the Gateway fixture marker and Linux trace gate.
- [x] **Step 3: Add Gateway fixture marker.** The GRC1 Outbox test passes the optional test hook to `AsyncSimulatedGatewayV1`; its Gateway thread marks only `claims_.try_pop()`. The trace helper's `--inject` path opens `/dev/null` inside that window. Keep the default constructor path hook-free.
- [x] **Step 4: Add Linux CI trace gate.** `tools/check_spsc_hot_path_trace.py --binary ... --window bridge_take_apply|gateway_claim` runs each fixture separately under `strace -ff -e trace=%file,%desc`; injected `/dev/null` must fail before each clean run passes. Keep existing GRC2 six-window CI unchanged. Do not count these two windows as full Risk/OMS/EMS/Ingress zero-I/O.
- [x] **Step 5: Verify the combined tree.** On the second PR head run `cmake -S . -B /tmp/gtrader-spsc-final-debug -DCMAKE_BUILD_TYPE=Debug`, build and full CTest; repeat Release. Run parser tests and deterministic fault/replay tests; Linux syscall trace runs in CI.
- [x] **Step 6: Record acceptance evidence.** Compare two-domain source diffs, raw benchmark data, and all pre/post migration invariants; state unresolved synchronous old APIs and untraced paths explicitly.
- [x] **Step 7: Final review and integration.** Stage only Task 4 files and evidence, commit `test(runtime): trace migrated SPSC owner windows`, then open the second Draft PR linked to #73 and #98. Require exact-head four-matrix CI with all Configure/Build/Test and trace steps successful; review, merge and verify post-merge main CI. Update Issue #73 and #5 reuse evidence with actual consumer files, domain count 2, replaced index mechanisms, CI links and limitations. Leave #73 open for full hot-path migration.

**Completion evidence (2026-12-09 audit):** PR #98 added `BoundedSpscQueueV1` and migrated `OwnedIngressBridgeV1`; its exact-head push/PR four-matrix CI passed, independent read-only review found no remaining Critical issue, and post-merge main run `46271969928` passed. PR #100 migrated `GatewayClaimQueueV1`, added the two-window Linux trace gates and combined acceptance; exact-head push/PR Ubuntu/macOS Debug/Release CI passed, including injected-open rejection and clean Linux traces, and post-merge main run `46277176732` passed. The combined tree passed local macOS Debug/Release CTest 72/72 each. Issue #73 two-domain evidence is at https://github.com/spafee/GTraderPlatform/issues/73#issuecomment-7257994946; Issue #5 evidence is at https://github.com/spafee/GTraderPlatform/issues/5#issuecomment-7546968380. The measured local Gateway p99 regressed from 2,375 ns to 8,083 ns and is reported as a regression. The queue's historical expected failure was reproduced; the parser's expected failure was disproved because generic labels already worked. The evidence covers two marked owner windows only, not all Risk/OMS/EMS/Ingress hot paths or live trading.

**Historical baseline check (2026-12-09):** PR #98's queue test was compiled against first-parent baseline `2297dd1c754a64923b6464bd81d24632d56a6f2e` and failed on the missing queue header. PR #100's parser test was run against first-parent baseline `b579cbaf31c1d05ed60a1d23276e7df3d7f08188` and all tests passed, falsifying the plan's assumed Gateway parser RED. These are retrospective baseline checks, not the original run logs.
