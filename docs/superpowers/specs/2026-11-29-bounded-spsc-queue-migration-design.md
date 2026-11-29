# Shared bounded SPSC transport and two-domain migration

## Intent and boundary

Issue #73 calls for one reusable, preallocated, nonblocking single-producer/
single-consumer queue in the C++ runtime. Today `OwnedIngressBridgeV1` in
Execution Projection and `GatewayClaimQueueV1` in EMS each own a separate
head/tail ring. The first moves a resolved durable Ingress completion to its
business owner. The second reserves a simulated route, makes it visible only
after durable Outbox `Unknown`, and lets a simulated Gateway take it. This
slice extracts their transport mechanics and migrates both real consumers.

The queue is a volatile transport. It does not create durable authority,
authorize orders, implement a Gateway session, or replace any Journal, Outbox,
CommitGate, Replay, or ownership protocol. The `InMemoryPartitionExecutorV1`
provides the existing release/acquire and fail-closed sequencing reference;
its event sequencing and transition callbacks remain in that executor for
this slice. More domains can migrate after the two existing consumers prove
the shared contract.

## Goals and limits

- Preallocate all ring slots at construction. No queue allocation, storage
  syscall, physical database query, mutex, condition wait, or persistence ACK
  wait occurs in a successful or rejected producer/consumer operation.
- Preserve FIFO, capacity accounting, slot wrap, single-writer/single-reader
  ownership, nonblocking full/empty responses, and checked index exhaustion.
  A producer at `UINT64_MAX` fails closed rather than silently reusing an
  index. A reserved but unpublished slot is invisible; abort retains every
  previously published value and allows a later attempt in the same slot.
- Preserve all public domain status enums and observable queue behavior in
  both existing wrappers. `OwnedIngressBridgeV1` continues to reject wrong
  producer provenance, bind its owner at construction, allow a repeated bind
  by its current producer, map index exhaustion to `Full`, and require a
  joined producer before destruction. `GatewayClaimQueueV1` continues to
  reject bad route plans, require an active consumer, map index exhaustion
  to `SequenceExhausted`, and coordinate `close_for_consumer()` with an
  in-flight reservation before draining. GRC2 still checks the expected
  session before claim; legacy GRC1 still persists and publishes a mismatched
  session claim as `Unknown`, then leaves it at the queue front for
  reconciliation. This migration does not tighten that GRC1 policy.
- Keep the Outbox's order: reserve capacity, persist `Unknown`, then publish.
  On persistence failure or rejected validation, cancel the reservation.
  Neither the generic queue nor a successful reserve grants send authority.
- Migrate both Execution Projection and EMS by removing their duplicate
  head/tail/slot arithmetic while keeping their distinct business checks.
  Do not change current WAL bytes, schema, source cuts, or recovery behavior.

This is an offline/simulation change. It does not claim full Issue #73
acceptance, real venue ACK, actual cross-host fencing, zero storage I/O in
the complete trading call graph, or production performance.

## Transport contract

The runtime component is a header-only C++20 `BoundedSpscQueueV1<T>` under
`runtime/include/gtrader/runtime`. It owns a fixed-capacity array of
`optional<T>` slots and cache-line-separated atomic monotonic head/tail
indices. It is noncopyable and nonmovable. Construction validates nonzero
capacity and representable allocation; domain wrappers may impose stricter
limits. Allocation failure is a construction failure, never a hot-path
fallback. Producer writes the unpublished slot and release-publishes the
tail; consumer acquire-reads the tail, takes the value, clears the slot and
release-publishes the head. The reverse acquire edge lets the producer reuse
the slot. A failed push or reserve leaves indices and published values intact.

The API provides a bounded one-shot push/take path and a producer-only
reserve/write/publish/abort path. Reservation tracks whether the value was
written: publishing an empty slot is refused. An abort clears the unpublished
value, while an abort after publish is a no-op because existing Outbox scope
guards call cancel on exit. The consumer can inspect the front value without
consuming it, then take it, so Gateway session mismatch retains the plan.
The queue reports invalid configuration, wrong-thread, full/empty,
already-reserved and index-exhausted outcomes without blocking. A producer
and consumer each bind once; binding and normal calls validate their own
thread. The queue does not allow producer/consumer transfer or concurrent
destruction. Its owner must stop and join both sides before destruction.
`pending()` is a bounded observational snapshot clamped to the capacity,
never an admission or durable authority decision; it must not spin forever
while a producer or consumer continues making progress.

