# GRC2 offline phase latency sample, 2026-11-29

This is a reproducible **simulation fixture** measurement for Issue #73. It
does not measure a production venue, an authenticated feed, or a steady-state
order service. The fixture launches a fresh process for each sample, creates
temporary journals, exercises recovery, and removes its temporary files.

## Method and artifacts

- Base main before this change: `d8a1fb185ce4dc92b8da54059da59ddeaaa96cf4`.
- Build: `cmake -S . -B /tmp/gtrader-grc2-source-claim-debug
  -DCMAKE_BUILD_TYPE=Debug` and `cmake -S . -B
  /tmp/gtrader-grc2-source-claim-release -DCMAKE_BUILD_TYPE=Release`, then
  `cmake --build <matching-build-dir> --parallel 2` for each.
- Baseline local full CTest: Debug 68/68, Release 68/68.
- Each configuration: 16 untimed warmups, then 1,024 successful measured
  process runs in one serial batch. A failed, malformed or timed-out child
  aborts the report. No benchmark run is silently dropped.
- Sampler: `python3 tools/benchmark_grc2_offline.py --binary
  /tmp/gtrader-grc2-source-claim-release/gtrader_grc2_route_outbox_v1_test
  --warmup 16 --runs 1024 --output <new-report.json>`; the Debug batch used
  the corresponding Debug binary. `GTRADER_GRC2_LATENCY_REPORT=1` enables
  the fixture's six-phase line.
- Raw values, binary SHA-256, host metadata, load and child CPU time:
  [Debug](data/grc2-offline-debug-1024-20261129.json),
  [Release](data/grc2-offline-release-1024-20261129.json).
- Percentiles are nearest-rank order statistics, with `ceil(q × 1024)` as the
  one-based rank. P99.9 is the 1,023rd ordered sample, so one additional
  high-tail observation can change it substantially. No confidence interval
  or production SLO is claimed.

The durations use `std::chrono::steady_clock` inside the fixture. The
`projection` window applies one classified non-economic ingress result to the
in-memory projection. `grc2_submit` times the owner-thread asynchronous
GRC2 request submission; `grc2_completion` times applying its durable ACK to
the in-memory Risk/OMS state. `submit` times a later route Ready request
enqueue. `ready` includes background durable processing through the Ready
completion. `gateway` includes a later durable Claim and the simulated
Gateway response. These windows occur at different points in the fixture,
including a recovery between the first and later commands; their numbers
must not be added into one transaction latency. The timed owner windows
include the fixture's trace-scope construction cost, with trace output off.

## Observations

All phase durations below are **microseconds**. Each cell is P50 / P99 /
P99.9 from the 1,024 raw nanosecond values.

| Phase | Debug | Release |
| --- | ---: | ---: |
| In-memory classified projection | 1.375 / 3.291 / 12.750 | 0.833 / 2.083 / 3.542 |
| Asynchronous GRC2 submit | 23.833 / 57.292 / 60.667 | 6.708 / 12.792 / 26.083 |
| In-memory GRC2 completion apply | 62.292 / 151.792 / 155.708 | 18.291 / 30.000 / 34.958 |
| Route Ready enqueue | 0.375 / 0.834 / 1.583 | 0.125 / 0.541 / 3.791 |
| Ready through durable completion | 765.041 / 978.167 / 1,698.584 | 363.708 / 436.042 / 493.750 |
| Claim through simulated Gateway response | 3,021.125 / 3,524.750 / 4,261.250 | 1,378.000 / 1,974.125 / 3,745.250 |

The **whole fixture** completed 1,024 process runs in 75.970 seconds
(13.479 fixture runs/s) for Debug and 43.715 seconds (23.425 fixture
runs/s) for Release. This is process-and-test throughput, including setup,
WAL activity, checks, recovery and cleanup; it is **not order throughput**.
Child CPU user/system time was 96.848/55.361 seconds for Debug and
37.630/44.883 seconds for Release. Summed CPU time can exceed wall time
because the fixture has multiple threads.

The host was an Apple M2 (`arm64`, Darwin 25.6.0), with 8 physical and 8
logical CPU cores. It was not CPU-pinned; affinity and NUMA topology were
unavailable through this macOS sampler. System one-minute load average
moved from 4.356 to 3.944 during Debug, and 2.872 to 3.606 during Release.
The batches were sequential but not isolated from other desktop work, so
their difference is not a controlled compiler-mode comparison.

Fixture capacities in the sampled source: partition storage request 2,
completion 1, recovery 4; Gateway claim queue 1 and response queue 1. The
main simulated route uses one tenant, partition, producer and Gateway
session. These are small correctness-fixture capacities, not a load sweep.

## Remaining Issue #73 performance acceptance

This provides one macOS offline batch per build type and exact raw samples.
It does not establish sustained in-process business throughput, CPU use by
thread/core under variable offered load, Linux or NUMA-sensitive latency,
cross-host Fencing, a complete end-to-end intent-to-send distribution, or
production Gateway/venue behavior. A **Gateway-only simulated round-trip**
distribution is still missing: the `gateway` field starts before durable
Claim submission and therefore includes storage work and handoff latency.
The full call-graph storage I/O proof
also remains open; the separate Linux thread-level syscall trace covers
only six named simulated owner windows.
