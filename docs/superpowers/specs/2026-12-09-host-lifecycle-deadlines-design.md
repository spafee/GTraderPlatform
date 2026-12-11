# Host Lifecycle Deadlines and Diagnostics

## Intent

Make `TradingApplicationHostGroupV1` lifecycle progress observable and bounded
from the controller's perspective. A controller must be able to stop waiting
when an owner callback is slow, inspect the stage that is still active, and
retry later without invalidating callback contexts or releasing resources that
the owner may still reference.

This addresses the Issue #5 handoff requirement to define lifecycle deadlines
and diagnostics while retaining the existing fixed owner assignment and
application authority boundaries.

## Goals

- Replace unbounded controller waits in initial group startup and the
  synchronous owner-restart convenience path with resumable, deadline-aware
  progress APIs.
- Report group and per-owner lifecycle stages and terminal callback results
  through fixed-capacity snapshots without allocating memory.
- On deadline expiry, return `Pending`; retain owner threads, callback contexts,
  loops, workers, scheduler state, and all resources until their existing
  owner-thread cleanup has completed and the controller joins the owner.
- Preserve coordinated startup: all owners configure before any owner prepares,
  and no owner accepts submissions until all preparation succeeds.
- Preserve stop, drain, producer-quiescence, fault, and restart behavior in
  ADR-0023/0024.

## Non-goals

- Interrupting, cancelling, or forcefully terminating user callbacks or
  threads.
- Releasing a context, loop, worker, or scheduler because a deadline elapsed.
- Adding dynamic owner migration, cross-process coordination, distributed
  deadlines, or production trading behavior.
- Changing Strategy, Execution, OMS, Risk, Ingress, or Gateway economic
  authority.
- Claiming a hard real-time upper bound for OS thread scheduling or for the
  final `std::thread::join()` after an owner has published completion.

## Current behavior

- `start()` launches owner threads, then blocks in `wait_for_owners()` for
  configuration and preparation. `fail_start()` publishes abort and joins all
  launched owners before returning.
- `restart_owner()` blocks on an atomic wait until preparation finishes.
- `request_owner_restart()` plus `finish_owner_restart()` already provides an
  asynchronous restart path. `restart_owner_until()` wraps this existing pair
  with bounded polling and a steady-clock deadline.
- `finish_owner()` and group `finish()` are polling operations and return
  `Pending` while drain, producer quiescence, restart cleanup, or owner result
  publication is incomplete. They join only after observing a terminal owner
  result.
- Group state does not currently explain which startup/restart/cleanup stage is
  pending or expose per-owner progress as a stable snapshot.

## Proposed public behavior

Add a resumable startup pair:

1. `request_start()` launches owners and publishes the configuration phase,
   returning `Ok` once every configured owner thread is launched. It rejects
   invalid state/configuration. If thread creation fails before any owner
   launches, it returns terminal `StartFailed`; if creation fails after a
   partial launch, it publishes Abort and returns `Pending` while launched
   owners exit. `finish_start_until()` then returns `StartFailed` only after
   every launched owner is terminal and joined.
2. `finish_start_until(deadline)` advances completed configuration and
   preparation barriers, then waits for owner progress until the supplied
   `std::chrono::steady_clock::time_point`. It checks the deadline between
   progress observations and uses a short sleep rather than busy-spinning. If
   a barrier or rollback remains incomplete when the deadline expires, it
   returns `Pending` and leaves the group in its current observable stage. A
   later call resumes from that stage. It returns `Ok` only after every owner
   is prepared and the group Run phase has been published; terminal
   configuration/preparation failure is reported only after every launched
   owner has completed rollback and been joined. OS scheduling can delay return
   beyond the requested deadline; the API does not claim hard real-time timing.

The public signatures are (the group header includes `<chrono>`). The snapshot
contains fixed arrays with a capacity of 16; group and owner stage enums have
the exact values enumerated below. No heap allocation is introduced.

```cpp
TradingApplicationStatusV1 request_start() noexcept;
TradingApplicationStatusV1 finish_start_until(
    std::chrono::steady_clock::time_point deadline) noexcept;
std::optional<TradingApplicationHostGroupSnapshotV1> snapshot() const noexcept;
TradingApplicationStatusV1 restart_owner_until(
    std::size_t owner_index, TradingApplicationOwnerCallbacksV1 callbacks,
    std::chrono::steady_clock::time_point deadline) noexcept;
```

The existing `start()` remains as a compatibility convenience implemented by
requesting start and repeatedly progressing without a deadline. It retains
its existing blocking behavior and is documented as such. It must not be used
by deadline-sensitive controllers.

For restart, add `restart_owner_until(index, callbacks, deadline)` as a
convenience over `request_owner_restart()` and repeated
`finish_owner_restart()` calls. It polls at 100 microsecond intervals, bounded
by the remaining duration. A deadline expiry returns `Pending`; the controller
may manage healthy peers and call `finish_owner_restart()` again. The existing
`request_owner_restart()` / `finish_owner_restart()` pair remains the fully
asynchronous alternative. The existing `restart_owner()` stays a
blocking compatibility convenience.

Existing `request_stop()`, `finish_owner()`, and `finish()` remain
nonblocking progress operations. Their caller owns the wait deadline by
checking the steady clock between calls. The deadline-aware wrappers check the
clock between progress observations and sleep for at most 100 microseconds;
OS scheduling can delay a return beyond the requested time. Add lifecycle snapshot diagnostics
so a caller can distinguish drain, producer detachment, callback cleanup, and
owner join still outstanding.

## Lifecycle diagnostics

