# Event Loop Completion Liveness Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Make a bounded public partition Event Loop drive the existing simulated Risk/OMS → durable ACK → Outbox → Gateway → Ingress → Projection consumer without starving completions behind `RetryLater` commands.

**Architecture:** A Runtime loop visits fixed, preloaded completion ports once per tick before attempting one FIFO command. The application adapter in `execution_projection` maps preloaded commands into the existing executor and holds any consumed-but-not-yet-forwarded authority in bounded slots. Existing GRC1/GRO2/Ingress workers, Gateway, bridge and Projection keep business authority.

**Tech Stack:** C++20 CMake/CTest, Python 3 standard library, Linux `strace`, GitHub Actions Ubuntu 24.04/macOS 15 Debug/Release.

**Spec:** `docs/superpowers/specs/2026-12-02-event-loop-completion-liveness-design.md`

## Global Constraints

- Offline simulation and Safe Mode only; no real orders, funds, venue ACK or production deployment.
- Reuse existing WAL formats, domain types, workers and cuts; no second business authority or unbounded queue.
- No storage syscall or synchronous wait in marked owner callbacks. Initialization/recovery and resolver I/O remain outside hot windows.
- No Secret/permission changes, WAL deletion, force push or bypass of review/CI.
- Keep Issues #73, #4 and #5 open; report exact scope of first Event Loop consumer without a second-domain reuse count.

## Review Focus

- A command returns `RetryLater` at the FIFO head while GRC1 ACK is ready: the owner must consume ACK within a fixed number of ticks, and no send occurs before durable cut.
- A completion port is continuously ready: an ordinary command still gets one attempt per tick; a `RetryLater` port is not popped or silently dropped.
- A downstream Outbox/report queue is full or a worker stops: the adapter retains authority in a bounded slot and fails closed, without automatic Unknown resend.
- A duplicate, wrong identity or reordered report/ACK arrives: no second applied economic fact or unauthorized claim; replay reconstructs the same state.
- `pending()` races producer/consumer: it terminates with a bounded number of atomic loads and returns only an approximate value in `[0, capacity]`.

---

### Task 1: Runtime tick and bounded occupancy monitor

**Files:** Create `runtime/include/gtrader/runtime/in_memory_partition_event_loop_v1.hpp`, `runtime/src/in_memory_partition_event_loop_v1.cpp`, `tests/in_memory_partition_event_loop_v1_test.cpp`; modify `runtime/include/gtrader/runtime/in_memory_partition_executor_v1.hpp`, `runtime/src/in_memory_partition_executor_v1.cpp`, `tests/in_memory_partition_executor_v1_test.cpp`, `CMakeLists.txt`.

**Interface:** `CompletionPortV1{void*, PollStatusV1(*)(void*) noexcept}`, fixed at construction (maximum eight), `bind_owner()`, `tick()` with per-port one-poll and one-command budgets; `pending()` is documented approximate.

- [x] Write tests first for blocked head plus ready completion, continuous completion fairness, `RetryLater` without pop, `Fatal` latch, wrong thread, callback count bounds, and concurrent `pending()` completion; observe red build/test result.
- [x] Implement the minimal Runtime loop and replace `pending()` retry with fixed atomic loads and capacity clamp. Require preloaded callback array and no allocation during `tick()`. Run targeted Debug/Release tests and record callback count bounds.
- [x] Commit the Runtime primitive and its tests separately. This task proves scheduler mechanics, not the full business consumer.

### Task 2: Actual simulated consumer and causal path

**Files:** Create `applications/execution_projection/include/gtrader/execution_projection/owner_durable_simulation_loop_v1.hpp` and matching `src` file; modify `CMakeLists.txt`, `tests/owner_durable_boundary_v1_test.cpp` and, only if needed, add a focused adapter test.

**Interface:** Preloaded `EventEnvelopeV1` → `RiskOmsCommandV1` descriptor table; `OwnerDurableSimulationLoopV1::try_submit()` and `tick()`. Borrow `CommitGateV1`, `AsyncGrc1OutboxWorkerV1`, `AsyncSimulatedGatewayV1`, `OwnedIngressBridgeV1` and `AppliedIngressProjectionV1`; use existing bounded SPSC report handoff to the distinct Ingress owner. Keep `VerifiedRiskOmsCutV1` and any consumed completion in fixed slots while a downstream port returns Backpressure.

