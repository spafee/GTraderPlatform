# In-memory partition executor and hot-path I/O boundary V1

## Intent

Issue #73 establishes a new P0 architecture constraint: business state
transitions belong in preloaded memory on a hot-path thread, while durable
commit happens asynchronously before any irreversible simulated send. The
current repository has an `EventEnvelopeV1` and synchronous durable ledgers,
but no partition executor. This first slice establishes one bounded runtime
partition and an injectable I/O boundary. It does not yet route Risk/OMS or
Gateway through that executor, so it cannot certify the whole application
hot path.

## Ownership and queue

`InMemoryPartitionExecutorV1` owns exactly one nonzero tenant/partition and
one registered producer namespace. Construction preallocates a fixed ring of
`EventEnvelopeV1` slots with a power-of-two capacity in `[2, 65536]`; no
resizing occurs. One producer thread submits and one owner thread drains.
Explicit one-time bind calls establish thread identity before either hot loop
starts; binding is not concurrent with submit/drain. A call from the wrong
thread fails without touching the queue or state. Head/tail use SPSC
release-acquire publication, and the power-of-two mask keeps indexing stable
across unsigned counter rollover. `Faulted` is atomic across threads.
`try_submit` is nonblocking and
does no filesystem or network work; it checks envelope validity, tenant and
partition identity, producer ID, and contiguous producer sequence. The first
accepted sequence is exactly the configured start sequence. Queue-full
returns `Backpressure` without consuming the sequence, so the same event can
be retried after drain. A wrong partition returns `WrongPartition` and is not
silently rerouted; cross-partition coordination is a separate contract.
Validation order is wrong thread, latched fault, invalid envelope, wrong
tenant/partition/producer, noncontiguous sequence, then queue full. An event
with sequence `UINT64_MAX` may be accepted, after which new submissions fail
`SequenceExhausted`; the caller starts a new producer epoch. Event ID
uniqueness is the caller's responsibility in this slice.

The owner drains FIFO using a function-pointer pair and caller context:
`prepare` is `noexcept`, validates without mutating authoritative state, and
`commit` is `noexcept`, performs the state transition after a successful
prepare. This avoids callback allocation on the hot path. A failed prepare
retains the head event, atomically latches `Faulted` and blocks further
drain/submit until a new executor is built from a separately verified replay
cut. No event is silently skipped. The contract requires commit to be
infallible and not perform storage I/O; a violating callback is outside this
primitive's guarantee.
The callback may return a logical result but cannot authorize a Gateway send
in this slice. The queue and callbacks are not durable; a crash may lose
unacknowledged events. Later AsyncJournalWorker/CommitGate work must make
durable ACK explicit before simulated send.

## I/O boundary and evidence

`HotPathIoScopeV1` is a thread-local RAII marker around owner callback
execution. `GuardedStoragePortV1` is an injected interface used in tests and
future adapters; calls made inside the scope are counted and rejected before
calling storage. A test that intentionally attempts one forbidden call must
observe one rejected attempt and zero downstream storage calls.
This is instrumentation, not a process-wide syscall interceptor. Existing
durable ledgers still call `write/fsync` directly and are not wired through
the executor, so this slice claims zero guarded-port calls during the test
hot path only. Supported thread-level syscall tracing and a full call graph
remain explicit acceptance gaps for Issue #73.

## Acceptance

1. Unit/contract tests cover preallocated capacity bounds, FIFO order,
   contiguous sequence, duplicate/gap, queue full retry, invalid envelope,
   wrong tenant/partition/producer and wrong-thread calls.
2. Owner callback runs inside hot-path scope; an injected storage call is
   rejected and counted, while a background worker outside the scope may
   call the same port. A failed prepare leaves the head event in place and
   latches the executor.
3. Tests demonstrate no allocation in `try_submit` and `drain_one` for a
   fixed callback. This runtime has no durable ACK API and cannot await one.
4. Full local Debug/Release CTest, exact-head Ubuntu/macOS Debug/Release CI,
   independent review, merge and post-merge CI are recorded separately.

## Limits

This first slice is a bounded offline runtime primitive, not an integrated
trading hot path or a production SPSC scheduler. It does not prove direct
syscalls are absent, implement Risk/OMS pure-memory transitions, publish
durable ACK, solve cross-partition Crossing, or establish latency/SLO claims.
