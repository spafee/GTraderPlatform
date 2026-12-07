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
The first pass used one run per history length; each size was then run once more. These paired runs are diagnostic samples, not a stable benchmark or SLO.

| Ready count | Run | P50 ms | P99 ms | P99.9 ms | Max ms | final Unknown ms | final file bytes |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 2,000 | 1 | 9.817 | 19.494 | 20.121 | 20.263 | 19.726 | 808,404 |
| 2,000 | 2 | 10.076 | 19.453 | 19.827 | 20.074 | 20.203 | 808,404 |
| 5,000 | 1 | 24.598 | 48.577 | 50.280 | 51.560 | 48.897 | 2,020,404 |
| 5,000 | 2 | 26.473 | 48.638 | 50.810 | 56.418 | 48.552 | 2,020,404 |
| 10,000 | 1 | 49.903 | 97.938 | 105.206 | 202.820 | 97.883 | 4,040,404 |
| 10,000 | 2 | 49.200 | 97.812 | 106.213 | 219.225 | 99.463 | 4,040,404 |

Command for each row: `/tmp/gro2-prefix-cost-current-release/gtrader_gro2_prefix_cost <count>`. Run 1 at each history length was measured serially in one process. The same binary was then repeated once each at 2,000, 5,000, and 10,000 records, also serially and with no concurrent probe. The repeat runs took 19.86 seconds, 2 minutes 6.02 seconds, and 8 minutes 14.98 seconds respectively. The 5,000 run used 114.60 s user and 11.09 s system CPU time; the 10,000 run used 450.50 s user and 42.55 s system. The executable reports percentiles but does not export individual observations, so each run is kept separate rather than combining distributions.

Second-run console summaries:

```text
2,000: unknown_ns=20202916 ready_count=2000 frame_bytes=404 file_bytes=808404 ready_p50_ns=10075500 ready_p99_ns=19453209 ready_p999_ns=19826500 ready_max_ns=20074083
5,000: unknown_ns=48552208 ready_count=5000 frame_bytes=404 file_bytes=2020404 ready_p50_ns=26473417 ready_p99_ns=48638125 ready_p999_ns=50809791 ready_max_ns=56417542
10,000: unknown_ns=99462792 ready_count=10000 frame_bytes=404 file_bytes=4040404 ready_p50_ns=49199791 ready_p99_ns=97811708 ready_p999_ns=106212667 ready_max_ns=219225167
```

All six runs used AppleClang 21.0.0.21000101, macOS 26.7.3 on Apple M2 (8 GB), Release, `/tmp`, one serial process. Each row has 2,000, 5,000, or 10,000 Ready latency observations. Two runs per size do not constitute a long-duration stability result or SLO.
At the time of these pre-instrumentation samples, the probe did not expose
read-byte/frame counts, fsync duration/count, queue wait, worker verification
time, or owner compute separately. The later runtime read counters below now
measure logical `pread` volume. The samples' latency includes the normal
`healthy()` scans, duplicate checks, write/fsync and post-write full-prefix
verification; no network is present. The increasing latencies are consistent
with the source-level full-prefix work, but the pre-instrumentation sample does
not isolate which operation dominates. Keep the integrity contract unchanged
while measuring the other components separately.

### Source-derived logical prefix-read baseline

The current successful append path can be counted from
`applications/ems/src/gro2_wal_v1.cpp`; these are source-derived logical frame
reads, not measured physical storage I/O. For either `append_ready` or the
final `append_unknown`, the path checks `healthy()` before validation, checks
it again in `append_frame`, then calls `bytes_match` after write and fsync.
Those checks read the existing prefix once each; the post-write check also
reads the newly appended frame. With `n` frames already present, one successful
append therefore validates `3n + 1` frames. For `N` Ready appends followed by
one Unknown append, the cumulative count is
`sum(3n + 1, n=0..N-1) + (3N + 1) = 1.5N^2 + 2.5N + 1` frames.

At the current 404-byte frame size, that yields:

| Ready records | Source-derived frames read | Logical bytes passed to `read_at` |
| ---: | ---: | ---: |
| 2,000 | 6,005,001 | 2,426,020,404 (2.43 GB) |
| 5,000 | 37,512,501 | 15,155,050,404 (15.16 GB) |
| 10,000 | 150,025,001 | 60,610,100,404 (60.61 GB) |

The byte column counts the requested frame payload across repeated prefix
verification. It does not mean bytes reached the storage device: the operating
system may serve reads from cache. It also does not count metadata operations,
fsync writes, partial-read retries, or startup recovery. At the time this
source-derived model was recorded, instrumented read counters were still
needed. The runtime counters below now verify the successful probe's actual
call and byte totals. Separate fsync, worker, queue, and owner timings remain
unmeasured. This model does not justify reducing the integrity checks.

### Runtime logical read counters

The GRO2 WAL now exposes per-instance diagnostic counters at the `pread` call
site: calls, successfully returned bytes, and complete frames. Startup recovery
and later integrity scans use the same counters. The manual probe reports these
totals after its Ready sequence and final Unknown append. They measure bytes
returned to the process, not physical device traffic or cache misses; metadata,
fsync and queue/worker/owner timing remain outside this instrumentation.

Debug build command:

