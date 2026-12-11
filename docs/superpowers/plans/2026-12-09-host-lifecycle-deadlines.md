# Host Lifecycle Deadlines Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Add resumable startup/restart deadlines and fixed-capacity lifecycle diagnostics to the installed Trading Runtime SDK without releasing resources on timeout.

**Architecture:** Extend `TradingApplicationHostGroupV1` with a controller-driven startup state machine and atomically published per-owner stages. Deadline-aware calls only advance or observe that state machine and return `Pending` when work remains; callbacks, rollback, drain, and cleanup stay on their existing owner threads. Preserve legacy synchronous methods as wrappers and preserve the group admission barrier.

**Tech Stack:** C++20, `std::chrono::steady_clock`, `std::atomic`, CMake, CTest.

**Spec:** `docs/superpowers/specs/2026-12-09-host-lifecycle-deadlines-design.md`

## Global Constraints

- A deadline bounds one controller call and is not cancellation or proof that an owner can be destroyed.
- Expiry returns `Pending`; it does not abort, cancel restart, close extra admissions, call cleanup, join an active thread, or clear callback contexts.
- Configuration and preparation are coordinated barriers; no owner accepts submissions until all owners prepare successfully.
- Rollback and cleanup callbacks execute on their owning threads; contexts remain alive until those threads are joined.
- Lifecycle snapshots are fixed-capacity and perform no allocation, callback, join, storage operation, or wait.
- Existing APIs retain signatures and their current blocking/polling semantics.
- Verify platform, standalone SDK, and installed SDK paths in Linux and macOS Debug/Release.

## Review Focus

- Deadline is already elapsed before a progress call: return `Pending` without changing lifecycle or releasing resources; test it.
- Owner callback is blocked across multiple polls: no duplicate callback, cleanup, thread launch, or admission generation; test it.
- Partial thread launch fails: request rollback without joining a still-running callback; verify terminal failure only after every launched owner exits.
- Preparation failure races with a later owner: abort all owners and keep admission closed; test deterministic barrier ordering.
- Snapshot reads race with worker stage changes: publish/load atomically and keep controller-only semantics; test wrong-thread access and stage consistency.

---

### Task 1: Resumable coordinated startup

**Files:**
- Modify: `runtime/include/gtrader/runtime/trading_application_host_group_v1.hpp`
- Modify: `runtime/src/trading_application_host_group_v1.cpp`
- Test: `runtime/tests/trading_application_host_group_v1_test.cpp`

**Interfaces:**
- Produce `TradingApplicationStatusV1 request_start() noexcept`.
- Produce `TradingApplicationStatusV1 finish_start_until(std::chrono::steady_clock::time_point deadline) noexcept`.
- Keep `start() noexcept`; implement it as a compatibility wrapper over the new startup state machine.
- Keep existing owner callbacks and coordinated Configure/Prepare/Run phases.
- `request_start()` returns `Ok` after every owner thread launches, `StartFailed` if the first launch fails before any owner starts, or `Pending` after a partial launch failure while rollback exit/join is unfinished. `finish_start_until()` returns the recorded `StartFailed` only after all launched owners have exited and joined.

- [x] **Step 1: Add a configure-deadline regression test**
  - Use a latch in an actual owner `configure` callback.
  - Start the group asynchronously, call `finish_start_until(now)` while the callback is blocked, assert `Pending`, no submissions accepted, and callback context remains readable.
  - Release the latch and assert a later progress call returns `Ok` and submissions open only after the prepare barrier.
  - Keep the pre-implementation test buildable with a dependent C++20 `requires` check; when the API is absent, fail the test with an explicit assertion instead of a compiler error.
- [x] **Step 2: Run the focused test to verify the expected failure**
  - Run: `cmake -S runtime -B /tmp/gtrader-host-lifecycle-runtime-debug -DCMAKE_BUILD_TYPE=Debug -DGTRADER_RUNTIME_INSTALL=ON -DGTRADER_RUNTIME_BUILD_TESTS=ON`, then `cmake --build /tmp/gtrader-host-lifecycle-runtime-debug --target gtrader_trading_application_host_group_v1_test -j2` and `ctest --test-dir /tmp/gtrader-host-lifecycle-runtime-debug -R '^trading_application_host_group_v1$' --output-on-failure`.
  - Expected: the new runtime assertion fails because the API is not present; the test executable builds successfully.
- [x] **Step 3: Implement resumable launch/configure/prepare/rollback state**
  - Store an explicit controller-side startup phase and terminal startup result.
  - `request_start()` launches each owner once and returns without waiting for callbacks; partial thread-launch failure publishes Abort and records rollback in progress.
  - `finish_start_until(deadline)` checks completed barriers, publishes Prepare only after all Configure arrivals pass global partition-key validation, and publishes Run only after every Prepare succeeds. While the stage remains incomplete, wait in short bounded sleeps and recheck `steady_clock`; return `Pending` once expiry is observed. Do not busy-spin, allocate, invoke callbacks, or hold a Runtime lock.
  - On callback/configuration failure, publish Abort and return `Pending` until every launched owner reports terminal cleanup; then join and return the callback-derived failure.
  - Check completed/terminal state before expiry so already-completed work returns its terminal result even when the supplied deadline has elapsed.
  - Keep `start()` as an unbounded compatibility loop that advances the same state machine and yields between pending calls.
