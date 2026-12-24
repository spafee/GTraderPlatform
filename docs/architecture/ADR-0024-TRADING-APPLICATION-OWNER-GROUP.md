# ADR-0024: Same-process Trading Application Host group

> 本文涉及 GRO2 外发、存储门禁及全读专项的内容已失效。见 [ADR 0034](ADR-0034-MEMORY-ONLY-EXECUTION.md)。

**Status:** Proposed for offline implementation
**Date:** 2026-12-06
**Scope:** Issue #5, fixed assignment on multiple owner threads in one process

## Decision

Add an SDK group that runs one ADR-0023 Host on each of its owner
threads. A controller adds up to 16 owner configurations and controls
one group startup and shutdown cycle. It can restart a joined owner
while the group runs. Each owner has a visit budget, a cold
configuration callback and a bounded owner-side visit callback.
Application contexts outlive their owner join. Loops outlive their
own local Host. The group uses fixed registration, partition-key and
visit arrays.

The group exposes the following API in
`gtrader/runtime/trading_application_host_group_v1.hpp`.

- `TradingApplicationOwnerCallbacksV1` contains a context pointer, a
  nonthrowing `configure(void*, TradingApplicationHostV1&)` returning
  `TradingApplicationStatusV1`, and
  `on_visits(void*, std::span<const PartitionVisitV1>) noexcept`.
  An optional nonthrowing owner release callback runs after local Host
  destruction, including after startup abort.
- `add_owner(visit_budget, callbacks)` assigns the next owner index.
  Startup can use `request_start()` followed by repeated
  `finish_start_until(steady_clock_deadline)` calls. `Pending` means a
  configuration, preparation, or rollback stage is still running; callback
  contexts and resources remain alive. The legacy `start()` is a blocking
  compatibility wrapper. The controller calls `request_stop()`, `finish()`,
  `state()`, `request_owner_stop(index)`, `finish_owner(index)`,
  `request_owner_restart(index, callbacks)`, `finish_owner_restart(index)`,
  `restart_owner(index, callbacks)`, `restart_owner_until(index, callbacks, deadline)`,
  `snapshot()`, `owner_submission_ticket(index)`,
  `owner_has_faulted_partition(index)` and `owner_result(index)` on its
  construction thread.
- Producers use `try_begin_submission(ticket)` to hold admission for one
  endpoint bind or submit call. The move-only guard releases on scope exit.
  The attempt is bounded and may fail on contention. Applications release
  guards before waiting for completions, detachment, or shutdown. Each ticket
  belongs to one owner generation in one group. The observation methods
  report admission at the point of the call. The index-only gate observes
  the original registration.

The owning application builds thread-affine components in the
configuration callback and registers loops using the existing Host API.
Configuration allocates and registers only and propagates any registration
failure. The group holds each local Host's startup while configuration
runs. Applications retain private producer references until group release and certify quiescence using the
existing per-partition predicate.

## Coordinated startup

1. Create each Host on its permanent owner thread and run configuration
   there. Publish the resulting keys and configuration status to the
   controller. A duplicate tenant/partition key, an empty owner or a
   configuration error aborts before any local Host prepares a worker.
2. Once all owner registrations pass, release local Host preparation.
   Each Host starts its workers and validates its recovery gate on its
   own thread. Preparation callbacks follow the existing synchronous
   startup contract.
3. After all preparations succeed, release the group atomically. Owner
   threads can now poll, and producers can bind through the application
   handoff. No owner polls its ordinary commands during either barrier.
4. If a thread cannot launch or any configuration fails, release waiters
   and join the launched threads. If a preparation fails, its Host
   rolls back the attempted starts. Other successfully prepared Hosts
   roll back on their own threads without entering the polling phase.
   Cleanup reports StartupRollback. A durable non-economic source bootstrap
   may remain available for later recovery. The group is terminal after
   failure.

`request_start()` launches the configured owner threads without waiting for
their callbacks. `finish_start_until(deadline)` advances completed barriers
and waits in short bounded intervals for configuration, preparation, or
rollback progress. It returns `Pending` at the deadline and can be called
again. A partial thread-launch failure or callback failure publishes Abort,
but the terminal error is returned only after all launched owners have
completed owner-thread cleanup and been joined. Timeout does not publish
Abort, cancel a callback, join a live thread, or release a callback context.
The deadline is a controller wait budget, not a hard real-time guarantee.
`snapshot()` reports group and owner stages, callback statuses, restart phase,
submission guards, and thread-exit state from fixed storage. It is
controller-thread-only and does not wait or join.

## Polling and stop

Owner threads drive the existing scheduler with fixed visit storage.
They invoke the visit callback on the same thread inside the Runtime
hot-path I/O scope. A callback can inspect results and consume its
application completions. It must be bounded, nonblocking and may not
drive a Host. An idle owner yields. Before the first faulted visit reaches
the callback, the owner publishes a fault flag that the controller can read.
The flag records whether any partition on that owner has produced a faulted
visit. It stays set through shutdown. Healthy partitions keep making progress
under the existing per-partition admission rules.

