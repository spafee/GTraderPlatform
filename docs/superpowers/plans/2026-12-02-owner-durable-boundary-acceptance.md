# Owner/Durable Boundary Acceptance Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Prove one simulated Risk/OMS → durable ACK → async Outbox → simulated Gateway → async Ingress → in-memory Projection causal path, with separate owner-thread storage-I/O evidence.

**Architecture:** Reuse the existing GRC1 CommitGate, GRO2 async Outbox, GatewayClaimQueue, async Ingress worker, background resolver and owned bridge; the test passes the simulated Gateway response into `SimulatedGatewayV1::fill()`. Linux `strace -ff` associates marked owner windows with per-thread traces and verifies background durable syncs, while macOS runs the same semantic CTest.

**Tech Stack:** C++20/23 CMake/CTest, Python 3 standard library, GitHub Actions Ubuntu 24.04 and macOS 15.

**Spec:** `docs/superpowers/specs/2026-11-29-owner-durable-boundary-design.md`

## Global Constraints

- Simulated/offline Safe Mode only; no real orders, funds, venue ACK or production deployment.
- Preserve existing WAL formats and GRC1/GRO2/Ingress authority; no duplicate business state machine.
- Never remove WAL or change Secrets, permissions, repository visibility, CI gates or history.
- Report local Debug/Release separately from exact-head and post-merge Ubuntu/macOS Debug/Release CI.
- The marked business owner and background Ingress owner have distinct TIDs; storage workers may sync, owners may not in specified windows.

## Review Focus

- GRC1 ACK absent: Outbox request and Gateway claim must remain absent; Task 1 asserts this with a paused Journal worker.
- GRO2 Unknown durability uncertain: no Gateway claim or automatic retry; Task 2 injects sync failure before publish.
- Ingress duplicate/reordered or wrong session: no second economic fact or altered Position; Task 2 tests each.
- Queue full or consumer stopped: owner returns bounded Backpressure/NotReady; Task 2 tests controlled pause/stop.
- Trace checker given missing/malformed markers or background-only fsync: must fail; Task 3 parser tests each condition.

---

### Task 1: One causal async path

**Files:** Create `tests/owner_durable_boundary_v1_test.cpp`; modify `CMakeLists.txt` to add `gtrader_owner_durable_boundary_v1_test` linked with `gtrader_gateway_sim`, `gtrader_execution_projection` and required existing libraries; register CTest `owner_durable_boundary_v1` with `-UNDEBUG` on GNU/Clang.

**Interfaces:** Consume `CommitGateV1::submit/poll`, `AsyncGrc1OutboxWorkerV1::submit_fresh/try_poll`, `AsyncSimulatedGatewayV1::try_poll`, `SimulatedGatewayV1::fill`, `AsyncIngressWorkerV1::try_submit_trade/try_poll`, `BackgroundIngressResolverV1::resolve`, `OwnedIngressBridgeV1::try_publish/try_take`, `AppliedIngressProjectionV1::apply`. Produce one CTest executable with a trace-only environment switch for Task 3.

- [x] Write the fixture starting from preloaded Risk/OMS, frozen reference/decision/source evidence, and one GRC1 command; assert TransportAccepted is not BusinessApplied, Outbox has no usable cut and Gateway has no claim before the durable ACK. Run its CMake target and observe the initial red assertion/build failure.
- [x] Add the minimum orchestration using the existing APIs: after ACK obtain `VerifiedRiskOmsCutV1`, submit to async Outbox, observe durable Ready/Unknown completion and simulated Gateway handoff, then call `SimulatedGatewayV1::fill()` with the returned plan and matched venue session. Pass the report through a bounded test-only handoff to the distinct background Ingress owner/resolver; publish validated completion to bridge; apply only on business owner. Assert plan/order/revision/reservation/session/stream identity and Risk reserved, OMS executed, Position lots after one partial fill.
- [x] Build and run `ctest --test-dir <debug-build> -R '^owner_durable_boundary_v1$' --output-on-failure`; repeat with Release. Expected 1/1 each. Commit the isolated fixture and CMake target.

### Task 2: Fail-closed and replay cases on the same path

**Files:** Modify `tests/owner_durable_boundary_v1_test.cpp`; if a deterministic pause or sync-failure seam is missing, modify only the owning worker's existing test hook type and implementation.

**Interfaces:** Keep Task 1's fixture; use `Grc1WorkerHooksV1`, `AsyncOutboxWorkerHooksV1` and `AsyncIngressWorkerHooksV1` rather than introducing a second persistence path.

