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
