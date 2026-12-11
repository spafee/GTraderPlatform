# GRO2 Current Head Persistent Worker Soak

## Scope and setup

This is an offline measurement of the recovered GRO2 storage worker at the
current candidate source revision `87064a1966c7c889a911f41989194ae201eb8977`.
The fixture was built in Release mode with Apple clang 21.0.0 on macOS
26.7.3, Mac14,7 / Apple M2, arm64, with APFS storage. The executable SHA-256
for every run was
`f6fc7d9838be3f1286e7bb2fae85eacfaabad860c3cbc5f1940afa9ee2d3b7ea`.
Tracked production source was clean; the worktree contained only these new
evidence directories. The harness offered one Ready/Claim pair per second for
60 and 300 seconds, sampled process RSS and process-accounted I/O once per
second, and enforced a 512 MiB fixture storage cap.

Two runs used active GRO2 segment capacity 1; two used capacity 64. Both
settings retained the same durable frame and integrity checks. These are
single runs on one host, not a production recommendation or a 7x24-hour
stability result.

## Results

Times are milliseconds. GRO2 pread bytes and active-frame writes are totals
over each run. P99.9 at 300 samples is the maximum observed sample, not a
reliable rare-tail estimate.

| Active segment frames | Duration | Pairs | Pair service P50 / P95 / P99 | First / second-half service median | Final schedule lag | Queue peak | Fixture bytes | Sampled RSS peak | GRO2 pread bytes | GRO2 frame bytes / writes / syncs |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 60 s | 60/60 | 226.9 / 423.0 / 452.9 | 116.2 / 341.1 | 0.51 s | 0 | 210,054 | 8.7 MiB | 35,099,548 | 48,480 / 120 / 120 |
| 1 | 300 s | 300/300 | 1,129.9 / 2,190.9 / 2,305.2 | 560.4 / 1,699.4 | 151.43 s | 0 | 1,038,534 | 10.6 MiB | 796,497,628 | 242,400 / 600 / 600 |
| 64 | 60 s | 60/60 | 7.3 / 11.6 / 14.6 | 5.8 / 10.3 | 0.03 s | 0 | 121,318 | 8.6 MiB | 21,912,368 | 48,480 / 120 / 120 |
| 64 | 300 s | 300/300 | 24.8 / 44.4 / 47.6 | 14.9 / 36.0 | 0.10 s | 0 | 594,854 | 10.5 MiB | 118,501,168 | 242,400 / 600 / 600 |

At the 300-second offered window, capacity 1 did not sustain the one-pair-per-
second cadence: service median grew from 0.56 to 1.70 seconds across halves,
and final schedule lag reached 151.43 seconds. Capacity 64 stayed within the
offered cadence in this run, with 0.10 seconds of final lag; its service median
still grew from 14.9 to 36.0 ms. The serialized fixture's queue peak was zero
for both settings, so this measures worker service and producer schedule lag,
not a multi-producer backlog.

At 300 seconds, capacity 64 had about 6.7 times fewer GRO2 pread bytes and
roughly 45 times lower pair-service P50 than capacity 1. Both settings wrote
the same 242,400 active-frame bytes using 600 writes and 600 successful syncs.
This single-host comparison is evidence that segment geometry affects this
fixture's retained-history read cost. It does not establish a suitable
production segment size or behavior under network, concurrent queueing, crash,
or venue load.

GRO2 write attribution covers active WAL frame writes and file-size growth
observed after successful fsync. It excludes directory, manifest, metadata,
filesystem and device-layer writes. Process disk-I/O counters cover all files
used by the fixture child and are cache/host sensitive; they are not GRO2-only
or device write-amplification measurements. RSS is sampled, not a guaranteed
peak. Owner/network latency is not measured.

## Artifacts

- Capacity 1 raw runs: [60 s samples](persistent-soak-60s-1pps.jsonl),
  [300 s samples](persistent-soak-300s-1pps.jsonl),
  [report](persistent-soak-report.json).
- Capacity 64 raw runs: [60 s samples](../2026-12-09-gro2-current-head-soak-active64/persistent-soak-60s-1pps.jsonl),
  [300 s samples](../2026-12-09-gro2-current-head-soak-active64/persistent-soak-300s-1pps.jsonl),
  [report](../2026-12-09-gro2-current-head-soak-active64/persistent-soak-report.json).
- A later capacity-64 repeat completed a 600 s run (600/600 pairs, 18
  rotations). Its service median increased from 25.0 ms in the first half to
  67.7 ms in the second half; see the [repeat analysis](../2026-12-09-gro2-current-head-soak-active64-repeat/README.md),
  [raw samples](../2026-12-09-gro2-current-head-soak-active64-repeat/persistent-soak-600s-1pps.jsonl),
  and [report](../2026-12-09-gro2-current-head-soak-active64-repeat/persistent-soak-report.json).
- Binary: `/tmp/gtr-gro2-soak-87064a1/gtrader_grc2_route_outbox_v1_test`.
- The report files contain the host/compiler, binary hash, source revision,
  service quantiles, RSS trend, queue high-water, schedule lag, GRO2 read and
  write totals, and process-accounted I/O counters.

## Reproduction

Build the exact candidate fixture, then run each segment capacity in its own
output directory:

```sh
cmake -S . -B /tmp/gtr-gro2-soak-87064a1 -DCMAKE_BUILD_TYPE=Release
cmake --build /tmp/gtr-gro2-soak-87064a1 --target gtrader_grc2_route_outbox_v1_test -j2
python3 -B tools/gro2_persistent_soak.py \
  --binary /tmp/gtr-gro2-soak-87064a1/gtrader_grc2_route_outbox_v1_test \
  --output-dir docs/verification/2026-12-09-gro2-current-head-soak \
  --durations 60 300 --rate 1 --active-segment-frames 1 \
  --sample-interval 1 --storage-cap-bytes 536870912 \
  --build-type Release --revision 87064a1966c7c889a911f41989194ae201eb8977
```

Repeat with `--active-segment-frames 64` and a separate output directory.
