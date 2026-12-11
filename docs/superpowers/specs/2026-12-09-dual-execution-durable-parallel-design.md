# Dual Execution Durable Parallel Validation

## Intent

The existing same-HostGroup parallel fixture proves that two Runtime Execution
partitions run on different owner threads, but it does not exercise the
partition storage workers, economic journals, route claims or restart behavior.
This fixture closes that evidence gap for the offline simulated path.

## Required scenario

Run two independent Execution partitions, keys `(1, 7)` and `(1, 10)`, as
separate owners in one `TradingApplicationHostGroupV1`. Each partition owns a
distinct Ingress WAL and source stream, GRC1/GRC2 journals, GRC2 anchor,
GQD1/GRF1 route evidence, GRO2 WAL, preallocated Risk/OMS state, storage worker
and simulated Gateway queue. Shared immutable market-reference evidence is
allowed. The two orders use distinct command, reservation, plan and execution
identities so state from one partition cannot satisfy assertions for the other.

Each owner accepts one simulated command and follows the existing causal path:
durable GRC2 ACK, owner-thread business apply, classified fill, GRO2 Ready,
durable Unknown, then one simulated Gateway handoff. Timestamp command submit
and completion per owner and require a positive overlap while distinct owner
threads are active. Each partition has its own source registry and manifest;
the current storage contract requires exactly one source per manifest.

Pause partition 10's storage worker at its Gateway publication barrier after
the route is durably Unknown. Partition 7 must complete its durable command and
route while partition 10 retains its four-lot reservation, has zero Position
lots and has published no Gateway claim. Release the worker and require
partition 10 to complete without changing partition 7's Risk/OMS or route
evidence.

Stop both owners and recover each partition from its own durable paths. Recovery
must preserve exact Risk/OMS/Position values, both route plans must remain
Unknown, and neither Gateway queue may receive a second claim. The fixture must
also prove each partition's GRC2 source identity and route paths are distinct.

## Boundaries

- Offline and simulated only; no venue connection, order, funds command or
  venue-acknowledgement claim.
- Do not change journal formats, durability semantics, owner APIs or production
  behavior to make the fixture pass.
- Preserve existing GRO2/GRC2 compatibility and Unknown no-auto-retry rules.
- Record raw per-owner timestamps, thread identity, partition-specific durable
  identities, Gateway handoff counts and recovered economic values.
- A failure or unavailable recovery in either partition fails the test; the
  other partition's success cannot mask it.

## Acceptance

The focused test passes repeatedly in Debug and Release. Full local Debug and
Release CTest pass. The exact tested source commit is recorded separately from
the earlier Runtime-only concurrency measurement. Exact-head Linux/macOS
Debug/Release CI is required before the Draft PR is considered validated.
