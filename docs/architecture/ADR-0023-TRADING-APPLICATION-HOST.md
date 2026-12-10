# ADR-0023: Single-owner Trading Application Host

**Status:** Proposed for offline implementation
**Date:** 2026-12-06
**Scope:** Issue #5, Runtime SDK, Strategy and causal Execution

## Decision

The host owns one existing partition scheduler. It borrows configured
event loops and their application lifecycle callbacks. Strategy retains
its decision worker and records. Execution retains its storage and
Gateway workers, recovery gate and economic state. The host accepts up to
16 registrations using preallocated storage. Each registration has a
unique tenant and partition key. The construction thread owns start,
poll, stop and finalization.

## Startup

1. Configure each partition with an unstarted loop, a preparation callback,
   a producer-quiescence predicate and a cleanup callback. Application
   registration methods lend their private loop to the host. Validate the
   visit budget, uniqueness and callback completeness before calling a
   worker. Require a valid, unscheduled loop with an unbound producer and
   a drain predicate on every port. The Execution adapter also verifies
   that the loop key matches its configured Ingress stream.
2. Prepare each partition in configuration order. Each application
   starts its workers, confirms readiness, recovers its state and binds
   the owner endpoints. The producer endpoint is bound only after the
   host reports Running. Keep producer references private until that
   point and publish access using the application's existing thread handoff.
3. Attach each prepared loop to the scheduler. The host becomes Running
   after every partition has prepared and attached. A worker, recovery or
   registration failure closes admission on each attempted loop, discards
   the scheduler and calls cleanup in reverse order, including the failed one. This
   releases workers opened by a partially successful preparation.
4. A host with failed startup is terminal. The application constructs new
   loops and a new host for retry and recovers from the durable journals.
   An application adapter accepts a single host registration for its
   lifetime. A replacement host uses fresh adapter instances.

Preparation and cleanup are cold operations that use existing worker
start and join contracts. The application owns readiness failures in its
workers and the durable meaning of a recovered record. Lifecycle
callbacks return status through nonthrowing, non-reentrant interfaces.
For a recovered causal Execution partition, preparation requires the
existing recovered-source gate. For a fresh source, the Execution prepare
callback binds the owner and drives only the initial non-economic source
step to its applied cut before registration. It leaves the producer
unbound and returns failure if the source step faults or misses a cold
startup deadline.

## Polling and shutdown

An owner poll runs one bounded scheduler step using caller-provided
nonempty sample storage. Completion polling and ordinary commands stay inside the
existing event loop's I/O guard. A failed partition keeps its fault
visible in the visit result. The scheduler still advances other partitions.
Stopped and faulted slots retain their positions and still consume visit
budget until the scheduler is detached.

A stop request closes submissions for every healthy partition and
continues visiting them. The application keeps consuming outputs through
the existing owner API. A temporary backpressure result or a caller's
elapsed deadline keeps the host quiescing. The caller can continue polling
after that deadline. A healthy loop is drained only after its executor and
completion ports report complete drain. A faulted loop is terminal for
scheduling, with its interrupted operation still available for application
recovery. Report the two outcomes separately. RAM-only commands still
queued at a fault require upstream resubmission after reconciliation.
Report the interrupted Strategy range and the causal Execution stage
through their existing application interfaces.

Finalization is a separate cold call after drain or terminal fault
observation for all partitions. Before cleanup, every producer must stop
publishing and complete any application-level submit in progress. The
application's predicate confirms this from the producer on a synchronized
handoff or after it has joined the producer. A closed executor alone
cannot certify the entire application submit sequence, including the
Strategy payload publication. Require this confirmation for healthy and
faulted partitions. Detach the scheduler before cleanup and
clean up in reverse configuration order. Report failure if any partition
faulted. The host, callbacks and borrowed loop objects share the same
owner lifetime. Loop objects outlive the host and its scheduler.
Destroying a live host is a caller contract violation. Always finish
shutdown before destroying its dependent objects.

## Acceptance

Verify invalid and duplicate registration, wrong-owner calls, restart
recovery, readiness failure in a second partition, reverse rollback, a
pending durable completion across a stop request, and a faulted partition
with a healthy peer. Exercise both Strategy and causal Execution through
the installed SDK. Preserve the application-level replay, route Unknown,
quantity and economic fact assertions.

Run platform, standalone and installed SDK tests in Linux and macOS Debug
and Release. Trace the real Linux owner poll and its injected I/O control.
Measure throughput, scheduling delay percentiles, maximum wait and queue
high-water marks under the same fixed load. Record the independent
consumers and the private lifecycle code they replace before claiming
cross-domain reuse. This ADR covers the single-owner offline lifecycle.
Multi-owner and independent-machine verification remain separate.