```text
cmake -S . -B /tmp/gro2-read-stats-debug -DCMAKE_BUILD_TYPE=Debug -DBUILD_TESTING=ON
cmake --build /tmp/gro2-read-stats-debug --target gtrader_gro2_wal_v1_test gtrader_gro2_prefix_cost -j 8
ctest --test-dir /tmp/gro2-read-stats-debug -R '^gro2_wal_v1$' --output-on-failure
/tmp/gro2-read-stats-debug/gtrader_gro2_prefix_cost 1000
```

On AppleClang 21.0.0.21000101, macOS 26.7.3, Apple M2, Debug, the focused WAL
test passed. The 1000 Ready plus one Unknown probe reported:

```text
unknown_ns=33411875
pread_calls=1502501 bytes_read=607010404 complete_frames_read=1502501
ready_count=1000 frame_bytes=404 file_bytes=404404 ready_p50_ns=16193375 ready_p99_ns=33243041 ready_p999_ns=50835708 ready_max_ns=171941125
```

The observed complete-frame and byte totals equal the source-derived formula
`1.5N^2 + 2.5N + 1` at `N=1000`; every frame was returned by one `pread` in
this run. This confirms logical read volume for this probe path, not physical
storage I/O or broader lifecycle/performance acceptance. The counters are
diagnostic state and do not affect WAL decisions or integrity checks.

The same Release configuration was independently built in
`/tmp/gro2-read-stats-release`; `gro2_wal_v1` passed and the 1000 Ready plus one
Unknown probe again reported `pread_calls=1502501`,
`bytes_read=607010404`, and `complete_frames_read=1502501`. Its latency summary
was P50 4.901 ms, P99 9.744 ms, P99.9 10.715 ms, max 17.240 ms, and final
Unknown 9.719 ms. These are single-run diagnostic values with instrumentation
enabled and are not directly comparable as an uninstrumented performance
baseline.

### Runtime counter history sweep

On 2026-12-08, the same Release binary was run serially at 2,000, 5,000, and
10,000 Ready records. No other probe was run concurrently. The 10,000-record
sample took about eight minutes on this host. All sizes reported the exact
source-derived cumulative read volume:

| Ready count | `pread` calls | Bytes returned | Complete frames | Ready P50 ms | Ready P99 ms | Ready P99.9 ms | Ready max ms | Final Unknown ms |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 2,000 | 6,005,001 | 2,426,020,404 | 6,005,001 | 9.968 | 19.519 | 20.503 | 35.314 | 19.526 |
| 5,000 | 37,512,501 | 15,155,050,404 | 37,512,501 | 24.617 | 48.608 | 50.711 | 51.417 | 48.892 |
| 10,000 | 150,025,001 | 60,610,100,404 | 150,025,001 | 49.376 | 97.684 | 100.255 | 219.133 | 97.624 |

The larger histories confirm the runtime counters and make the increasing
logical read payload observable at the probe boundary. Each size is one run;
the reported percentiles are per-append latency distributions for that run.
They do not isolate pread, fsync, or CPU verification cost and are not an SLO,
long-duration stability result, physical-device I/O measurement, or proof of
worker/queue/owner behavior. The counters are enabled, so these latency numbers
should not be compared directly with earlier uninstrumented samples.

### WAL file sync callback timing

The probe now times the injected per-record sync callback separately from
Ready/Unknown append latency. For the current probe path, each Ready append and
the final Unknown append call it once. It does not include the constructor's
parent-directory `fsync` when a new WAL is created, because that operation uses
the separate `sync_parent` path. The counters and timer add small measurement
overhead; these numbers are diagnostic and are not compared with the earlier
uninstrumented baseline.

The `gro2_wal_v1` test verifies one callback invocation for a Ready append and
one additional invocation for the final Unknown append. Focused CTest passed in
both Debug and Release. At 1,000 Ready records plus one Unknown append, the
probe reported:

| Build | callback calls | total ms | P50 us | P99 us | P99.9 us | max us |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Debug | 1,001 | 33.696 | 32.041 | 63.833 | 99.000 | 104.334 |
| Release | 1,001 | 26.229 | 24.833 | 50.708 | 84.875 | 86.291 |

Both configurations also reported the same logical read volume as the prior
1,000-record probe: 1,502,501 complete frames and 607,010,404 returned bytes.
This separates the record-sync callback's elapsed time from the full append
path. It does not isolate CPU spent in duplicate checks or `bytes_match`, and it
does not measure worker verification, queue wait, owner compute, or network.

The instrumented Release binary was also run once at 5,000 Ready records plus
one Unknown append. It completed serially in 123.04 seconds (112.37 s user,
10.43 s system) and reported:

```text
unknown_ns=48767250
pread_calls=37512501 bytes_read=15155050404 complete_frames_read=37512501
wal_sync_calls=5001 wal_sync_total_ns=195570332 wal_sync_p50_ns=36417 wal_sync_p99_ns=82833 wal_sync_p999_ns=113667 wal_sync_max_ns=612042
ready_count=5000 frame_bytes=404 file_bytes=2020404 ready_p50_ns=24607584 ready_p99_ns=48674416 ready_p999_ns=50553083 ready_max_ns=51569167
```

The logical read totals match the source-derived formula. The 5,001 sync calls
cover each Ready append and the final Unknown append; parent-directory sync is
excluded. This is one instrumented local sample and should not be compared
directly with the earlier uninstrumented measurements or treated as an SLO.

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
