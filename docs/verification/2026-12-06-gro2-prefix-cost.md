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

## Fixed histories and exact batch comparison

`gtrader_gro2_prefix_cost --fixed <seed-pairs> <sample-count>` seeds a
temporary file with one Ready and one Unknown per plan and syncs the file
before measuring. The fixed sample first times a read-only validation of
the same prefix. Each subsequent sample appends one new Ready and its
Unknown with the native `fsync` call. Timing the sync callback gives a
separate component of each append duration. Recovery time is reported
once and stays outside the timing samples.

The same benchmark source was built against the original and batched WAL
sources on an Apple M2 using AppleClang 21, C++20, `-O3 -DNDEBUG` and
temporary files under `/tmp`. Each case used 21 observations. The table
shows a paired run with the batched binary followed by the original at
each size. Another run in the opposite order showed the same direction.
The warm-file measurements include normal worker-side append operations.

| Seed frames | Validation P50 ms, original → batch | Ready append P50 ms | Unknown append P50 ms | Ready fsync P50 ms | Unknown fsync P50 ms |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 1,000 | 4.495 → 0.032 | 15.938 → 0.141 | 15.396 → 0.134 | 0.072 → 0.026 | 0.064 → 0.026 |
| 10,000 | 36.305 → 0.273 | 109.845 → 0.953 | 109.269 → 0.826 | 0.041 → 0.030 | 0.043 → 0.029 |
| 32,000 | 119.097 → 1.290 | 335.881 → 4.369 | 331.773 → 3.462 | 0.068 → 0.040 | 0.088 → 0.040 |

Example runs use seed-pair counts 500, 5000 and 16000 with sample count
21. With this sample size, nearest-rank P99 and P99.9 both select the
maximum observation, so the table focuses on the median.

A separate local probe wrapped only the WAL translation unit's calls to
`pread`, forwarding each call to the native syscall and counting
successful bytes and calls. The counter was reset after recovery and read
after one successful `healthy()` validation.

| Seed frames | Bytes returned by the OS, both variants | Read calls, original → batch |
| ---: | ---: | ---: |
| 1,000 | 404,000 | 1,000 → 16 |
| 10,000 | 4,040,000 | 10,000 → 157 |
| 32,000 | 12,928,000 | 32,000 → 500 |

Every pass still reads the complete prefix. Physical device reads, queue
latency and owner compute live at other measurement boundaries. The
Linux owner/worker trace and the route and crash-recovery fixtures cover
those correctness boundaries. Timing has no CTest pass/fail threshold.
The [design record](../superpowers/specs/2026-12-06-gro2-exact-prefix-batches-design.md)
describes the file observation boundary.

## Recovery at 100,000 frames

A further 21-sample Release run read all 40,400,000 bytes at 100,000
frames. The batch change reduced native read calls from 100,000 to 1,563
per fixed-prefix validation. Ready append P50 fell from 1,082 ms to
16.5 ms. Reopening the batched WAL still took about 29 s in that run.

A native sampling profile pointed to the per-record scan of prior Ready
records for a duplicate Risk token. The follow-up stores one token per
Ready in a sorted vector. Recovery validates every frame and then sorts
and checks duplicate tokens before it declares the WAL usable. Append
uses binary search to check a token before writing, then inserts only
after the verified durable append. Unknown keeps the associated token
in the index. The WAL format, fsync boundaries and exact-byte comparisons
retain their existing behavior.

Using the same 100,000-frame seed and three append samples per invocation,
the batch-only control reopened in 13.722 s. Three additional runs with
the compact index reopened in 0.674–0.682 s. The earlier 29 s control
illustrates run-to-run variability in the scan-based implementation.
The token payload is 400,000 bytes at 50,000 Ready frames. Observed maximum
resident memory for the entire benchmark was 81.0 MB in the batch-only
control and 120.7 MB with the compact index. A tree index prototype
reached about 123.1 MB. These process peaks include seeding and WAL
allocation, with no direct attribution to the index alone.

The tests exercise out-of-order Risk tokens, live duplicate rejection,
duplicate rejection after reopen, and a duplicate Ready frame following
an Unknown. A readable journal with duplicate tokens returns Corrupt. A
later read or allocation failure can surface as IoError before sorting,
which also leaves the journal unavailable.

## Worker route history measurement

