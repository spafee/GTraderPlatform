# P0 Event Loop completion liveness and simulated consumer design

Status: the user accepted the 2026-12-01 Runtime recommendations in [Issue #73](https://github.com/spafee/GTraderPlatform/issues/73), and has authorized direct offline implementation. This document fixes implementation choices against main `70b79d15904455c48a309a623b17ed8920e720a0`. It does not authorize live trading or production deployment.

## Intent

`InMemoryPartitionExecutorV1::drain_one_v2()` keeps a `RetryLater` command at the FIFO head. The existing `CommitGateV1` needs its owner to call `poll()` to consume a durable ACK and clear that condition. A caller that only drains the command queue can therefore starve its own ACK. The prior [owner/durable acceptance](../../verification/2026-12-02-owner-durable-boundary-acceptance.md) proved an offline causal path but its test thread manually chose the polling order. This slice moves that order into a reusable bounded Event Loop and makes the simulated business consumer use it.

The `pending()` monitor currently retries atomic snapshots without an explicit bound. It must become a constant-load approximate observation; admission and durable authority remain with the queue and worker APIs, never with that monitor.

## Runtime scheduling contract

Add `InMemoryPartitionEventLoopV1` in `runtime`. It borrows one `InMemoryPartitionExecutorV1`, one `PartitionTransitionV2`, and a fixed construction-time array of at most eight `CompletionPortV1` callbacks. Each callback is a `noexcept` function pointer plus context. `bind_owner()` binds both loop and executor on the same thread exactly once; the producer may already be bound. All ports are registered at construction. No callback registration, allocation, dynamic dispatch or capacity change occurs in a tick.

`tick()` has a fixed budget: visit every registered completion port at most once in rotated order, then attempt exactly one ordinary command drain. Completion results are `Empty`, `Consumed`, `RetryLater` or `Fatal`. A port may return `RetryLater` only without popping or applying its completion; it is revisited on the next tick. `Fatal` latches loop failure and skips the command attempt. A tick never waits for a worker. A completion can advance within one tick even when a command remains at the FIFO head on `RetryLater`; a continuously ready completion port cannot starve ordinary commands because each tick still attempts one. A full command queue returns its existing `Backpressure` promptly. Capacity and durable authorization are checked by the underlying queue, gate and Outbox; `pending()` is only telemetry.

Each completion callback runs in `HotPathIoScopeV1`. The loop does not implement a new WAL, ACK format or trading state. It also does not claim global order across independent producers: `producer_sequence` is per source, while the loop's tick/port order is a local scheduling observation. Existing durable cuts and event identities remain authoritative. A callback can postpone downstream work in a preallocated slot; it must not discard an ACK or grant send permission before GRC1/GRO2 durability. A stopped/faulted port makes its consumer fail closed and leaves recovery to the existing replay APIs.

The existing `AsyncRiskOmsJournalWorkerV1` ACK ring, `AsyncGrc1OutboxWorkerV1` completion ring, simulated Gateway response queue and `OwnedIngressBridgeV1` are already distinct bounded ports. The loop polls these ports; it does not add an unbounded ACK queue. Their capacity, backpressure and recovery contracts remain intact. The independent Ingress owner and Journal worker stay on their existing threads.

## Actual simulated consumer

Add one offline `OwnerDurableSimulationLoopV1` adapter in `applications/execution_projection`, which already links the Risk/OMS, EMS, Gateway and Projection libraries. It owns scheduling and preallocated orchestration slots, not a second Risk/OMS/Execution/Position authority. At construction it receives the existing `CommitGateV1`, async Outbox, simulated Gateway, owned bridge, in-memory Projection and an immutable bounded table of command/event/route descriptors. It validates exact tenant, partition, producer and descriptor identities before submitting an envelope to the existing executor. It maps an envelope to its preloaded Risk/OMS command and uses `prepare_submission`/`publish_prepared` in the ordinary command transition.

Its completion ports call the existing gate poll, Outbox poll, Gateway response poll and bridge take/apply methods. A verified GRC1 cut is held in a bounded slot until `submit_fresh()` accepts it; the cut cannot be fabricated from `TransportAccepted`. GRO2 Unknown and Gateway claim remain worker-owned, and a Gateway handoff is not a venue ACK. The Gateway response yields a report only through `SimulatedGatewayV1::fill()` with the preloaded expected session, then a capacity-one SPSC report handoff to the distinct background Ingress owner. That owner submits to `AsyncIngressWorkerV1`, polls durable completion, resolves outside its marked hot window and publishes into the existing bridge. The business completion port applies only a resolved event to the existing `PreallocatedRiskOmsV1`/Projection. The adapter must not turn a failed or uncertain completion into a fresh send attempt.

The prior test fixture will instantiate this adapter and drive `tick()`; it may set up durable journals, pause workers and inspect outcomes, but may not manually poll gate/Outbox/Gateway/bridge for the normal causal path. If an API cannot preserve the verified cut across a full downstream queue without allocation or copying unsafe authority, add a bounded move-only slot in this adapter and test backpressure before proceeding. Do not weaken an existing credential type.

## `pending()` contract

Replace the retry loop with a fixed number of atomic loads (one head and one tail, with a clamp to `[0, capacity]`). The result is an approximate occupancy sample, not a reservation, admission decision, durable cut or Gateway authorization. The exact producer and consumer operations remain `try_submit()` and `drain_one_v2()`. Tests cover empty/full, concurrent movement, monotonic index advancement, bounded operation count and continued correctness under contention. Document the approximation at the declaration and remove any test assumption that `pending()` is an exact concurrent safety oracle.

## Safety and validation

The first deterministic test pauses the GRC1 worker after command A is accepted, puts B at the command head, saturates the ordinary queue with C, and observes B `RetryLater`. Releasing the worker must allow A's durable completion to be processed within a bounded number of loop ticks even though B remains at the head. B and C then advance in source order, with no unauthorized Gateway claim or duplicated Risk/OMS mutation. Use latches and tick counts; wall-clock deadlines are deadlock guards only.

Additional cases cover a continuously ready completion port alongside normal commands, callback `RetryLater` and `Fatal`, wrong owner thread, wrong tenant/partition/producer/correlation, duplicate and out-of-order ACK/report, stopped worker, GRC1/GRO2 sync uncertainty, Unknown without blind resend, restart/replay with the same economic state, queue full and close. Unit tests prove scheduler invariants; an integration test uses the real simulated chain, not a callback that merely increments a counter.

Extend the Linux `strace -ff` gate from PR #101 to mark actual loop tick owner windows and reject injected storage `open` in each owner, while attributing successful GRC1/GRO2/Ingress sync to worker TIDs. The existing trace window keeps setup, recovery and resolver I/O outside the business owner. Exact-head Ubuntu/macOS Debug/Release builds and CTest, independent review and post-merge main CI are required. Local Release measurements report raw samples and environment for owner compute-only tick, durable-ACK wall time and simulated Gateway handoff separately, with P50/P99/P99.9, throughput, CPU and allocations. Measurements are offline observations, not production SLOs or a claim that historical EMS tail latency is explained.

## Limits

This remains Safe Mode simulation. It does not implement a global multi-producer order, cross-host fencing, physical database interception, all Market Data/Strategy/Settlement migrations, real venue acknowledgement, zero RPO or production latency guarantees. This is the first actual Event Loop consumer; it does not add a second-domain reuse count to Issue #5. Issues #73, #4 and #5 stay open until their broader acceptance items are independently evidenced.

## Builder decisions

The implementer may choose exact callback names and fixed capacities, and may split the adapter by business/background ownership to keep files focused. Those choices must preserve the above authority and thread boundaries. Existing WAL formats, journals and domain types are reused without modification unless a specific failing test proves a minimal change necessary.