- [x] **Step 4: Run the focused test and startup regressions**
  - Run: `cmake -S runtime -B /tmp/gtrader-host-lifecycle-runtime-debug -DCMAKE_BUILD_TYPE=Debug -DGTRADER_RUNTIME_INSTALL=ON -DGTRADER_RUNTIME_BUILD_TESTS=ON`, then `cmake --build /tmp/gtrader-host-lifecycle-runtime-debug --target gtrader_trading_application_host_group_v1_test -j2` and `ctest --test-dir /tmp/gtrader-host-lifecycle-runtime-debug -R '^trading_application_host_group_v1$' --output-on-failure`.
  - Expected: PASS, including existing coordinated-start, rollback, and invalid-configuration assertions.

### Task 2: Lifecycle snapshots and restart deadline

**Files:**
- Modify: `runtime/include/gtrader/runtime/trading_application_host_group_v1.hpp`
- Modify: `runtime/src/trading_application_host_group_v1.cpp`
- Test: `runtime/tests/trading_application_host_group_v1_test.cpp`

**Interfaces:**
- Add `std::optional<TradingApplicationHostGroupSnapshotV1> snapshot() const noexcept` with group stage, registered owner count, progress sequence, per-owner stage/configure/prepare/result/restart data, thread-exited flag, and in-flight submission guard count.
- Add `TradingApplicationStatusV1 restart_owner_until(std::size_t owner_index, TradingApplicationOwnerCallbacksV1 callbacks, std::chrono::steady_clock::time_point deadline) noexcept`.
- Keep `request_owner_restart()`, `finish_owner_restart()`, and `restart_owner()` signatures and contracts.

- [x] **Step 1: Add snapshot and restart timeout regression tests**
  - Hold restart preparation on a latch; assert deadline expiry returns `Pending`, snapshot reports Preparing, admission remains closed, and a healthy peer continues progress.
  - Release the latch; assert a subsequent progress call publishes the generation exactly once.
  - Add snapshot coverage for Quiescing/Draining, producer-quiescence pending, configuration release, terminal failure, and wrong-thread access.
  - Keep the pre-implementation test buildable using the same dependent `requires` pattern and explicit runtime assertion.
- [x] **Step 2: Run the focused tests to verify the expected failure**
  - Run: `cmake --build /tmp/gtrader-host-lifecycle-runtime-debug --target gtrader_trading_application_host_group_v1_test -j2 && ctest --test-dir /tmp/gtrader-host-lifecycle-runtime-debug -R '^trading_application_host_group_v1$' --output-on-failure`.
  - Expected: the explicit runtime assertion fails because snapshot and deadline API are not present; the test executable builds successfully.
- [x] **Step 3: Implement atomically published stages and deadline-aware restart wrapper**
  - Add fixed arrays of atomic stage/result fields or equivalent publication guarded by existing acquire/release barriers.
  - Increment a group progress sequence only at lifecycle transitions.
  - Build the snapshot on the controller thread without allocation, waits, callbacks, joins, or storage calls; derive outstanding guards from each existing admission word.
  - Implement `restart_owner_until()` by requesting once and polling `finish_owner_restart()` until terminal status or deadline; after deadline preserve callback context and keep admission closed.
  - Publish drain, producer-quiescence, cleanup, exit, and failure stages at the existing owner-thread transition points.
- [x] **Step 4: Run focused tests and all existing Host Group regressions**
  - Run: `cmake --build /tmp/gtrader-host-lifecycle-runtime-debug --target gtrader_trading_application_host_group_v1_test -j2 && ctest --test-dir /tmp/gtrader-host-lifecycle-runtime-debug -R '^trading_application_host_group_v1$' --output-on-failure`.
  - Expected: PASS, including old-ticket, submission-guard, restart-cancellation, stop/drain, and peer-progress coverage.

### Task 3: Installed SDK usage and contract documentation

**Files:**
- Modify: `runtime/tests/consumer/main.cpp`
- Modify: `runtime/include/gtrader/runtime/trading_application_host_group_v1.hpp`
- Modify: `docs/architecture/ADR-0024-TRADING-APPLICATION-OWNER-GROUP.md`
- Modify: `docs/superpowers/specs/2026-12-09-host-lifecycle-deadlines-design.md`

**Interfaces:**
- The installed consumer must include the public Host Group header and compile calls to `request_start()`, `finish_start_until()`, and `snapshot()`.
- ADR-0024 documents which calls block, which calls return Pending, how deadlines work, and that contexts survive deadline expiry.