The historical GRC2 fixture in `tests/grc2_route_outbox_v1_test.cpp`
can seed terminal Ready/Unknown pairs in a temporary GRO2 WAL before
starting the actual partition storage owner. The seed consists of valid
synthetic GRO2 frames with plan IDs and Risk tokens outside the active
fixture's range. The fixture verifies the recovered seed size and its
terminal endpoints. It then checks the simulated Gateway handoff,
economic fill, recovery and wrong-session quarantine as usual.

Use a Release build of `gtrader_grc2_route_outbox_v1_test` and run
the existing sampler serially. Here, 50,000 pairs seed 100,000 frames.

```sh
python3 tools/benchmark_grc2_offline.py \
  --binary /path/to/gtrader_grc2_route_outbox_v1_test \
  --scenario route-history --history-pairs 50000 \
  --warmup 2 --runs 25 --output /tmp/grc2-route-history-100000.json
```

Each sample covers one Ready and one Claim on one partition. The fixture
starts with storage paused, accepts two requests into the request queue
and requires a third to return Backpressure. It then releases storage
and observes the two completions using the one-slot completion queue.

- Submit measures the owner call, including admission and queue publication.
- Queue measures the interval from request publication to worker retrieval.
  It includes the deliberate pause. Claim also waits for Ready service and
  can wait for the owner to take Ready's completion.
- Service covers worker retrieval through completion publication. It
  includes authority checks, GRO2 storage and, for Claim, Gateway queue
  publication. The separate fsync interval within service covers only the
  native GRO2 fsync. The direct WAL probe above measures full-prefix
  validation independently.
- Observe measures completion publication to the owner's successful poll.
  The batch ACK window covers the first Ready submit through Claim
  completion observation.

The report stores raw intervals and nearest-rank P50, P99 and P99.9.
With fewer than 1,000 observations the reported P99.9 is the observed
maximum. The ACK-window equivalent rate divides observed batches by the
sum of their ACK windows. Fresh-process seed creation and cold recovery
are outside that rate. The fixture rate in the same report includes
process startup, seeding and recovery. Neither rate is a sustained trading
throughput result, and CI uses the fixture as a correctness check without
a latency threshold.

## Single pre-write comparison

Each fresh Ready or Unknown append builds its candidate frame and checks the
in-process index before one full comparison immediately preceding the write.
After fsync, a second full comparison covers the old prefix and the appended
frame. A replay, conflict, missing plan, or AlreadyUnknown result also
requires a full comparison. Both entry points check the owning process
before accessing the cached index.

A failed pre-write comparison returns Unavailable before any write or sync.
The previous path could report IoError if the first comparison passed and a
second comparison failed before it reached the write. The new path uses one
pre-write observation. File-position, write, sync, and post-write validation
errors latch IoError, including failure to update the in-memory index after a
durable append.

The direct probe expects three frame-equivalent reads when appending a Ready
to a one-frame journal and five when appending Unknown to a two-frame journal.
The previous path read four and seven. Both replay paths read all three
frames once. The tests also rewrite an old Ready with a valid CRC and require
fresh appends and in-memory outcomes to return Unavailable with zero writes
and zero syncs.


## Claim verification checkpoints

A Claim first checks WAL health and then checks availability of the
candidate source. After the source check, one full-prefix comparison
serves both the WAL health gate and the plan status query. The query
distinguishes a failed read from an absent plan.

The first Ready proof check precedes Gateway reservation. The reserved
phase checks the Ready proof again before appending Unknown. The append
checks the old prefix before writing and validates the full prefix and
new frame after fsync. The post-append Ready proof check ends with an
exact Unknown state lookup. That lookup covers the same journal state
as the adjacent reads previously used before the publication pause.

After the independent publication authority callback, the final Ready
proof check again ends with an exact Unknown state lookup. Gateway
publication follows that lookup. The Claim performs comparisons across
each external authority or durability boundary, with no reused result
across the callback or the native fsync.

The route regression rewrites an unrelated old Ready frame under the
same file identity and with a valid CRC. It injects the rewrite during
the Unknown sync and in the final authority callback. Both paths leave
the Gateway queue empty. After restoring the original historical frame
and reopening, the fixture verifies durable Unknown for the attempted
route and rejects its retry.

## Retained history with automatic worker rotation

