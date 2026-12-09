# Trading Application Host Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Run real Strategy and causal Execution lifecycles through one public Runtime SDK host type.

**Architecture:** Borrow configured loops and delegate polling to the current
single-owner scheduler. Put startup, rollback and finalization around that
poll in explicit cold-path operations.

**Tech Stack:** C++20, CMake, CTest, GitHub Actions, Linux syscall tracing.

**Spec:** [ADR-0023](../../architecture/ADR-0023-TRADING-APPLICATION-HOST.md).

## Global Constraints

- Use one construction thread and a maximum of 16 preconfigured partitions.
- Preserve the event loop command and asynchronous completion budgets.
- Run durable worker preparation and teardown outside the owner poll.
- Preserve Safe mode ACK, Unknown and replay boundaries.
- Use offline fixtures, installed SDK consumers and the four hosted configurations.

## Review Focus

- A failed preparation opened a worker. Task 1 checks that cleanup covers the failed attempt and the earlier participants.
- A result is still pending when stop is requested. Task 1 checks that finalization remains unavailable until the result drains.
- A producer is still submitting when its owner faults. Task 1 checks
  that finalization waits for producer quiescence before cleanup.
- An application needs to consume an output while stopping. Task 2 checks that Strategy can take the pending output before finalization.
- A worker fails in one partition. Tasks 1 and 2 check the second partition still has bounded progress.
- An execution replay follows a route with a durable Unknown. Task 3 checks the original restart and economic assertions on the hosted path.

### Task 1: Runtime lifecycle

**Files:** `runtime/include/gtrader/runtime/trading_application_host_v1.hpp`,
`runtime/src/trading_application_host_v1.cpp`,
`runtime/tests/trading_application_host_v1_test.cpp`,
`runtime/CMakeLists.txt` and event loop private validation.

**Interfaces:** `TradingApplicationHostV1::add(loop, lifecycle)`, `start()`,
`run(samples)`, `request_stop()`, `finish()` and `state()`. Each
partition contributes preparation, producer-quiescence and cleanup callbacks.

- [x] Add the standalone tests for duplicate registration, readiness,
  reverse rollback, pending completion, peer fault and wrong-owner use.
- [x] Confirm the new test fails to build with the public API absent.
- [x] Implement the bounded lifecycle and existing scheduler delegation.
- [x] Run the standalone suite and check the installed SDK header and target.

### Task 2: Strategy consumer

**Files:** `applications/strategy_sim` owner API/implementation and
`tests/strategy_quote_event_loop_v1_test.cpp`.

- [x] Replace the test's private lifecycle orchestration with a call to
  the real Strategy owner registration API for the public host.
- [x] Bind producers after the host starts. Cover the slow worker,
  pending output, peer failure and replay with the installed SDK.
- [x] Recheck command and completion owner tracing and its injected control.
  Exact PR CI [47647405288](https://github.com/spafee/GTraderPlatform/actions/runs/47647405288)
  ran the Strategy `strategy_owner` and `scheduled_strategy_owner` traces in
  Ubuntu Debug. Each `/dev/null` injected syscall was detected, and each clean
  trace passed with one owner window and zero traced storage syscalls. The
  hosted causal Execution trace's injected syscall was also detected; the
  clean trace passed with 1,022 owner windows in Debug and 930 in Release.
  The exact PR matrix completed successfully on Ubuntu 24.04 and macOS 15 in
  Debug and Release. These counts cover the named fixtures and owner windows.

### Task 3: Causal Execution consumer and acceptance

**Files:** the causal Execution owner API/implementation,
`tests/grc2_route_outbox_v1_test.cpp` and the current SDK CI workflow.

- [x] Move simulated storage and Gateway readiness, existing recovery
  checks and owner binding behind host registration callbacks.
- [x] Complete the first non-economic source cut before admitting a fresh
  Execution producer. Verify the recovered-source gate on recovered startup.
- [x] Run existing economic, restart and route-state assertions through
  the hosted consumer. Keep worker stop dependent on a confirmed drain
  or an explicitly reported fault.
- [x] Verify both consumers in a clean install of the Runtime SDK.
- [x] Exercise an Execution Host fault at `WaitReady` alongside a healthy Strategy peer. The Host reports event 301 / sequence 1 / stage `WaitReady`; Strategy drains its recorded quote; the simulated reservation remains held at quantity 4 and no Gateway claim/response occurs. Execution records no completed command, fill, or position change. Local AppleClang Debug CTest passed 3/3 Host scenarios; the fault case passed 10/10 repetitions before the final claim-queue assertion and passed again in the 3/3 set afterward. Exact HEAD `46a877ac5f64b483720432714bc6ee54cf849027` push CI [47868650115](https://github.com/spafee/GTraderPlatform/actions/runs/47868650115) and PR CI [47868668640](https://github.com/spafee/GTraderPlatform/actions/runs/47868668640) passed all four Ubuntu/macOS Debug/Release jobs, including installed Runtime consumer checks. Offline/simulated only.
- [x] Exercise post-fault route resumption through the application startup callback: after CausalRecovery reconstructs route permit 1, the callback durably writes GRO2 Ready/Unknown and observes the simulated Gateway handoff. Replaying the durable GRC2 business result then produces no duplicate fill, Gateway claim, or position change; source cut remains 1 and reservation 4 stays held. The local AppleClang Debug Host CTest set passed 3/3, including the execution-fault case. Exact HEAD `b2876a606817f9f804973aa6e361f8ba1994bd1c` push CI [47882868701](https://github.com/spafee/GTraderPlatform/actions/runs/47882868701) and PR CI [47882884243](https://github.com/spafee/GTraderPlatform/actions/runs/47882884243) both passed all four Ubuntu/macOS Debug/Release jobs. This establishes the offline route continuation boundary only.
- [ ] Complete post-handoff economic reconciliation: consume and reconcile the eventual TradeReport/Unknown outcome so the source cut and held reservation reach a verified terminal state. The current test intentionally leaves the simulated handoff Unknown, source cut 1, position 0, and reservation 4 held; do not describe this as completed economic recovery.
- [x] Record fixed-load, queue, latency and owner trace results and run
  exact-head four-configuration CI. This candidate is [Draft PR #257](https://github.com/spafee/GTraderPlatform/pull/257);
  its exact-head [PR CI](https://github.com/spafee/GTraderPlatform/actions/runs/47647405288)
  and [push CI](https://github.com/spafee/GTraderPlatform/actions/runs/47647400526)
  completed successfully in all four Linux/macOS Debug/Release jobs. The PR
  records the fixed workload and latency results. The PR description's owner
  trace counts (962 Debug / 903 Release) differ from the job logs; the logged
  counts are 1,022 / 930 and are captured above.
- [ ] Obtain a formal GitHub review before marking the Draft PR ready or
  merging it. No formal review is recorded as of this plan update.
