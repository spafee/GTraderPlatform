# EMS Gateway claim SPSC migration — local evidence

## Scope

The second queue consumer is `GatewayClaimQueueV1`, used by the simulated
Gateway thread. Its volatile slot, head and tail transport was replaced by
`BoundedSpscQueueV1<RoutePlanV1>`. EMS retains its durable Unknown-before-
publish ordering, consumer-active/session checks, one in-flight reservation
bit and close/drain protocol. The Gateway response still means only a
simulated handoff observation, not a venue ACK.

The migration branch started from main merge `5ed9190f2d58ecb44568e5a384d45fce1f69a667`
after post-merge four-matrix CI passed. The original wrapper passed the four
targeted EMS/GRC1/GRC2/Gateway characterization tests 4/4, including a new
assertion that a reserved claim is absent from `pending()` before Unknown
sync. The migrated wrapper passed the same four tests 4/4.

After merging the verified PR #99 main tree, fresh local macOS Debug and
Release full CMake builds and CTest each passed 72/72.

## Measured fixture

Both measurements used the same recovered GRC1 claim fixture at capacity 1,
AppleClang Debug, five warmups and 100 measured runs. The optional hook
records the successful `claims_.try_pop()` interval on the Gateway thread.
This metric is separate from the existing caller-side remaining response
poll and from the durable `claim_recovered()` interval. The raw reports include
all samples, host metadata, fixture binary digests and source-phase labels.

| Successful Gateway claim interval | Original wrapper | Shared SPSC wrapper |
| --- | ---: | ---: |
| p50 | 375 ns | 375 ns |
| p99 | 2,375 ns | 8,083 ns |
| p99.9 | 2,625 ns | 8,708 ns |

The p99/p99.9 samples regressed in this local Debug run; the data do not
establish a throughput or latency improvement. Process scheduling, fixture
setup and host load affect the one-claim distribution. The prior caller-side
poll sample is not a Gateway-thread baseline. Raw reports:
`data/2026-11-29-spsc-grc1-before-gateway-thread-debug.json` and
`data/2026-11-29-spsc-grc1-after-gateway-thread-debug.json`.

## Remaining gates

The Linux Gateway-thread storage syscall trace and exact-head four-matrix CI
remain external gates before integration. This
simulation does not establish full Risk/OMS/EMS/Ingress zero-I/O or a
production Gateway transport migration. Issue #73 remains open.