Run the installed or embedded Release fixture with the same history and
different archive segment sizes. The active segment holds four frames in
every run. The example keeps the raw reports for both layouts.

```sh
for archive_frames in 4 128; do
  python3 tools/benchmark_grc2_offline.py \
    --binary /path/to/gtrader_grc2_route_outbox_v1_test \
    --scenario route-retained-history --history-pairs 512 \
    --archive-segment-frames "$archive_frames" --warmup 2 --runs 40 \
    --output "/tmp/grc2-retained-1024-${archive_frames}.json"
done
```

The fixture archives two frames from an actual simulated route plus the
requested synthetic terminal pairs. It starts with three frames in the
active segment. The fresh Ready fills that segment, and the Claim must
rotate it before writing Unknown. The fixture checks the selected
generation and both recovered fills, including the new route's logical WAL
offset, before publishing a sample.

For each request, queue time runs from request publication to worker
dequeue. Service time runs from dequeue to completion publication. It
includes the relevant integrity and authority checks. The append fsync
interval reports only the native Ready or Unknown append fsync. Claim
rotation is measured separately and includes sealing, manifest publication,
successor opening and their checks and syncs. The append fsync and rotation
intervals are disjoint parts of Claim service. Archive creation, initial
recovery, and the final evidence checks fall outside those intervals.

Reports contain raw nanoseconds, nearest-rank P50, P99 and P99.9, and the
equivalent rate computed from the measured Ready and Claim service times.
This represents one request pair on one storage worker. With fewer than
1,000 observations, P99.9 selects the largest sample. Compare repeated
runs under similar load before drawing tail-latency conclusions. CI checks
geometry and phase ordering without applying a timing target.
The fixture creates its temporary directories under `/tmp`. Compare runs
on the same filesystem. The harness allows 30 seconds per fixture including
setup. Large histories split into small files can exceed this limit.

The worker keeps the verified successor WAL and its cut-store lease through
manifest publication and into the next append. The publication still checks
the sealed history, the predecessor cut and the empty successor cut before
and after syncing the manifest. The handoff retains the existing descriptors
and recovered index. Each later append verifies the history and retains its
new cut in the manifest-selected store before acknowledgment.

The WAL regression counts archive reads from publication through writer
admission. It also checks that a torn staged cut store leaves both writer
slots closed, that competing opens cannot use either lease after handoff,
and that the next Unknown and its retained cut survive a process kill.

### 2026-12-07 retained-history segment-size sweep

The exact #297 Release fixture (`e1e8b36aaf70465bd66d1d009ebac7fde8a1effb`,
binary SHA-256 `da6b8be6669c4aee15450f2aa0adf8731c072f1f6513a8d9e6f2c9071263ed72`)
was sampled with 4,098 archived frames, four active frames, two warmups per
condition, and 1,024 measured fixture runs per archive segment size. Runs
alternated order (4 then 128 on even pairs, 128 then 4 on odd pairs). The raw
report with all 2,048 samples is
[`grc2-retained-sweep-20261207.json`](data/grc2-retained-sweep-20261207.json)
(SHA-256 `483cedf21666f1cb5911d3963f31ef0d063c76d812e795bb06d909ddee1a5460`).

Apple M2, macOS 15.6 / Darwin 25.6.0, eight logical CPUs, APFS `/tmp`. The
volume was 97% used with about 15 GiB available. Load averages were
2.21/2.80/3.63 before the run and 3.79/4.07/4.01 afterward. The paired order
and per-quartile medians were stable, but the rising load and low available
disk space limit these results to an offline comparison on this host.

| Archive segment frames | Archived segments | Ready service P50 / P99 / P99.9 / max (ms) | Claim service P50 / P99 / P99.9 / max (ms) | Claim rotation P50 / P99 / P99.9 / max (ms) | Claim fsync P50 / P99 / P99.9 / max (ms) | Worker service equivalent pairs/s |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 4 | 1,025 | 70.597 / 86.204 / 263.697 / 272.405 | 435.451 / 492.731 / 584.256 / 712.562 | 236.183 / 267.368 / 363.599 / 384.323 | 0.242 / 0.271 / 0.281 / 0.285 | 1.95 |
| 128 | 33 | 7.309 / 8.231 / 10.075 / 13.195 | 54.054 / 59.735 / 76.856 / 103.960 | 32.322 / 35.067 / 42.445 / 48.757 | 0.025 / 0.039 / 0.052 / 0.064 | 16.21 |