Add `TradingApplicationHostGroupSnapshotV1` and
`TradingApplicationOwnerSnapshotV1` fixed-capacity value types. The group
snapshot contains `stage`, `owner_count`, a lifecycle-transition sequence, and an array of
16 owner snapshots. Each owner snapshot contains `stage`, `configured`,
`prepared`, `result`, `restart_phase`, `submission_guards`, and `thread_exited`.
The group stage values are `Configuring`, `Launching`, `ConfiguringOwners`,
`PreparingOwners`, `Running`, `Quiescing`, `RollingBack`, `Stopped`, and
`Failed`. Owner stage values are `NotLaunched`, `Configuring`, `Configured`,
`Preparing`, `Prepared`, `Running`, `Draining`, `ProducerQuiescencePending`,
`ReleasingConfiguration`, `Exited`, and `Failed`. Unavailable statuses use
the existing `TradingApplicationStatusV1::Pending` sentinel. Add the
following diagnostics:

```cpp
std::optional<TradingApplicationHostGroupSnapshotV1> snapshot() const noexcept;
```

The snapshot is controller-thread-only, matching the existing state accessors;
wrong-thread access returns `nullopt`.
Per-owner stage/result fields read by the controller must be atomically
published or read only after an acquire observation of the corresponding
barrier. Guard count is derived from the existing admission word; the sequence
tracks lifecycle-stage and registration transitions, not each guard increment
or release. Snapshot
construction uses only preallocated arrays and performs no callback, join,
storage operation, or wait.

## State and lifetime rules

- A deadline is an observation/wait budget for one controller call, not a
  cancellation signal and not proof that an owner is safe to destroy.
- Expiry returns `Pending`; it does not publish `Abort`, cancel a restart,
  close additional admissions, call cleanup, join an active thread, or clear
  callback contexts.
- Explicit failure or stop continues to use the existing abort/stop protocol.
  Rollback and cleanup execute on each owning thread. If any callback is still
  running, the group remains alive and its contexts remain borrowed.
- Destruction remains invalid until all owner threads are joined, all producer
  submission attempts have ended, and applications have satisfied their
  existing producer-quiescence contract.
- A terminal owner may be joined by the controller after its completion
  publication. The deadline bounds waiting for lifecycle progress; the API
  does not claim OS-level timed join semantics.
- The API remains single-controller-thread and process-local. Existing owner
  index, partition identity, admission generation, and economic state
  contracts are unchanged.

## Failure handling

- Thread creation failure starts rollback for all already launched owners.
- Configuration failure or duplicate partition identity starts group abort
  before any preparation begins.
- Preparation failure publishes abort; owners that prepared successfully roll
  back on their own threads, and the failing owner releases any partially
  acquired resources through the existing cleanup callback.
- Deadline expiry during any of these stages is `Pending`, not a new failure.
- Partial thread-launch failure is a terminal startup error only after every
  already launched thread has exited and been joined; a request call cannot
  return a terminal failure while borrowed callback contexts are still live.
- Callback statuses remain authoritative. Diagnostics do not convert a
  timeout into `StartFailed`, `Cancelled`, or `PartitionFaulted`.
- Existing owner/group stop and restart cancellation semantics remain intact;
  a restart callback already executing must return before rollback proceeds.

## Compatibility and packaging

The new methods and snapshot type are additive to the installed C++20 Runtime
SDK. Existing methods keep their current signatures and blocking/polling
semantics. The SDK currently reports version `0.1.0` and does not promise ABI
stability; this change will not claim ABI compatibility beyond source-level
additivity. The installed-consumer test must compile and exercise the new API
from the installed package, not the source include path.

## Verification

Add deterministic latch-driven tests proving:

1. A blocked configure callback makes `finish_start_until()` return `Pending`
   at deadline; snapshot identifies that owner; group, loop, and callback
   context remain alive; releasing the latch allows startup to finish.
2. All configure callbacks complete before any prepare callback begins.
3. A blocked prepare callback returns `Pending` without opening admission;
   healthy peers do not poll; release completes coordinated startup.
4. Configuration and preparation failures roll back on owner threads and
   return terminal failure only after all cleanup and joins complete.
5. A blocked `release_configuration` is observable during restart rollback;
   deadline expiry does not release the callback context or reopen admission;
   retry observes cancellation/failure after cleanup.
6. Group stop and owner stop continue to preserve guard, drain,
   producer-quiescence, and healthy-peer progress semantics while diagnostics
   show the pending stage.
7. Repeated deadline expiry and retry do not duplicate callbacks, cleanup,
   owner launches, admission generations, or economic effects.
8. Wrong-thread diagnostics and lifecycle calls retain existing
   `WrongThread`/empty-result conventions.
9. An installed SDK consumer uses the new startup deadline and snapshot APIs.

Preserve existing lifecycle, economic replay, fault isolation, and syscall
trace tests. Run platform, standalone SDK, and installed-consumer suites in
Linux and macOS Debug and Release. Record exact HEAD and CI evidence. Do not
interpret local callback-latch tests as a bound on kernel scheduling latency.

## Open implementation choices

- Exact names and compact enum layout for lifecycle stages and snapshot types.
- Whether the deadline loop yields or uses a short bounded sleep while waiting;
  it must not busy-spin for an unbounded period, allocate, invoke callbacks,
  or hold Runtime locks.
- Whether the legacy synchronous convenience methods are implemented atop
  the same state machine or retained as wrappers around it.

These choices may be resolved by the implementer if they do not change the
public guarantees above. No open item permits forced cancellation or resource
release at deadline.