- [x] Change the existing causal fixture to require the application adapter to submit and tick the normal GRC1 → Outbox → Gateway → bridge/Projection path; initially observe red because the adapter is missing. The fixture may still create/recover journals and drive deterministic worker latches, but not manually poll the normal business stages.
- [x] Implement the adapter with completion callbacks in the Runtime loop, exact descriptor identity checks and bounded retention. Add assertions that TransportAccepted grants no Outbox/claim authority, GRO2 durable Unknown precedes handoff, one partial fill produces Risk reserved 2 / OMS executed 2 / Position 2, and no second report is applied on restart.
- [x] Run targeted Debug/Release tests, including the prior owner/durable causal and trace parser tests. Commit this application integration separately.

### Task 3: Liveness, failures, thread proof and offline measurement

**Files:** Extend `tests/owner_durable_boundary_v1_test.cpp`; add `tests/owner_durable_event_loop_v1_test.cpp` if separate deterministic cases improve clarity; update `tools/check_owner_durable_boundary_trace.py`, parser tests and `.github/workflows/cpp.yml`; create an offline Release measurement tool and raw-data/acceptance record under `docs/verification/`.

**Interface:** Test-only latches/hook controls in existing GRC1/GRO2/Ingress ports; no new synchronous business path. The Linux trace labels the whole actual owner `tick()` window and background sync TIDs, plus owner-open positive controls. Measurement emits raw samples for compute-only tick, ACK wall time and simulated Gateway handoff with environment and allocation count.

- [x] Write red deterministic A/B/C test: pause worker after A, make B `RetryLater` at head and C fill ordinary queue; release ACK and assert bounded tick count to A completion while B is still queued, then B/C source-order progress. Add continuous completion fairness and identity/duplicate/stop/Unknown/replay cases with exact no-send/no-second-apply outcomes.
- [x] Implement only necessary adapter/port changes. Extend trace markers and parser regression cases for missing/extra/failed worker sync and injected `open`. Run local targeted tests; Linux trace runs in Ubuntu CI if unavailable locally.
- [x] Run a repeatable local Release sampler with fixed scenario/capacity/iterations and report P50/P99/P99.9, throughput, CPU, allocation count and raw samples separately for owner compute, durable ACK wait and simulated Gateway handoff. Do not present offline numbers as SLOs or historical EMS tail-latency cause. Commit fault and measurement evidence.

### Task 4: Review, exact-head CI and integration

**Files:** Finalize `docs/verification/2026-12-02-event-loop-completion-liveness-acceptance.md`; update the new Draft PR and Issue #73 with exact evidence.

- [x] Run `git diff --check`, full local macOS Debug/Release build and CTest, parser tests and offline measurement. Record test counts and any baseline failure separately. Independently review the whole branch and fix Critical/Important findings with targeted red/green checks.
- [x] Push exact HEAD, create/update a Draft PR linked to #73, wait for push and PR Ubuntu/macOS Debug/Release CI, including Linux trace positive/negative controls. Record exact job URLs and TIDs. Do not merge on a pending/cancelled/failed matrix.
- [x] Use the user's existing merge authorization only after review and all exact-head gates pass; verify post-merge main four-matrix CI, update Issue #73 without closing it, and leave a clean worktree. PR #103 merged at `c7d65f84465cd374b3cdf5bf8fbf2d4a37939271`; its exact-head push/PR four-matrix runs `46838681269` and `46838691757`, and post-merge main run `46839618878`, all passed. Issue #73 was updated while open at [comment #7339330691](https://github.com/spafee/GTraderPlatform/issues/73#issuecomment-7339330691); it was subsequently closed on 2026-12-02 and remains closed. Remaining #73/#4/#5 and automation acceptance gaps are recorded below and are not claimed complete.

### Completion evidence reconciliation (2026-12-09)

- PR #103 exact head `e649766c81e4291612657f7c413bba927f3da8d1` implemented the Runtime loop, bounded occupancy monitor, causal application adapter, A/B/C starvation case, owner/worker syscall trace gates and offline release sampler. Its review, failure-fix history, exact-head push/PR matrices and post-merge main CI are detailed in [the acceptance record](../../verification/2026-12-02-event-loop-completion-liveness-acceptance.md).
- Current source retains those behaviors. Current full macOS Debug/Release CTest passed 213/213 each. Trace parser suites rerun on 2026-12-09 passed 9/9 GRC2 and 6/6 SPSC cases; Linux syscall tracing remains hosted evidence from the exact historical PR head.
- The measured A/B/C case allows A's ACK through while B is still blocked at the FIFO head, then commits B/C in source order. B/C are durable no-route rejections; this does not prove multiple simultaneous routed fills or parallel Gateway handoffs. The earlier nonreproduced Ingress assertion remains an unresolved flakiness observation in the acceptance record.
- The exact merged main CI passed four configurations (4/4) per the acceptance record. The remaining handoff requested an Issue #73 update while leaving it open, but the live issue is now closed. It remains closed and is not changed here. Broader #73/#4/#5 and automation acceptance are not claimed complete.