At this history length, the 4-frame archive had about 8.05x the median Claim
service time and 7.31x the median rotation time of the 128-frame archive.
The per-quartile median Claim-service ratios stayed between 7.91x and 8.35x.
P99.9 uses nearest rank over 1,024 observations and is reported separately
from the observed maximum. Child-process peak RSS was 15,187,968 bytes across
the run; it is a process high-water observation, not memory attributed to a
specific archive layout. The equivalent rate divides measured runs by summed
Ready and Claim worker service time; it is not end-to-end trading throughput
or a service-level target.

The storage worker process-failure test fills the original active segment
with Ready, rotates during Claim, and stops before the reserved Gateway entry
becomes visible. The test controller waits for a pipe witness from the child
at that boundary, sends SIGKILL, and reaps it. From the same files, recovery
verifies the cross-generation Unknown against the independently retained
active cut. The recovered claim attempt is unavailable with an active
Gateway session, the Ingress prefix and settlement still contain only the
original fill, and the unconfirmed order retains its reservation. This case
exercises a local process failure on a running host.
### 2026-12-08 extended retained-segment sample

On Apple M2 / macOS 26.7.3 with the Release binary built at
`5a7d046e74c61ba22b532e69cd571d2744758a71`, the sampler was extended to
1,000 measured samples per layout. Both use 512
history pairs (1,024 synthetic frames plus two retained route frames), the
same four-frame active segment, and two warm-up runs. Only archive segment
capacity changes. Raw reports are preserved in
`artifacts/gro2-retained-segment-sweep/2026-12-08-release/`.

| Archive frames | Claim service P50/P99/P99.9 ms | Claim rotation P50/P99/P99.9 ms | Claim fsync P50/P99/P99.9 ms | Ready service P50/P99/P99.9 ms | Measured wall s |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 4 | 135.283 / 221.468 / 259.673 | 80.570 / 132.155 / 172.984 | 0.044 / 0.265 / 0.313 | 18.872 / 35.299 / 40.067 | 629.68 |
| 128 | 25.007 / 65.657 / 210.941 | 15.756 / 37.939 / 123.199 | 0.032 / 0.106 / 0.526 | 2.805 / 6.681 / 30.921 | 141.18 |

The measured Claim rotation and Claim fsync intervals are disjoint parts of
Claim worker service. Queue, worker service, append fsync and rotation are
reported separately; there is no standalone owner-compute, network or memory
high-water metric in this fixture. Each sample seeds and recovers a fresh
fixture, outside the phase intervals. The two layouts were run sequentially,
not interleaved; the raw reports retain host load and child CPU metadata, and
those loads varied during the runs. Treat the lower 128-frame medians as a
same-host diagnostic, not a controlled SLO comparison. The p99.9 values use
nearest-rank over 1,000 samples rather than the maximum of a small sample.
No WAL validation, Unknown, or ACK behavior changed for this measurement.

### 2026-12-08 retained history by archive segment capacity

A follow-up Release sweep varied retained history and archive segment capacity
on the same Apple M2/macOS host and binary as the 1,000-sample run above. Each
cell has two warm-ups and 100 measured fixture processes. Raw reports are in
`artifacts/gro2-retained-segment-sweep/2026-12-08-history-matrix/`. The table
shows nearest-rank P50/P99/P99.9 in milliseconds; with 100 observations P99.9
is the maximum sample. Each archive contains two route frames plus two frames
per seeded history pair. The active segment remains four frames.

| History pairs | Archived frames | Archive frames | Claim service P50/P99/P99.9 | Claim rotation P50/P99/P99.9 | Claim fsync P50/P99/P99.9 | Ready service P50/P99/P99.9 |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 128 | 258 | 4 | 43.083 / 103.347 / 227.151 | 24.636 / 51.816 / 63.537 | 0.037 / 0.099 / 0.168 | 5.841 / 11.569 / 13.435 |
| 128 | 258 | 128 | 14.389 / 27.681 / 31.361 | 8.028 / 15.820 / 22.316 | 0.030 / 0.086 / 0.104 | 1.687 / 4.001 / 6.781 |
| 512 | 1,026 | 4 | 148.922 / 299.928 / 381.550 | 88.023 / 183.612 / 261.219 | 0.059 / 0.263 / 0.784 | 20.000 / 47.120 / 49.316 |
| 512 | 1,026 | 128 | 25.989 / 59.164 / 323.734 | 16.250 / 42.680 / 98.351 | 0.040 / 0.107 / 0.116 | 2.880 / 6.950 / 9.076 |
| 2,048 | 4,098 | 4 | 615.534 / 835.464 / 907.154 | 360.407 / 562.963 / 595.798 | 0.073 / 0.278 / 0.665 | 83.604 / 195.376 / 278.048 |
| 2,048 | 4,098 | 128 | 72.438 / 86.504 / 114.322 | 49.241 / 56.895 / 76.435 | 0.048 / 0.104 / 0.120 | 7.657 / 12.628 / 13.500 |

