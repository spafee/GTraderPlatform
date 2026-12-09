# Risk worker authority credentials Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [x]`) syntax for tracking.

**Goal:** Move validated Risk evidence discovery to background workers and apply bounded, revocable credentials through the owner loop without stale or duplicate economic effects.

**Architecture:** Use source scoped authority generations, worker pre/post durable evidence validation, and ordered revocation/completion messages. The first milestone enables the fill path already represented by `PreallocatedRiskOmsV1`; cancellation, corrections, and query consumers remain separate milestones until their fixed-capacity owner state and durable recovery semantics are complete.

**Tech Stack:** C++20/23, existing `CompletionPortV1`, `BoundedSpscQueueV1`, `OwnedIngressBridgeV1`, CMake, CTest.

**Spec:** `docs/superpowers/specs/2026-12-04-risk-worker-authority-credentials-design.md`

## Global Constraints

- Simulation/offline only; no real venue, external ACK, or production deployment.
- Owner callbacks do not access storage, allocate, or wait.
- Credentials are fixed-size, volatile, one-operation values; durable journals remain recovery authority.
- Revocations and credentials are linearized on the owner thread through ordered bounded completions.
- Debug/Release CI on macOS/Linux and exact PR HEAD are required; independent physical hosts remain deferred.
- Keep PR Draft and preserve CI and Review gates.

## Review Focus

- Durable source authority changes during a worker scan; test worker post-scan revalidation and owner fence rejection.
- Revocation notice ordered before versus after a credential; test that owner state follows queue order.
- Queue saturation; test no cut advancement and safe retry from durable evidence.
- Conflicting event IDs and out-of-order source cuts; test fail-closed with no Risk/OMS mutation.
- Restart with in-flight volatile credentials; test discard and durable reconstruction before new admission.

---

## Work Breakdown

The full Issue #4 requirement spans independent owner transitions. Do not declare the Issue complete after the fill milestone.

### Milestone A: Source-scoped revocation fence and fill credential

**Files:**
- Modify `applications/execution_projection/include/gtrader/execution_projection/ingress_projection_bridge_v1.hpp`
- Modify `applications/execution_projection/src/ingress_projection_bridge_v1.cpp`
- Modify `applications/execution_projection/include/gtrader/execution_projection/owned_ingress_bridge_v1.hpp`
- Modify `applications/execution_projection/src/owned_ingress_bridge_v1.cpp`
- Modify `applications/execution_projection/include/gtrader/execution_projection/owner_durable_simulation_loop_v1.hpp`
- Modify `applications/execution_projection/src/owner_durable_simulation_loop_v1.cpp`
- Test `tests/owned_ingress_bridge_v1_test.cpp` and `tests/grc2_causal_flow_v1_test.cpp`

1. [x] Add failing tests for ordered revocation, stale generation, queue saturation, and no cut/position mutation on rejection. Exact replay, conflicting ID and out-of-order coverage remain in the existing projection suite.
2. [x] Run the focused bridge and owner-boundary tests after implementation; existing projection tests retain replay and ordering coverage.
3. [x] Add fixed-size bridge messages with the resolved event, source tuple, authority generation, and revocation payload.
4. [x] Add owner-only authority revocation and validation. Capture the generation before durable resolution and reject publication when it changed before handoff.
5. [x] Integrate ordered completion consumption into `OwnerDurableSimulationLoopV1`; reject stale-generation credentials and disable the applied cut after source revocation.
6. [x] Debug and Release full CMake/CTest passed 161/161 each. Linux owner-thread syscall trace was added. At this checkpoint, exact-head Linux CI was pending; PR #214 later completed its exact four-matrix CI.
7. [x] Commit and push the Draft PR stacked on #214; wait for exact-head macOS/Linux Debug/Release CI and trace. PR #214 completed both push and PR matrices with Linux owner trace gates.

### Milestone B: Fixed-capacity cancel transition

**Files:**
- Modify `applications/trading_sim/include/gtrader/trading_sim/preallocated_risk_oms_v1.hpp`
- Modify `applications/trading_sim/src/preallocated_risk_oms_v1.cpp`
- Modify `applications/execution_projection` credential and worker integration
- Add focused tests for `ExternalCancelConfirmedV1` semantics, late fills, replay, conflict, and capacity exhaustion