- [x] **Step 1: Add an installed-consumer contract assertion**
  - Construct a valid zero-owner group only to assert `request_start()` returns `InvalidConfig`; assert `snapshot()` returns Configuring with owner count zero. This exercises exported declarations without launching threads or creating application state.
  - Guard the initial test with dependent API detection so the unimplemented API produces a runtime test failure, not a compiler diagnostic.
- [x] **Step 2: Run the installed consumer against the installed package**
  - Build the standalone SDK, then run `ctest --test-dir /tmp/gtrader-host-lifecycle-runtime-debug -R '^trading_runtime_installed_consumer$' --output-on-failure`.
  - Expected: the package installs and the consumer compiles, links, and passes through the installed package config.
- [x] **Step 3: Document public lifecycle/deadline contracts and finalize the spec**
  - Add API comments covering callback thread, controller thread, terminal results, Pending retry, and context lifetime.
  - Update ADR-0024 startup, restart, stop, and diagnostics sections. Record exact implementations decisions for snapshot type/enums and per-call deadline progression.
- [x] **Step 4: Run installed SDK consumer and standalone suite**
  - Run: `cmake --build /tmp/gtrader-host-lifecycle-runtime-debug -j2 && ctest --test-dir /tmp/gtrader-host-lifecycle-runtime-debug --output-on-failure -j2`
  - Expected: all standalone Runtime and installed-consumer tests pass.

### Task 4: Joint platform and SDK verification

**Files:**
- Verify: root CMake platform test registration
- Verify: `runtime/CMakeLists.txt` standalone and installed SDK test registration

- [x] **Step 1: Build and run root Debug platform tests**
  - Configure and build `/tmp/gtrader-host-lifecycle-platform-debug`; the final complete CTest rerun used `ctest --test-dir /tmp/gtrader-host-lifecycle-platform-debug --output-on-failure -j2` and passed 213/213. The earlier `-j4` run had three load-sensitive failures, each passed in isolation and in the complete `-j2` rerun.
- [x] **Step 2: Build and run standalone Runtime SDK tests**
  - Build and run `/tmp/gtrader-host-lifecycle-runtime-debug` including standalone installed-consumer tests.
- [x] **Step 3: Repeat both paths in Release and on Linux/macOS CI**
  - Release local CTest passed 213/213 at `-j2`; final Host Group regression passed in Debug and Release. Exact implementation HEAD `87064a1966c7c889a911f41989194ae201eb8977` passed push workflow [48242801910](https://github.com/spafee/GTraderPlatform/actions/runs/48242801910) and PR merge-preview workflow [48242808479](https://github.com/spafee/GTraderPlatform/actions/runs/48242808479), Ubuntu 24.04/macOS 15 Debug/Release 4/4 each.
  - Require exact-head Ubuntu 24.04 and macOS 15 Debug/Release checks to pass before reporting PR ready.
- [x] **Step 4: Preserve integration evidence**
  - Record exact HEAD, CI links, test counts, first-run failures (if any), and unresolved limits in `docs/verification/2026-12-09-host-lifecycle-deadlines/README.md`.

#### Follow-up: synchronize the drain snapshot assertion

PR workflow `48256096352` at plan-status commit `487de57ad15309823f1f6a74b119360d9aee739c`
failed the standalone Runtime Release suite in
`snapshot_reports_restart_deadline_and_safe_drain`. The test observed the
producer callback's `waiting_for_producer` flag before the owner thread had
published `ProducerQuiescencePending`, then read the prior snapshot stage.
The test now waits for the snapshot stage itself before asserting it. Local
AppleClang Release Host Group CTest passed 25 consecutive repetitions at the
follow-up source change. Exact-head Ubuntu/macOS Debug/Release CI is pending;
the plan remains implemented but this follow-up must pass CI before PR #317 is
considered ready.

## Self-review

- Spec coverage: startup and restart deadlines are covered by Tasks 1–2; per-owner/group stages, guard counts, and memory ordering by Task 2; installed package, callback/context contract, and ADR by Task 3; Linux/macOS Debug/Release evidence by Task 4.
- Type consistency: only `TradingApplicationHostGroupSnapshotV1`, `request_start()`, `finish_start_until(steady_clock::time_point)`, and `restart_owner_until(index, callbacks, steady_clock::time_point)` are added; legacy methods remain.
- Review focus failures are assigned to Tasks 1–2; no test relies on force-cancelling a thread or releasing a live context.
- Task 3's zero-owner installed SDK smoke test checks declarations and linkability; runtime semantics are proved by the source SDK lifecycle tests, not misrepresented as an end-to-end installed callback test.
- Proportion: four tasks separate state machine, diagnostics/restart, public contract, and cross-platform integration without restructuring business domains.

Implementation and verification tasks are complete for the recorded exact HEAD.
PR #317 remains Draft with formal external review outstanding; merge
authorization and post-merge main validation remain open integration gates.