The segment-capacity effect is visible in these fixture runs, especially as
history grows; most measured Claim service time is outside the native append
fsync interval, and rotation is a separately measured component. This is a
same-host diagnostic: the six cells ran sequentially under variable host load,
and the 30-second fixture timeout rules out very large histories with this
harness. The verified archive receipt records the logical history byte cut
and archive segment count; these geometry values are emitted per sample by
retained-route sampler schema v3. They describe the verification scope. At
the time of this first matrix there was no GRO2-specific syscall byte counter
or per-process memory high-water; both were added and measured in follow-up
sections below. Owner-compute/network intervals and long-duration growth
remain outside this matrix, which does not complete the full Issue #4
measurement request or establish a controlled performance target.

### 2026-12-08 GRO2 `pread` counts by retained segment layout

The retained-route fixture now has a test-build-only counter at GRO2's sole
`pread` wrapper. It counts syscall attempts and positive bytes returned by the
kernel from the Ready request publication through its completion, then
separately from Claim publication through completion. Other files and
components are not included. The callback resets the counters at each request
publication; it does not add a production API or alter WAL/ACK behavior.
Sampler schema v3 stores per-sample counts and nearest-rank summaries. These
are logical syscall bytes returned, not physical device I/O.

The 2026-12-08 Release sweep used the same six history/segment geometries,
with 100 measured samples per cell and two warm-ups. Host metadata was Darwin
25.6.0, arm64, eight logical CPUs. All six reports used binary SHA-256
`0ac75f3651e9125246fff891dcd217927426a439d89de0147c5658b257b2751c`. In each
cell the read counts were identical across all 100 samples:

| History pairs | Archived frames | Archive frames | Logical prefix bytes | Archive segments | Ready `pread` calls / bytes | Claim `pread` calls / bytes |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 128 | 258 | 4 | 104,232 | 65 | 339 / 532,368 | 2,125 / 3,363,280 |
| 128 | 258 | 128 | 104,232 | 3 | 29 / 532,368 | 141 / 3,363,280 |
| 512 | 1,026 | 4 | 414,504 | 257 | 1,299 / 2,083,728 | 8,269 / 13,291,984 |
| 512 | 1,026 | 128 | 414,504 | 9 | 59 / 2,083,728 | 333 / 13,291,984 |
| 2,048 | 4,098 | 4 | 1,655,592 | 1,025 | 5,139 / 8,289,168 | 32,845 / 53,006,800 |
| 2,048 | 4,098 | 128 | 1,655,592 | 33 | 179 / 8,289,168 | 1,101 / 53,006,800 |

For a fixed history, changing segment capacity left returned byte totals
unchanged but cut `pread` calls by roughly 12–30 times. The counted bytes are
several times the retained prefix size because the worker repeats integrity
checks while processing Ready and Claim/rotation. This is direct evidence of
GRO2 logical read amplification and syscall fragmentation. It does not
measure cache misses or device reads. Raw reports are stored in
`artifacts/gro2-retained-segment-sweep/2026-12-08-read-metrics/`; their timing
includes the test-only atomic counter check, so compare timing with the earlier
uninstrumented matrix only as diagnostic, not as a controlled regression.

### 2026-12-08 retained-route fixture process memory

