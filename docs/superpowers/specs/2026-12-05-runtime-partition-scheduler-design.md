# Single-owner Runtime partition scheduler

Issue #5 calls for a bounded scheduler that advances multiple real partitions
without changing the ordering, ownership or durability contract inside a
partition. This first implementation uses the existing
`InMemoryPartitionEventLoopV1` for commands and completions.

## Ownership and registration

One scheduler belongs to one owner thread and manages at most 16 borrowed
loops. Application startup binds each loop using its existing entry point
before registering it. This keeps application-specific checks, such as the
GRC2 storage and Gateway owner checks, inside their current owners.

Derive each registration's tenant and partition from the loop's executor.
Reject a duplicate key, a loop that belongs to a different thread, an
unstarted or stopped loop, and a registration beyond capacity. Close
registration on the first run that visits a slot. Application startup must
finish binding before offering the loop and safely publish it when another
thread transfers the reference. Registration checks the bound owner before
inspecting owner-only state. A rejected operation preserves the registry and
fairness cursor. Make the loop and scheduler noncopyable and nonmovable.
An owner-only attachment flag in the loop excludes a second scheduler,
including another scheduler on the same owner. An attached loop rejects direct
ticks and stop requests. Only its scheduler invokes the private entry points.
The scheduler clears attachment flags on destruction on its owner. Loops and
their dependencies outlive the scheduler. Application startup creates one scheduler for the
partitions it assigns to this owner. Each scheduler enforces identity within
its registry. A process-wide worker pool and reassignment between owners
would require a separate ownership protocol.

## Scheduling and lifecycle

The caller provides storage for sampled tick results. The scheduler visits
at most the configured partition budget, the result buffer size, and the
number of registered partitions. It rotates from the last visited slot,
with at most one visit per partition in a call. Each visit retains the
existing loop's one-command and one-poll-per-completion-port bound. Idle and
backpressured slots still consume a visit, and the cursor advances for both.
With a positive constant effective budget B and N registered slots, every
slot is visited within ceil(N/B) calls. Partition ordering within its own
executor and completion ports remains authoritative.
Runs with no result slots leave registration open and preserve the cursor.
The configured budget must be positive. Reject recursive runs and lifecycle
operations made from a callback during a run. Preserve the loop's original
status even when a retrying completion port and an empty command FIFO
produce Idle.

Report the tenant/partition and the original tick result on each visit.
A fault affects its own slot. Other slots continue through the same round.
Allow the owner to request graceful stop by key using the loop's existing
drain checks. Continue scheduling a quiescing or draining loop until it
reports Stopped. Report the original first terminal result including command
status and consumed completions. Later visits report an empty terminal result
without calling the loop's callbacks. Application shutdown joins any background workers after the
existing drain or unresolved-work handling. Foreign-thread calls fail before
reading or mutating owner-only registry state.

Registration and scheduling use fixed storage. The scheduler adds no storage
I/O, waits, worker thread or callback allocation. The existing loop continues
to establish the hot-path I/O scope where it invokes callbacks.

## Acceptance

- Use real event loops and executors to prove ordered delivery across hot and
  cold partitions, one visit per round, repeatable fairness for small output
  buffers, and no progress or cursor change on a zero-size buffer.
- Exercise saturation, slow completions and backpressure on one partition
  while another advances. Cover fault isolation, pending completion during
  graceful stop, wrong-thread operations and invalid registrations.
- Integrate the scheduler through the existing causal GRC2 execution owner's
  registration method after its normal bind succeeds. Verify that the
  executor tenant and partition match the recovered stream before attaching
  the internal loop. Include a second ready partition on the same scheduler.
  Pin the existing fill, rejection and command replay outputs and verify
  graceful stop through the scheduler with the same dependency checks.
- Build and consume the Runtime independently and with the installed SDK.
  Collect throughput and per-partition P50/P99/P99.9 visit delays, maximum
  wait and completion rate for a fixed offline configuration. Keep scheduler
  measurements separate from worker, durable storage and transport timing.
  Retain the Linux owner I/O trace checks and their positive and negative
  controls for the migrated path.

This implementation establishes the shared Runtime API and one integrated
business consumer. Evidence for a second independent business consumer
requires its own integration run.