The controller clears one owner's admission with `request_owner_stop(index)`
or closes every owner with `request_stop()`. Each affected owner continues
polling while outstanding submission guards exit, then closes its local
endpoints, drains accepted work and waits for producer quiescence. The guard
pins the call across shutdown. The endpoint still reports its own admission
or fault result. Every producer still certifies detachment and quiescence.
All producer calls, including unsuccessful attempts to acquire a guard,
must finish before group destruction. Applications using the observation
methods alone also cover the full endpoint call with the
producer-quiescence predicate. Cleanup and configuration release run on
that owner.

`finish_owner(index)` returns Pending while that owner still has work,
an attached producer or pending cleanup. Once those steps finish, the
controller joins the thread and can inspect `owner_result(index)`.
Healthy peers can continue independently. Group `finish()` waits for all
owners and joins any remaining threads after the group stop request.
Its result includes faults from owners joined earlier. Destroy the group
after joining its threads.

## Owner restart

After joining an owner, the controller can call `request_owner_restart`
to create a new local Host. The owner verifies the original set of partition
keys and prepares its workers. The controller polls `finish_owner_restart`
to publish the prepared generation or reap the attempt after failure or
cancellation. It can continue managing peers during preparation and cleanup.
`restart_owner_until(index, callbacks, deadline)` requests one restart and
waits for completion or deadline. Expiry returns `Pending`; the callback
context remains borrowed and admission remains closed. Continue the same
attempt with `finish_owner_restart(index)`. `restart_owner()` remains the
blocking compatibility convenience.

Owner or group stop cancels an unreleased restart. The owner rolls back
prepared workers and releases configuration on its own thread after any
in-flight callback returns. Cancellation observed before configuration
skips configuration and its release callback. Poll `finish_owner_restart`
to collect the attempt's status. `finish_owner` and group `finish` can
also join an unreleased attempt after cleanup. They report the last
released generation's result. A failed or cancelled attempt keeps
admission closed. Retain callback context until the attempt is joined.

The controller hands the new ticket and endpoints to the next producer.
Old tickets stay closed across later restarts and group address reuse in
the same process. Each joined generation has finished all admitted operations
and released its producers. The group retains an earlier owner's fault when
the latest generation drains successfully.

## Verification

Use actual owner threads for global duplicate detection, delayed group
release, second-owner preparation failure and rollback, fault isolation,
independent owner drain and producer-quiescence shutdown. Exercise the group
with Strategy and causal Execution on different owner threads through the
installed SDK.
Join the Strategy owner following a journal fault. Verify that Execution
still accepts work, completes a pending storage command during its own
drain, and recovers the durable fill after restart.
In the restart scenario, reload the Strategy journal under a fresh owner
after the Execution owner has queued a command with paused storage. Replay the
first Strategy decision without growing the journal, then complete the
previously unresolved quote once. Verify the old producer ticket is closed.
Restart Execution within the same group while Strategy retains its original
owner and ticket. Withhold the GRO2 path during the first attempt and confirm
recovery rejects it. Restore the journal, replay the earlier fill and stale
command against unchanged Ingress, GRC2, and GRO2 bytes, then record one new
simulated fill and recover both fills from the resulting journals.

Repeat the restart with a retained manifest, two sealed continuations, and
a full active segment. Test two faults separately. Withhold the selected
cut store, then substitute different canonically encoded bytes in the oldest
sealed continuation at the same file identity. Both attempts leave Execution
admission closed while Strategy continues on its original ticket. Restore
the fixture and replay both commands with no Gateway handoff or change to
the existing journal bytes.

The next simulated fill forces one rollover before its Ready and another
before its Unknown. Verify the four consecutive sealed generations and the
selected active cut, the original and new fills' logical offsets and original
WAL identity, and the unchanged bytes of the earlier route history.

Preserve durable replay, economy, Gateway and existing syscall trace
assertions. This design uses an in-process, fixed partition assignment.
The [offline load procedure](../verification/2026-12-06-trading-host-group-load.md)
measures per-partition progress, backpressure, and recovery with the installed SDK.

The process-crash acceptance case runs both business owners in a child process.
It waits for a completed four-lot Execution fill and two recorded Strategy
quotes. The second Strategy quote completes while the next Execution command
waits in the storage queue. The controller signals this boundary with the
storage worker paused before dequeue. The parent sends SIGKILL and waits for
the child before reopening the business journals. The source registry remains
open in the fixture parent throughout the crash.

The parent replays both Strategy quote decisions without growing the journal.
It restarts Execution through the SDK, checks that the completed fill command
replays, and resubmits the pending command to obtain its first durable stale
revision outcome. A second restart checks that both Execution commands replay
with their original statuses, one fill, a four-lot position, unchanged GRO2
bytes, and no repeated Gateway claim.
Run `ctest --test-dir build-runtime-consumer -R '^trading_application_host_group_process_crash_v1$' --output-on-failure`.
This simulates process failure on a running host with the existing filesystem.