The fixture also records `getrusage(RUSAGE_SELF).ru_maxrss` at the end of each
isolated process and normalizes it to bytes (Darwin reports bytes; Linux
reports KiB). This is the high-water mark for the complete fixture process,
including archive seeding, route setup, recovery, and worker operations. It is
not an isolated owner/worker allocation measurement. The 2026-12-08 Release
run used 100 samples and two warm-ups per geometry; the table reports nearest
rank P50/P99/P99.9 MiB, where P99.9 selects the maximum of 100 observations.
The reports identify Darwin 25.6.0/arm64/eight logical CPUs and binary SHA-256
`bd4a0aa195bbf286ddb2f3e0c2ddead6f21d35d4d14ed5caa13aff0bf2abcaa4`.
Raw samples are in
`artifacts/gro2-retained-segment-sweep/2026-12-08-read-memory-metrics/`.
The retained-route report schema is v4 and carries this value beside the
v3 GRO2 read counters for each fixture process.

| History pairs | Archive frames | Fixture process max RSS P50/P99/P99.9 MiB |
| ---: | ---: | ---: |
| 128 | 4 | 8.52 / 8.58 / 8.67 |
| 128 | 128 | 8.50 / 8.58 / 8.67 |
| 512 | 4 | 9.77 / 9.86 / 9.88 |
| 512 | 128 | 9.58 / 9.70 / 9.70 |
| 2,048 | 4 | 14.08 / 14.36 / 14.42 |
| 2,048 | 128 | 14.03 / 14.09 / 14.12 |

Peak RSS increases with seeded history in this fixture. The small differences
between segment capacities are not a worker-only memory comparison: setup and
recovery allocations are included and the layouts were run sequentially. This
adds process-level memory evidence to Issue #4, while owner-only memory
attribution and long-duration growth remain unmeasured.

### 2026-12-08 owner route-submit call duration

In retained-route sampler schema v4, test builds additionally time the
`OwnerCausalExecutionLoopV1` call to `try_submit_route_ready()` and
`try_submit_route_claim()`. The interval starts immediately before the storage
submission call and ends on return. It covers argument validation, request
construction and publication, but excludes upstream candidate/route decision
computation and everything after the owner receives the submit result. The
instrumentation is compiled only when `BUILD_TESTING=ON`.

The same six Release geometries used 100 measured processes each with two
warm-ups on Darwin 25.6.0/arm64/eight logical CPUs. All reports share binary
SHA-256 `bbad2ca87a2f8d68735539e3b5d8f90fe1b120fdc5e027b5fc8280dd7f253dd2`.
Nearest-rank P50/P99/P99.9 owner submit durations are in nanoseconds; with 100
samples, P99.9 selects the maximum observation.

| History pairs | Archive frames | Ready owner submit P50/P99/P99.9 ns | Claim owner submit P50/P99/P99.9 ns |
| ---: | ---: | ---: | ---: |
| 128 | 4 | 542 / 1,416 / 1,833 | 500 / 1,333 / 1,375 |
| 128 | 128 | 500 / 3,792 / 3,792 | 375 / 3,500 / 8,833 |
| 512 | 4 | 584 / 1,709 / 6,583 | 667 / 1,666 / 1,750 |
| 512 | 128 | 500 / 1,334 / 3,708 | 417 / 8,750 / 9,209 |
| 2,048 | 4 | 666 / 4,375 / 5,250 | 875 / 1,791 / 1,792 |
| 2,048 | 128 | 583 / 4,416 / 5,083 | 542 / 959 / 1,250 |

The owner submit call is sub-microsecond at the median in these samples, with
occasional multi-microsecond tails. This does not show total owner compute or
strategy decision cost. Raw v4 reports, including owner timing, worker phases,
GRO2 `pread` counts/bytes, and fixture RSS, are in
`artifacts/gro2-retained-segment-sweep/2026-12-08-owner-submit/`.

### 2026-12-08 extended retained-history fixtures

To extend the retained-prefix range beyond 2,048 history pairs, the Release
`gtrader_grc2_route_outbox_v1_test` binary built from candidate HEAD
`b8f60da12f40f988e6d70101b863b4dff40c16bc` ran the existing
`route-retained-history` fixture with one warm-up and three measured fixture
processes per geometry. The host was Apple M2 / macOS 26.7.3 / AppleClang 21.
All four reports use binary SHA-256
`bbad2ca87a2f8d68735539e3b5d8f90fe1b120fdc5e027b5fc8280dd7f253dd2`. The
sampler retains each raw sample and host metadata in
`artifacts/gro2-retained-segment-sweep/2026-12-08-long-history/`.

