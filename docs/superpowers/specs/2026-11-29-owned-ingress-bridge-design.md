# Owned Ingress Resolution Bridge

Status: implementation design for Issue #73, simulation and offline only.

## Intent

The background resolver currently hands a copied `ResolvedIngressEventV1`
through caller-owned variables before the business owner applies it. That
pattern has no bounded ownership transfer, backpressure, or explicit
producer/consumer thread contract. A fixed-capacity bridge must carry the
already resolved value from one background thread to one business owner.
The owner must never open a WAL, resolve a route, allocate, or wait for a
storage operation while receiving a value.

## Chosen boundary

`OwnedIngressBridgeV1` is a preallocated single-producer/single-consumer
ring of `ResolvedIngressEventV1` values. The caller constructs it on the
business owner thread with capacity 2..65536. The background thread binds
itself once as producer before publishing results. Only a `Resolved` result
with an event created by that same resolver thread can be published. Full
capacity returns `Full` and leaves the caller's value intact for retry;
invalid or wrong-thread publication returns a distinct status. The owner
polls one value at a time without storage I/O or allocation. The ring is
transport only: `AppliedIngressProjectionV1` still verifies source,
sequence, route and quantities before mutation.

The bridge exposes `healthy()` for constructor capacity validation,
`BridgeBindStatusV1 {Bound, WrongThread, Invalid}` for producer binding,
`BridgePublishStatusV1 {Accepted, Full, NotResolved, WrongThread, Invalid}`
for publication, and `BridgeTakeResultV1` with status `Taken`, `Empty`,
`WrongThread`, or `Invalid` plus an optional owned event. Rebinding from
the same producer is idempotent. Producer claim uses atomic states
Unbound → Binding → Bound: only the winning thread writes its ID and
publishes Bound with release ordering; all readers acquire Bound before
reading the ID. The bridge is a friend of `ResolvedIngressEventV1` solely
to verify its resolver thread provenance.

The caller stops and joins the background producer before destroying the
bridge. An accepted value remains in the ring until the owner takes it;
`pending()` counts queued values only. It does not count a value already
taken but still awaiting `AppliedIngressProjectionV1::apply`, including a
`RetryLater` result. The owner keeps responsibility for that local value
until application or durable replay. While the producer runs `pending()`
is a snapshot; after producer join it is the exact queued count.
Neither bridge publication nor transfer is a durable business ACK. On
process restart, durable Ingress/GRO2/GRC2 replay remains authoritative.

## Rejected alternatives

Queuing raw Ingress completions would force route lookup on the business
owner or add another unbounded stage. Queuing borrowed pointers would let
the resolver or its WAL lifetime invalidate a pending value. A mutex queue
could be bounded, but its lock would add an avoidable owner wait; the SPSC
contract matches the existing one-resolver/one-owner partition flow.

## Acceptance

- Capacity and wrong-thread failures do not consume a value or advance
  the ring.
- The producer can retry the same value after the owner drains a full ring.
- Owner poll and projection apply perform no allocation or storage calls.
- The existing simulated Ingress → durable route resolution → Risk/OMS/
  Position test uses the bridge across real threads for both an economic
  and a non-economic event; duplicate, wrong-session and foreign-source
  rejection remain explicit.
- macOS Debug/Release CTest, independent review, exact-head Ubuntu/macOS
  Debug/Release CI and post-merge main CI remain distinct evidence.

This does not add multi-source composition, corrections, a live venue, or
cross-node fencing. It does not close Issue #73 by itself.