Supported `T` must have nothrow move construction/destruction and a
nonthrowing producer emplacement path. The wrappers keep their existing
value-copy and provenance rules; compile-time checks reject unsupported
payload types. A producer must not retain a mutable slot pointer after
publication or abort. A consumer front-inspection API may return a copy for
nothrow-copyable values, or a scoped read-only view with a documented
lifetime. The reserved slot is only mutable by the bound producer. The exact
result type and helper names are builder choices so long as the above states
remain distinguishable.

## Migration order

1. Add the standalone queue and deterministic contract tests. Cover capacity
   one and two, FIFO over multiple slot wraps, full/empty, aborted and
   unpublished reservations, wrong-thread producer/consumer, rebind attempts,
   pending snapshots, final index exhaustion, and stop/join/destruction.
   Use a controlled test-only index seam or narrow-index instantiation for
   deterministic exhaustion; do not require 2^64 operations or expose a
   production index-reset method.
   Add a two-thread stress case with bounded timeouts and a monotonic sequence
   assertion. Where available, run a sanitizer build without treating its
   absence on a platform as a pass.
2. Move `OwnedIngressBridgeV1`'s slot and head/tail transport to the queue.
   Keep its producer provenance and owner-thread policy in the bridge.
   Retain existing real-fixture Ingress→Projection tests, zero allocation on
   owner take/apply, and wrong-thread/full/empty statuses. Add a queue-full
   and recovery test that checks exact order after the consumer frees a slot.
3. Move `GatewayClaimQueueV1`'s slot and head/tail transport to the same
   queue. Keep its consumer-active/session and in-flight close protocol in
   EMS. Release the in-flight bit only after the queue has published or
   aborted. Existing GRC1/GRC2 Outbox paths still reserve, durably write Unknown,
   then publish; cancellation leaves no visible claim. Test both durable
   failure and close-during-reservation, plus session mismatch, replay,
   queue saturation and simulated Gateway stop. Existing Outbox/Gateway
   integration tests remain mandatory.
4. Verify the combined tree, not only isolated targets. Inspect call paths
   for storage on the business owner. Extend the existing Linux thread-level
   syscall trace with positive control to the migrated owner take/apply and
   simulated Gateway claim windows where the platform supports it. Record
   exact calls that remain on background workers. Never infer full-path zero
   I/O from only these windows.

The first migration can land as one small PR and the second as a dependent
PR. Each requires independent review, exact-head Ubuntu/macOS Debug/Release
CI and post-merge main CI before the next integration step. If both are in
flight, validate their combined tree locally and on the updated PR head.

## Measurements and evidence

Before and after each migration, run the same fixture on the same host,
build type, queue capacities and load. Report producer publish and consumer
take/claim latency P50/P99/P99.9, bounded in-process throughput, allocation
count and CPU time; record hardware, compiler, repetitions and raw samples.
Do not call fixture runs/s order throughput or reinterpret the existing
GRC2 `gateway` and `gateway_only` intervals. A regression needs analysis
before merge, not a relaxed test. Existing durable-ready and simulated
Gateway measurements remain separate.

Source review must identify the deleted per-domain ring indices and the
new shared calls in both domains. Tests must preserve the `Unknown`-before-
publish barrier and prove no simulated external effect from an unpublished
slot under storage failure, ACK loss, restart and worker stop. Existing WAL
and recovery suites remain in the full matrix; this queue alone does not
strengthen their durability guarantee.

## Builder decisions

Choose a small result API and compile-time constraints that preserve all
states above. Keep business status translation in the wrappers. Prefer
ordinary C++20 atomics and existing CMake/CTest conventions; add no runtime
dependency. Do not migrate unrelated private queues or expand to MPSC/MPMC,
Event Bus, IPC, live Gateway, or production storage in this slice. No real
orders, funds action, production deployment, WAL deletion, Secrets, permission
or protection-rule change is authorized.