| History pairs | Retained prefix bytes | Archive frame capacity | Archive segments | Ready service P50/P99 ms | Claim service P50/P99 ms | Claim rotation P50/P99 ms | Claim `pread` calls / bytes | Fixture max RSS P50/P99 MiB | Measured wall s |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 8,192 | 6,619,944 | 1,024 | 17 | 20.68 / 21.00 | 226.13 / 226.20 | 158.60 / 164.46 | 589 / 211,866,064 | 31.59 / 32.05 | 3.19 |
| 16,384 | 13,239,080 | 1,024 | 33 | 41.37 / 111.14 | 546.33 / 567.10 | 390.44 / 407.21 | 1,101 / 423,678,416 | 54.19 / 55.18 | 7.28 |
| 32,768 | 26,477,352 | 4,096 | 17 | 89.38 / 103.54 | 973.58 / 976.14 | 695.53 / 704.11 | 589 / 847,303,120 | 101.23 / 101.24 | 13.71 |
| 50,000 | 40,400,808 | 4,096 | 25 | 336.46 / 365.05 | 2,753.15 / 2,994.99 | 1,909.31 / 2,064.88 | 845 / 1,292,853,712 | 116.01 / 121.37 | 38.16 |

The table shows substantial growth in logical prefix bytes, worker reads,
service time and whole-fixture process RSS at these larger histories. Segment
capacity changes the number of `pread` calls, while the returned byte count
still grows with retained history. Each geometry has only three samples, so
nearest-rank P99 and P99.9 select the maximum; the timing values are diagnostic,
not stable SLO estimates. The fixtures run in fresh processes and include
history seeding, recovery and worker operations. Their RSS is not owner-only
memory, and these points do not measure growth during a persistent long-running
process, network time, physical device reads, or a live trading workload.
Long-duration growth remains unmeasured.

### 2026-12-08 same-binary Release repeat

The full local candidate at source HEAD
`ee1a3cb3b78d3b464d2045099b8129606c5d57fa` was independently configured and
built in Release with AppleClang 21. The same retained-history fixture then ran
one warm-up and three measured processes at 8,192 pairs / 1,024 archive frames
and 50,000 pairs / 4,096 frames. Both raw reports are preserved in
`artifacts/gro2-retained-segment-sweep/2026-12-08-repeat-debug-and-release/`;
they use the same binary SHA-256 as the prior sample.

| History pairs | Ready service P50 / max ms | Claim service P50 / max ms | Claim rotation P50 / max ms | Claim read bytes | Fixture max RSS P50 / max MiB |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 8,192 | 21.01 / 21.06 | 220.03 / 228.59 | 158.34 / 161.95 | 211,866,064 | 32.03 / 32.16 |
| 50,000 | 119.09 / 120.43 | 1,262.64 / 1,268.68 | 931.61 / 935.77 | 1,292,853,712 | 122.91 / 122.91 |

P99 and P99.9 are the maximum for these three samples. The 8,192-pair results
are close to the prior run; the 50,000-pair service and rotation values are
substantially lower than the earlier sample despite an identical binary SHA.
The host load, thermal state and cache state were not controlled, so this
between-run spread is evidence that these short samples are noisy, not evidence
of a code improvement or a stable latency estimate. They remain isolated
processes and do not measure persistent-process memory or backlog growth.

The storage worker process-failure test fills the original active segment
with Ready, rotates during Claim, and stops before the reserved Gateway entry
becomes visible. The test controller waits for a pipe witness from the child
at that boundary, sends SIGKILL, and reaps it. From the same files, recovery
verifies the cross-generation Unknown against the independently retained
active cut. The storage worker returns `RouteAlreadyUnknown` for the exact
command permit, candidate index, and original session. Mismatches return
`RouteUnavailable`. Neither result publishes to the Gateway. The Ingress
prefix and settlement still contain only the original fill, and the
unconfirmed order retains its reservation. This case exercises a local
process failure on a running host.

Command replay preserves the original business receipt. When the caller
supplies the current cut issued by the owner projection, replay also reports
the current external reservation with its Ingress cut and GRC2 sequence. The
crash fixture observes four lots still reserved. The host restart fixture
replays a filled order and observes zero remaining lots alongside the
original four-lot receipt. The reservation observation describes owner state,
and the Unknown status describes the durable local route. Venue disposition
requires separate reconciliation.
