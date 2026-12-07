# GRO2 append cost baseline (Issue #4)

This is an offline baseline, not a throughput target or permission to weaken
the full-prefix integrity check introduced by #251. The manual executable
`gtrader_gro2_prefix_cost` creates and removes only its own temporary WAL.
It appends distinct Ready records, then one Unknown, with the normal fsync
and verification path. Run `gtrader_gro2_prefix_cost <ready-count>` in a
quiet environment. It reports Ready latency percentiles in nanoseconds,
Unknown latency, frame size, and final file size. It fails if an append does
not return `Appended`. It is deliberately not a timed CTest gate.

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

| Ready count | P50 ms | P99 ms | P99.9 ms | Max ms | final Unknown ms |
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

| Ready count | P50 ms | P99 ms | P99.9 ms | Max ms | final Unknown ms |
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
service time and 7.29x the median rotation time of the 128-frame archive.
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