- [x] Add failing assertions for paused GRC1 ACK, request queue saturation, paused/stopped Outbox consumer, GRO2 sync failure, repeated/wrong-session/reordered Ingress report and restart replay. Each must preserve no Gateway claim before durable Unknown and at most one economic fact after duplicate recovery. Use controlled latches and finite deadlines only as deadlock limits.
- [x] Make only the minimum fixture or hook changes needed for deterministic scheduling; do not move business I/O to an unmarked callback. Run targeted Debug/Release CTest and confirm 1/1 each. Commit this task separately.

### Task 3: Per-thread trace gate with positive controls

**Files:** Modify `tests/owner_durable_boundary_v1_test.cpp`; create `tools/check_owner_durable_boundary_trace.py`, `tests/owner_durable_boundary_trace_parser_test.py`; modify `.github/workflows/cpp.yml`.

**Interfaces:** The fixture emits exact `GTRADER_HOT_BEGIN/END:<label>` lines to stderr only when `GTRADER_TRACE_OWNER_BOUNDARY=1`; labels distinguish business and Ingress owner windows, and I/O-hook labels identify GRC1, GRO2 and Ingress worker sync points. The checker accepts `--binary` and `--inject-owner business|ingress|none`, exits nonzero on a forbidden syscall or missing proof.

- [x] Write parser tests first for absent trace, malformed/extra/unfinished marker, mismatched or same owner TID, forbidden owner `open`, missing worker `fsync`, and clean per-thread traces. Run Python test and observe red failures.
- [x] Implement checker using `strace -ff -qq -s 256 -e trace=%file,%desc`, parse each TID file, exempt only exact stderr marker writes, require every expected window and three distinct worker-sync attributions, and reject storage syscalls in owner windows. Preserve any allowed worker I/O outside windows. Run parser tests green.
- [x] Put markers around the full actual owner calls in the fixture; inject `open("/dev/null")` in either owner when selected. Ubuntu workflow must run parser tests, require both injected traces to fail with the expected `open`, then require clean trace success. Run the Linux gate locally when `strace` exists; otherwise obtain the result from exact-head Ubuntu CI. Commit this task.

### Task 4: Acceptance record, review and integration

**Files:** Create `docs/verification/2026-12-02-owner-durable-boundary-acceptance.md`; update PR #101 and Issue #73 with accurate evidence.

**Interfaces:** Record caller-path inventory for old synchronous Risk/OMS/Outbox APIs, exact tested TIDs/windows and worker fsync evidence, Debug/Release results, CI URLs and explicit unverified boundaries.

- [x] Run `git diff --check`, full local macOS Debug/Release builds and CTest; document commands, passed counts and any baseline failure separately.
- [x] Request independent whole-branch review; fix all Critical/Important findings with targeted red/green tests. Push exact HEAD to existing Draft PR #101 and wait for both push/PR Ubuntu/macOS Debug/Release CI, including Ubuntu trace gates.
- [x] After independent review and all exact-head checks pass, use the existing user merge authorization; then verify post-merge main four-matrix CI. Commit the acceptance record.
- [x] Update Issue #73 without closing it. The merged PR #101 evidence was recorded while the issue was open in [comment #7338081938](https://github.com/spafee/GTraderPlatform/issues/73#issuecomment-7338081938), at 2026-12-02 07:21 UTC; Issue #73 was closed later that day at 11:32 UTC and remains closed. No post-closure comment was added.
- [x] Leave a clean worktree after committing the acceptance record.

### Completion evidence reconciliation (2026-12-09)

- PR #101 exact head `d926b16ac344634df71c512cefdd564d334eedf8` implemented the one-route causal fixture, fail-closed/replay cases and per-thread syscall trace gate. The PR description records a whole-branch independent review with no remaining Critical/Important findings.
- Local macOS Debug and Release full CTest passed 73/73 each on the exact PR head; trace parser passed 11/11. Exact-head push and PR CI passed Ubuntu 24.04/macOS 15 Debug/Release (4/4 each), including clean Linux traces and both injected-open controls. See [push](https://github.com/spafee/GTraderPlatform/actions/runs/46830417009) and [PR](https://github.com/spafee/GTraderPlatform/actions/runs/46830423942).
- Merge commit `70b79d15904455c48a309a623b17ed8920e720a0` post-merge main CI passed all four configurations: https://github.com/spafee/GTraderPlatform/actions/runs/46831300152.
- Current source retains the boundary fixture; full macOS Debug/Release CTest passed 213/213 each. Parser suites rerun on 2026-12-09 passed 9/9 GRC2 and 6/6 SPSC. The acceptance record preserves an earlier unresolved isolated Ingress assertion and later passing reruns; this is not a claim that the race is impossible.
- Issue #73's original handoff requested an update while keeping it open, but the live issue is now closed. It remains closed and is not changed here. Remaining multi-route, second-domain reuse, #4/#5 and automation scope remains outside this one-route acceptance slice.
