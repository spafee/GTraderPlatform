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
production Gateway/venue behavior. The original six-phase `gateway` field
starts before durable Claim submission and includes storage work and
handoff latency; the follow-up below measures a separate Gateway response
window after durable Claim completion.
The full call-graph storage I/O proof
also remains open; the separate Linux thread-level syscall trace covers
only six named simulated owner windows.

## Follow-up: isolated simulated Gateway response window

The follow-up fixture measures a seventh phase, `gateway_only`, separately
from the existing `gateway` phase. It pauses the simulated Gateway before
it pops a claim, waits for the storage owner's durable `RouteClaimed`
completion, then starts a steady-clock timer immediately before releasing
the pause. It stops after the owner polls the simulated Gateway response.
The claim was already durable when this timer started; the interval includes
thread scheduling, queue consumption, response publication and polling, but
does not include the Claim journal write or fsync. The broader `gateway`
phase still starts before Claim submission and ends at the same response.
Neither phase is a venue ACK or a network round trip.
Before releasing the Gateway, the fixture asserts that exactly one Claim is
pending and that no response is available. A controlled change removing the
pause hook caused this assertion to fail; restoring the hook passed. The
sampler rejects a zero, negative or out-of-range Gateway-only interval.

The parser and report schema are versioned to
`gtrader-grc2-offline-benchmark-v2`; v1 raw reports above retain their
original six-field meaning. The new [Debug](data/grc2-gateway-debug-1024-20261129.json)
and [Release](data/grc2-gateway-release-1024-20261129.json) reports each
contain 16 warmups and 1,024 successful measured fresh-process runs, all
raw nanosecond samples, binary SHA-256, child CPU time, load and host
metadata. All 1,024 samples in each report have
`0 < gateway_only <= gateway`. The same nearest-rank definition applies.

| Phase (microseconds) | Debug P50 / P99 / P99.9 | Release P50 / P99 / P99.9 |
| --- | ---: | ---: |
| Claim submission through simulated response (`gateway`) | 3,047.125 / 8,083.750 / 23,790.333 | 1,395.750 / 6,132.042 / 22,418.292 |
| Durable Claim completed, Gateway released through response (`gateway_only`) | 0.708 / 137.792 / 5,519.958 | 0.458 / 79.166 / 955.250 |

The Debug batch took 87.540 seconds (11.697 fixture runs/s); Release took
52.522 seconds (19.496 fixture runs/s). Both ran on the same arm64 macOS
25.6.0 host with eight logical cores, without CPU pinning; the raw reports
do not record the machine model. The one-minute load averages
were high: Debug 13.56→9.64 and Release 9.02→8.55. These are observed
offline samples under different desktop load, not a controlled Debug/Release
comparison or an order-throughput measure. Linux and production Gateway
latency remain unmeasured.

The follow-up branch's macOS Debug and Release full builds and CTest each
passed 68/68; its real-fixture Python sampler contract tests passed 6/6 in
each configuration. Exact-head CI, independent review and merge evidence
are tracked in the follow-up PR, separate from these local measurements.