**Current progress (historical, before PR #220):** `PreallocatedRiskOmsV1` had owner-only `begin_external_cancel` and `apply_external_cancel`; worker credentials and durable recovery were then open. PR #220 and the later #242 grouped recovery supersede this checkpoint, as recorded in the completion addendum below.

**Verified so far:** Debug and Release full CMake builds and CTest each passed 161/161 before the final wrong-thread assertions were added; the updated focused target passed in both configurations afterward. This does not validate the still-unimplemented worker/credential integration.

**Current-source recheck (2026-12-05):** `AsyncIngressWorkerV1::run()` and `AsyncPartitionStorageOwnerV1::run()` both explicitly reject recovered Ingress WALs containing any cancel fact; `CausalRecoveryV1` only reconstructs fill/non-economic events. Thus neither recovery path can carry cancellation through the shared cut. The focused `execution_cancel_ingress_v1` test now asserts the cancel's exact `(sequence, byte_size, crc32)` prefix before and after reopen. Local Debug execution passed. The five focused existing targets `partition_storage_owner_v1`, `causal_recovery_v1`, `cancel_reconciler_v1`, `async_ingress_worker_v1`, and `preallocated_risk_oms_v1` also built and passed in Debug; they do not exercise cancel recovery. Post-merge main CI run `47410084947` has Ubuntu Debug/Release and macOS Release successful; macOS Debug remains queued. This is only supporting source-cut evidence; it does not close worker credential/recovery behavior.

**Implementation gate clarified:** Do not remove either recovery guard until typed recovered cancellation events retain their source sequence/cut, Risk+OMS durable convergence is verified on the background side, and owner recovery applies them before admission. The vertical slice spans both worker and partition storage recovery, `CausalRecoveryV1`, the resolved owner credential, and a single ordered cut. Merely marking cancel WAL records as supported would authorize an incomplete prefix and is forbidden.

**Implementation progress (2026-12-05):** The live `AsyncIngressWorkerV1` path now creates a typed `CancelConverged` completion only after its callback verifies durable convergence and the worker rechecks the exact classified prefix and source file. `DurableQuantityRiskLedgerV1::verified_cancel_binding` checks the exact Ingress fact, GRK binding, OMS command, registered source identity and historical prefix. Both ingress-worker and partition-storage recovery retain cancel events in producer-sequence order and require a background verifier; missing or changing evidence remains fail-closed. `CausalRecoveryV1` now interleaves a recovered cancel with GRC2, and a regression case proves route replay then cancel replay to owner cut 2; a missing-verifier case is rejected. Owner projection applies the typed fact through a preflighted fixed-capacity transition, preserving late-fill liability and avoiding partial pending state on stale residual.

The standalone Ingress factory now accepts a restart-stable cancel binding for
an exact fact, source epoch, Risk token and OMS command. It checks the OMS
order and hold scope before registering the command. If restart finds OMS
already committed, it verifies that command before completing Risk without
appending another OMS result. The grouped GRC2 startup still needs an ordered
reconciliation path before accepting new cancel authorizations.


**Verified on this tree:** Full Debug and Release builds completed; Debug and Release CTest each passed 164/164. The new owner credential, durable risk binding, async ingress recovery, and CausalRecovery tests passed; Python SPSC trace parser passed 6/6; `git diff --check` is clean. A code review found and fixed a recovered-completion status mismatch, then the CausalRecovery test passed again. The current branch still needs a fresh full Debug run after that review fix, Linux syscall trace and exact-head macOS/Linux Debug/Release CI. The independent physical-host check remains deferred as requested.

**Remaining Milestone B gates (historical, before PR #242):** The then-current tree had not wired the verifier hooks through grouped live/recovery paths. PR #242 later added the restart-stable authorization and ordered grouped recovery paths; see the completion addendum. This milestone does not complete all of Issue #4.

1. Add failing tests for exact cancel replay, mismatched residual, stale reservation/order revision, late fill after cancel, and overflow/capacity failure.
2. Preserve Risk and OMS authority boundaries and prove the preallocated transition matches the durable reconciler outcomes for every supported case.
3. Only then allow worker credentials to invoke the owner transition; otherwise retain fail-closed rejection.
4. Verify crash/restart rebuild from durable journals and no duplicate liability release.

### Milestone C: Corrections and read-only queries

**Files:**
- Modify preallocated owner state, worker credential payloads, query/checkpoint consumers, and their tests.

1. Specify correction revision chains, target identity, replacement/reversal liability semantics, and OMS atomicity from existing durable contracts.
2. Add failing tests for duplicate/conflicting/reordered/old-revision corrections and query visibility while sources are unclassified.
3. Implement fixed-capacity deterministic owner transitions and query snapshots only where durable acceptance is proven; otherwise reject and keep scanning in worker context.
4. Verify reopen/restart replay, checkpoint consistency, bounded capacities, no storage syscalls, and exact four-matrix CI.

**Implementation progress (2026-12-05):** The volatile `PreallocatedRiskOmsV1`
projection now has a preflighted, fixed-capacity correction transition for the
ADR-0018 one-step revision `0 -> 1` contract. It binds the correction target to
the exact fill source key retained by `BackgroundIngressResolverV1`, handles
Reverse and Replace deltas against active or confirmed-cancel liability, and
rejects stale prepared values, duplicate/conflicting identities, wrong source
epochs, and later revisions. The owner apply path allocates no memory. Focused
Debug tests pass for Reverse/Replace, cancelled-hold restoration, replay,
conflict, wrong source, old revision, over-authorized replacement, stale
preflight, and owner-thread access.

At this 2026-12-05 checkpoint this was only the volatile owner projection:
GRC2 worker/recovery credentials and durable Risk/OMS convergence were still
open. PR #242 later added correction credentials, grouped recovery, and
running-owner FIFO integration; see the completion addendum. This milestone
does not complete all of Issue #4.

**Owner-boundary follow-up (2026-12-05):** The existing Linux trace step covers
durable Risk API rejection in `HotPathIoScopeV1`, but did not trace the new
volatile `PreallocatedRiskOmsV1` correction preflight/apply path. Add an exact
TID trace window and `/dev/null` negative control for this transition. This
proves only that the volatile owner projection performs no file/descriptor
syscalls; it does not resolve cross-stream correction ordering or enable GRC2
worker/recovery credentials.

The test fixture brackets owner-side correction preflight/apply with the
existing TID markers. A `/dev/null` open can be injected inside the same window
to verify the Linux trace checker detects it. Local AppleClang Debug target
build and `preallocated_risk_oms_v1` CTest passed 1/1; the trace parser's
positive and injected-I/O controls passed with synthetic syscall records.
At that checkpoint this host had no `strace`, so only exact-head Linux CI could
provide the syscall trace. PR #242 later included the actual Ubuntu trace and
injected-I/O control. Independent physical-host validation remains deferred.

**GRC2 position query slice (2026-12-05):** `Grc2CommitGateV1::query_position`
returns a read-only position only with a ready storage owner, no pending
causal command, a current single-source applied cut, and an existing position
record. The result binds the value to the exact Ingress cut, GRC1 predecessor,
GRC2 identity, and owner-observed GRC2 command prefix. It distinguishes
unknown position from zero. Regression coverage proves unclassified durable
Ingress hides the query even when the prior projection cut remains present,
pending commands hide the query, stale cuts and wrong-thread reads are
rejected. Linux TID tracing for the owner query includes a `/dev/null` negative
control. At this checkpoint local AppleClang Debug focused tests and parser
tests passed, while full local Debug/Release and exact-head CI remained pending.
PR #242 later added the multi-source correction worker, correction recovery,
and Position/Settlement publication checks; see the completion addendum.

**Correction/query cut guard (2026-12-05):** A fresh audit found that the
volatile correction projection can mutate the same owner position without
advancing this gate's GRC2 prefix. The gate now fails the position query closed
after any such correction is applied. This guard is lifetime-latched because
no validated correction cut is currently part of the snapshot identity. A
regression test applies a Reverse to the recovered owner state and proves the
old GRC2 cut can no longer return a position. Targeted Debug test passed after
a test-first failure. AppleClang Debug/Release full build and serial CTest each
passed 165/165; the trace parser passed 6/6. At that checkpoint the exact-head
Linux trace and macOS/Linux CI remained pending; PR #242 later completed those
gates on the integrated correction path.

### Milestone C follow-up: corrections during a running GRC2 simulation

The existing recovery, Position and Settlement changes are prerequisites.
Use the current route worker, owner correction preflight and GRC2 recovery
instead of adding a second mutation path or a correction-specific owner queue.

- [x] Prove the original routed fill has a durable GRK2/OMJ binding before
  correction admission. Cover an already converged fill reopened at startup
  and a fresh routed fill through the running worker. For the latter, reuse the
  verified route, existing OMS hold identity and durable fill reconciler. Test
  rejection for an owner-only fill and a mismatched original source. Verify
  that sibling source validation leaves its writer lock available.
  The strict reconciler now checks the exact GRK2/OMJ original fill command,
  order and registered WAL before recording a pending correction. It rejects
  unrelated used correction commands and accepts an exact durable replay.
  Historical callers can still use the existing reconciler when the original
  OMS fill and the Risk registration used different command IDs. A live
  GRC2 route now supplies the Risk token and OMS reservation independently
  of the configured fill command. The worker verifies the hold before
  writing Ingress, records the pending command in GSW2, and reconciles the
  confirmed fill before witnessing the cut. Tests also exercise Replace
  after that fill and the restart window after Ingress but before
  Risk/OMS reconciliation. A restart without the pending fill authorization
  refuses activation. GSW2 stores the canonical report with the intent.
  If the writer stops before GTW persists the report, restart checks the
  saved payload against its source, authorization and historical route,
  appends the fill, and completes reconciliation without sending the
  Gateway claim again. A corrupted saved report leaves GTW unchanged.
  The causal owner checks execution and Position capacity before submitting
  a durable fill. The worker and owner share the guarded handoff with
  corrections. Polling exposes status and request identity, with the
  resolved credential held until the owner claims it. A deferred apply
  requires worker revalidation. Tests cover full execution capacity before
  GTW and revocation after the fill completion reaches the owner queue.
- [x] In the existing durable verifier factory and
  `partition_storage_owner_v1.cpp`, add a worker-only correction operation
  that binds an authorized correction to the exact original fill and the
  active source. Test raw, logical, OMS, Risk and classification interruption
  points in `tests/causal_recovery_v1_test.cpp`. Start from a route-backed
  fill, interrupt at each durable boundary including the source witness, and
  reopen using the same
  correction, Risk token and OMS command. Verify one economic effect,
  including when the prior operation's result is unknown. Test that missing
  authorization leaves a pending source unavailable and preserves the raw fact.
  The worker-side resume operation now reopens the pinned prepared GTC2, checks
  the GTR2 binding before writing, and finishes GTC2, OMS, Risk and Ingress
  classification. A regression restarts with a raw correction, an empty GTC2
  and an uncheckpointed GTR2. It verifies exact replay and rejects in-place
  GTC2 and GTR2 changes. An incomplete first GTC2 frame remains unavailable.
  Partition startup can now take the restart authorization and resume one
  pending raw correction. Startup verifies the original route, including the
  Risk token and reservation, before mutation. Legacy and promoted-route
  grouped fixtures verify classification, replay and the completed source
  witness.
- [x] Add a bounded correction request and completion to
  `partition_storage_owner_v1.hpp` and its worker. In
  `tests/grc2_causal_flow_v1_test.cpp`, submit a correction after a fill
  while the owner stays active. With the worker paused and with each ring
  full, confirm backpressure, the unchanged owner cut and unavailable
  Position publication. Verify that the same correction can resume once,
  and that later work cannot overtake it.
  The running owner FIFO submits prepared corrections through the same
  worker ring. Tests cover refusal at recovery capacity, a replaced
  checkpoint before raw commit, and a paused worker holding a pending query.
- [x] Connect the completion to `OwnerCausalExecutionLoopV1`,
  `AppliedIngressProjectionV1` and `Grc2CommitGateV1`. Test wrong scope,
  wrong epoch, out-of-order position, exact replay, conflicting payload,
  capacity exhaustion and revocation during handoff. Assert untouched
  economic state and cut on every rejected transition. Apply a Reverse and a
  Replace to different original fills in sequence. Verify the second append
  preserves the first proof without reapplying it. Query Position and verify the
  classified source cut and the exact durable evidence. Restart and compare
  the same Position and Settlement facts and receipts.
  The runtime Reverse and exact replay are exercised through a promoted route.
  Worker revocation wins over an unclaimed completion, including when GTC2,
  GRO2, the anchor or the source witness changes. The promoted-route fixture
  reverses one fill, applies an intervening non-economic event, and replaces
  a second fill using the same GTC2. The first correction retains its
  original bindings and both corrections publish the validated GRK head.
  A separate fixture restarts with the second raw correction unclassified.
  Both verify final Position and persisted Settlement replay. Startup
  rejects conflicting authorizations before writing to Ingress or GTC2.
- [x] Trace the real owner submission, credential application and query
  on Linux using the existing TID checker with its injected-I/O control.
  Verify durable writes run on the worker. Run full local Debug and Release,
  independent review, exact-head four-matrix CI, and post-merge main CI.
  The Linux workflow invokes the live promoted-route fixture. It brackets
  submission, handling the completion and querying Position on the owner.
  It requires a successful GTC2 write and sync on the same non-owner TID,
  and checks that an injected owner open is detected. Actual Linux traces
  passed on Ubuntu Debug and Release for the trace change. The live fill
  fixture additionally brackets the causal owner through an applied fill
  and a Position query, requiring an ordered write and sync for both GRK
  and OMJ on one non-owner TID. A durable cancel fixture uses the Ingress
  worker to reconcile the authorized cancel, reopens the journals to
  verify the exact command before issuing the credential, and traces
  owner submission and application. Repeat these steps on the combined PR head.

### Final audit

1. Compare every open Issue #4 and #5 acceptance item and each outstanding historical daily handoff with current PRs, merged commits, tests, Reviews, and exact-head CI.
2. Verify scheduler configuration and actual invocation evidence separately; use automation run records if exposed, otherwise report invocation history as unverified.
3. Reconcile or link each completed daily deliverable; do not count repeated tests as new development.
4. Keep physical independent-host checks explicitly deferred until the user reports hosts ready.
5. Do not close Issues or merge a Draft PR while any required CI, review, correctness, or restart evidence remains outstanding.

### Completion evidence reconciliation for worker credential slices (2026-12-09)

- PR #214 completed the source-scoped revocation fence, bounded fill/cancel owner state and owner-I/O trace gates. Its exact push and PR matrices passed Ubuntu 24.04/macOS 15 Debug/Release (4/4 each), including Linux positive and injected-I/O controls.
- PR #220 added ordered cancel credentials, durable Risk/OMS verification, recovered cancel replay, queue-full retry and owner revocation checks. Its updated exact head `30285281073840e53b3f89fb38006a1af158dfaf` passed hosted Linux/macOS Debug/Release.
- PR #242 completed the running GRC2 correction/cancel path: route-bound durable fill and correction authorization, startup recovery, bounded owner FIFO, Position query visibility, worker-side durable writes, and no-duplicate replay. The PR records independent review and operation-specific measurements. Exact PR CI passed all four configurations including Ubuntu owner-thread traces and injected owner-I/O controls: https://github.com/spafee/GTraderPlatform/actions/runs/47513699121.
- PR #242 merged at `cc3a19f1a4fef438d73fdf9a5fe57d1889a20928`; post-merge main CI passed all four configurations: https://github.com/spafee/GTraderPlatform/actions/runs/47515572783. Its local full CTest passed 189/189 each; current full local macOS Debug/Release CTest passed 213/213 each.
- This closes the specified Milestone A/B/C correction and query slices. The final audit above remains open: Issue #4 has broader acceptance beyond this plan, scheduler/automation invocation evidence still needs a separate audit, Issue #5 remains open, and independent physical-host checks are deferred.
