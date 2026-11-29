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
100 measured runs and 5 warmups per phase. Each run executes 1,000 successful
publishes and owner takes/applies in one process after the durable fixture
setup. The before binary uses product code from detached commit `4ab02d0`;
the after binary uses product code from `923b043`. The same test-only batch
measurement source was overlaid onto the baseline checkout. Each report
records its actual measured fixture binary SHA-256 and base source revision.
Raw samples, host metadata and invocation are in
[`data/2026-11-29-spsc-bridge-before-batch-debug.json`](data/2026-11-29-spsc-bridge-before-batch-debug.json)
and
[`data/2026-11-29-spsc-bridge-after-batch-debug.json`](data/2026-11-29-spsc-bridge-after-batch-debug.json).

| Code | Publish P50/P99/P99.9 | Owner take/apply P50/P99/P99.9 | Batch throughput P50 | Owner allocations |
| --- | ---: | ---: | ---: | ---: |
| Original bridge | 0.336/5.055/5.329 µs | 1.271/5.067/5.789 µs | 0.559 million ops/s | 0 |
| Shared SPSC bridge | 0.148/0.242/0.284 µs | 0.659/0.851/1.038 µs | 1.354 million ops/s | 0 |

These are single-host Debug fixture samples, not production latency or a
throughput/SLO claim. The batch throughput excludes durable setup and counts
completed owner takes; the separate process-run rate in raw JSON includes
setup and is not queue throughput. Scheduling and cache state may account
for some of the observed difference, so the numbers do not establish a
general speedup. The migrated owner
window contains no Journal call, but this slice does not prove zero storage
I/O across the complete Risk/OMS/EMS/Ingress trading path.

The pre-EMS GRC1 sample is in
[`data/2026-11-29-spsc-grc1-before-claim-debug.json`](data/2026-11-29-spsc-grc1-before-claim-debug.json).
It measures a recovered durable claim followed by the caller's remaining
poll until a simulated Gateway response. The Gateway may have processed
the claim before the poll starts; `gateway_ns` is **not** Gateway-side
latency. This sample is not a valid baseline for Gateway-thread migration
performance. A Gateway-thread interval must be captured before Task 3's
EMS transport change.
