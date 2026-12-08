# GRO2 fixed-history sweep with read metrics

## Setup

- Source revision: local Issue #4 joint-candidate changes on top of
  `5d8131180340ff7e945f15e108b5ed350ce5462a`; this evidence is captured before
  committing the benchmark instrumentation.
- Platform: macOS 26.7.3, Mac14,7 / Apple M2, 8 logical CPUs; Apple clang 21.0.0.
- Build: Release, `/tmp/gtrader-issue4-gro2-release-20261208`.
- Binary SHA-256:
  `cf3defb73c6c9aac076f5d979b75adf4f3260b5f487742bb4423f16dc0dd62f3`.
- Each tier seeds alternating Ready/Unknown frames, reopens the WAL, performs
  100 full-prefix health scans, 100 Ready appends, and 100 Unknown appends.
  Append timing includes full-prefix integrity validation and the durable append
  path. `pread` totals are actual successful read calls/bytes reported by the
  instrumented GRO2 read path, including reads performed during those phases.
- The benchmark counter is in-process accounting; it does not identify storage
  device traffic, cache misses, filesystem amplification, worker, queue, owner,
  or network attribution. Enabling counters adds a small amount of timing
  overhead, so these timings are diagnostic and should only be compared with
  the same instrumented build/configuration.

## Results

| Seed pairs | Seed frames | File bytes | Fixed scan P50 / P99 | Fixed scan pread calls / bytes (100 scans) | Ready append P50 / P99 | Ready append pread calls / bytes (100 appends) | Ready fsync P50 | Unknown append P50 / P99 | Unknown append pread calls / bytes (100 appends) | Unknown fsync P50 |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1,000 | 2,000 | 808,000 | 0.051 / 0.155 ms | 3,200 / 80.8 MB | 0.137 / 0.169 ms | 6,602 / 165.64 MB | 0.021 ms | 0.142 / 0.162 ms | 6,920 / 173.72 MB | 0.022 ms |
| 10,000 | 20,000 | 8,080,000 | 0.542 / 1.173 ms | 31,300 / 808 MB | 1.125 / 1.368 ms | 62,840 / 1.62004 GB | 0.037 ms | 1.135 / 1.369 ms | 63,178 / 1.62812 GB | 0.036 ms |
| 100,000 | 200,000 | 80,800,000 | 8.434 / 13.564 ms | 312,500 / 8.08 GB | 17.060 / 19.641 ms | 625,368 / 16.16404 GB | 0.059 ms | 17.102 / 18.239 ms | 625,656 / 16.17212 GB | 0.060 ms |

P99/P99.9 values are nearest-rank estimates over 100 samples. The raw output
also records P99.9 and maximum for every phase. Reopen took 4.77 / 47.54 /
509.91 ms at the three tiers. Fsync P99 values are available in the raw output.

Raw command output: `2026-12-08-gro2-prefix-cost-instrumented-sweep.txt`.

## Interpretation and limits

The fixed-history fixture shows that each append rereads an increasing prefix;
at 100,000 pairs, each 100-append phase accounts for about 16.16 GB of returned
pread bytes. This is process-level read accounting, not physical disk I/O. The
sample does not cover a 7x24-hour run, production worker/queue/owner attribution,
network cost, or multiple independently provisioned hosts. No GRO2 integrity
check was bypassed or changed.

The first Debug `ctest -j4` run failed two timing-sensitive tests while several
long baseline tests ran concurrently. Both failed cases passed individually and
the complete Debug suite passed serially (211/211, 161.37 seconds). This is
consistent with resource contention but does not prove the cause. Release
`ctest -j4` also passed 211/211 (80.83 seconds).
