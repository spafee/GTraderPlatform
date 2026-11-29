# Execution Projection SPSC migration: offline evidence

Scope: `BoundedSpscQueueV1<ResolvedIngressEventV1>` replaces only the
`OwnedIngressBridgeV1` slot and head/tail transport. The resolver's provenance,
owner thread, capacity 2–65536, bridge statuses and projection authority stay
in the domain wrapper. This is one business domain, not cross-domain reuse.

## Behavior and local verification

- On the original wrapper, `owned_ingress_bridge_v1` and
  `grc2_causal_flow_v1` CTest passed 2/2 before the transport change.
- On the migrated wrapper, those tests plus `bounded_spsc_queue_v1` passed
  3/3. The bridge fixture asserts full → owner take → producer retry and
  sequence 1, 2, 3 order; it rejects wrong resolver/thread provenance,
  checks zero owner allocation during take/apply, and joins its producer
  before destruction.
- Fresh local macOS Debug full CMake build and CTest passed 71/71 on the
  migrated tree. The synthetic SPSC trace parser passed 3/3.
- The standalone queue's two-thread stress test passed under local macOS
  ThreadSanitizer 1/1. This does not cover the full application.
- The existing GRC2 six-window trace and parser were left unchanged.
  `bridge_take_apply` has a separate Linux per-thread trace with a deliberate
  `/dev/null` open as a positive control. Synthetic parser tests passed 3/3
  locally; macOS cannot run this Linux `strace` gate. The actual Linux gate
  must pass at the PR's exact code HEAD before integration.

## Comparable local Debug samples

AppleClang 21.0.0.21000101, macOS, `CMAKE_BUILD_TYPE=Debug`, capacity 2,
100 measured runs and 5 warmups per phase. The same real bridge fixture
records one resolved publish plus one owner take/apply each run. Raw samples,
host metadata and invocation are in
[`data/2026-11-29-spsc-bridge-before-debug.json`](data/2026-11-29-spsc-bridge-before-debug.json)
and
[`data/2026-11-29-spsc-bridge-after-debug.json`](data/2026-11-29-spsc-bridge-after-debug.json).

| Phase | P50 | P99 | P99.9 | Owner allocations |
| --- | ---: | ---: | ---: | ---: |
| Original bridge | 4.417 µs | 6.959 µs | 6.959 µs | 0 |
| Shared SPSC bridge | 1.917 µs | 5.250 µs | 5.584 µs | 0 |

These are single-host Debug fixture samples, not production latency or a
throughput/SLO claim. Each fixture also constructs and verifies offline
durable state outside the measured interval; the run-level throughput in raw
JSON includes that setup and is not queue throughput. Scheduling and cache
state may account for some of the observed difference. The migrated owner
window contains no Journal call, but this slice does not prove zero storage
I/O across the complete Risk/OMS/EMS/Ingress trading path.
