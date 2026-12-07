# GRO2 append cost baseline (Issue #4)

This is an offline baseline, not a throughput target or permission to weaken
the full-prefix integrity check introduced by #251. The manual executable
`gtrader_gro2_prefix_cost` creates and removes only its own temporary WAL.
It appends distinct Ready records, then one Unknown, with the normal fsync
and verification path. Run `gtrader_gro2_prefix_cost <ready-count>` in a
quiet environment. It reports Ready latency percentiles in nanoseconds,
Unknown latency, frame size, and final file size. It fails if an append does
not return `Appended`. It is deliberately not a timed CTest gate.

Percentiles use the nearest-rank definition: after sorting `n` samples,
P`p` selects the one-based rank `ceil(p*n)` (zero-based index
`ceil(p*n)-1`). The initial single-run tables below predate this correction
and used a floor-index interpolation shortcut, so their P99/P99.9 values
must not be compared directly with nearest-rank reports. The probe now parses
counts strictly and removes its private temporary directory on normal and
exception exits.

After this correction, the existing Debug binary was rebuilt from this
worktree and run once at 1, 100, 500 and 1000 Ready records. The latter three
reported nearest-rank P99/P99.9 of 3.341/3.408 ms, 15.749/16.061 ms and
31.452/32.553 ms, respectively; the 1000-record maximum was 32.612 ms.
These single diagnostic runs are not a replacement for the earlier tables,
which used different binaries and host load, and do not establish a trend.
Five malformed count forms (leading whitespace, leading plus, trailing
character, zero and out-of-range) were rejected with usage status. No private
probe directory remained after normal runs.

### Current Release multi-history sample

On 2026-12-08, the corrected source at `c79a3cab58526fb5be454bc2d3d96d8413795f0d`
was reconfigured and rebuilt in Release in `/tmp/gro2-prefix-cost-current-release`
from the extant `gro2-percentiles-review-20261207` worktree. One serial process
was run at each size in a quiet local session; there was no concurrent probe.
These are single runs at each history length, not a stable benchmark or SLO.

| Ready count | P50 ms | P99 ms | P99.9 ms | Max ms | final Unknown ms | final file bytes |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 2,000 | 9.817 | 19.494 | 20.121 | 20.263 | 19.726 | 808,404 |
| 5,000 | 24.598 | 48.577 | 50.280 | 51.560 | 48.897 | 2,020,404 |
| 10,000 | 49.903 | 97.938 | 105.206 | 202.820 | 97.883 | 4,040,404 |

Command for each row: `/tmp/gro2-prefix-cost-current-release/gtrader_gro2_prefix_cost <count>`.
The first 10,000-record run took about 8 minutes 11 seconds wall time. The same Release binary was then run a second time at 10,000 records, serially and without a concurrent probe. It completed in 8 minutes 14.98 seconds (450.50 s user, 42.55 s system) and reported P50/P99/P99.9 of 49.200/97.812/106.213 ms, maximum 219.225 ms, final Unknown 99.463 ms, and 4,040,404 file bytes. The two summaries are shown separately; the executable does not export individual observations, so their distributions are not combined.

| 10,000-record run | P50 ms | P99 ms | P99.9 ms | Max ms | final Unknown ms | final file bytes |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 49.903 | 97.938 | 105.206 | 202.820 | 97.883 | 4,040,404 |
| 2 | 49.200 | 97.812 | 106.213 | 219.225 | 99.463 | 4,040,404 |

Both runs used AppleClang 21.0.0.21000101, macOS 26.7.3 on Apple M2 (8 GB), Release, `/tmp`, one serial process. They provide two independent runs, each with 10,000 Ready latency observations, but do not constitute a long-duration stability result or SLO.
The probe still does not expose read-byte/frame counts, fsync duration/count,
queue wait, worker verification time, or owner compute separately. Its latency
includes the normal `healthy()` scans, duplicate checks, write/fsync and
post-write full-prefix verification; no network is present. The increasing
latencies are consistent with the source-level full-prefix work, but this
sample does not isolate which operation dominates. Keep the integrity contract
unchanged while measuring those components separately.

## Initial local sample

AppleClang 21.0.0.21000101, macOS, Debug, temporary filesystem under
`/tmp`, one process, sequential runs. Command sequence:

```
cmake -S . -B /tmp/gtrader-gro2-cost-debug -DCMAKE_BUILD_TYPE=Debug -DBUILD_TESTING=ON
cmake --build /tmp/gtrader-gro2-cost-debug -j 8
/tmp/gtrader-gro2-cost-debug/gtrader_gro2_prefix_cost 100
/tmp/gtrader-gro2-cost-debug/gtrader_gro2_prefix_cost 500
/tmp/gtrader-gro2-cost-debug/gtrader_gro2_prefix_cost 1000
```

| Ready count | P50 ms | legacy P99 ms | legacy P99.9 ms | Max ms | final Unknown ms |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 100 | 1.809 | 3.441 | 3.441 | 3.734 | 4.216 |
| 500 | 8.382 | 16.697 | 17.736 | 17.907 | 16.700 |
| 1000 | 16.601 | 34.089 | 136.575 | 199.270 | 33.059 |

Each Ready append includes `healthy()` scans, duplicate field checks,
write/fsync, and post-write `bytes_match()`. This measurement cannot isolate
prefix scan cost, disk read bytes, worker queue wait, or owner compute; no
network is present. At 1000 records, the final WAL contains 1001 frames of
404 bytes, or 404404 bytes. The rising P50 is consistent with the source-level
linear per-append work, but these single runs do not establish a stable SLO.
Retain the old-prefix corruption and recovery tests while evaluating any
bounded scheme. No reliability mechanism or ACK behavior changed here.

Release on the same host, after serial CTest completed, using the same three
counts and command path `/tmp/gtrader-gro2-cost-release/gtrader_gro2_prefix_cost`:

| Ready count | P50 ms | legacy P99 ms | legacy P99.9 ms | Max ms | final Unknown ms |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 100 | 0.595 | 1.624 | 1.624 | 1.906 | 1.237 |
| 500 | 2.561 | 5.215 | 5.746 | 6.536 | 4.971 |
| 1000 | 5.072 | 10.030 | 10.685 | 11.046 | 9.885 |

Both local full builds succeeded. Serial `ctest --test-dir
/tmp/gtrader-gro2-cost-debug --output-on-failure -j 1` and the same command
with `release` in place of `debug` passed 196/196 in each configuration.
This does not measure Linux or isolate fsync,
read bytes, owner latency, or queueing. The next measurement slice should
separate those costs before changing the validation algorithm.
