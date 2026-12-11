# Joint-candidate GRO2 worker soak

## Setup and command

- Source revision: `173baa8ceb161f7f2521f42faedb6d2c34637b8b`. The measured
  binary contains the same production source as this integration candidate.
- Platform: macOS 26.7.3, Mac14,7, 8 logical CPUs; Apple clang 21.0.0.
- Build: Debug. Binary SHA-256:
  `a9a9205a8513433a0a4ad0bca077285dc7a3dd3d3e8222a9c1f1b555cb8ed446`.
- Workload: recovered persistent storage worker; one Ready/Claim pair offered
  per second; temporary fixture cap 512 MiB.

```sh
python3 tools/gro2_persistent_soak.py \
  --binary /tmp/gtrader-issue4-gro2-debug-20261208/gtrader_grc2_route_outbox_v1_test \
  --output-dir docs/verification/2026-12-08-issue4-joint-gro2-soak \
  --durations 60 300 --rate 1 --sample-interval 1 \
  --storage-cap-bytes 536870912 --build-type Debug \
  --revision 173baa8ceb161f7f2521f42faedb6d2c34637b8b
```

For an active-segment capacity comparison, use the current checkout's fixture
and add `--active-segment-frames 64`. Run each capacity in a separate output
directory. The default active segment is one frame and the archive segment stays
at one frame across these runs. Both capacities use the same durable frame,
recovery, and integrity checks. The report records both segment capacities and
the completed rotation count. The historical measurements below used the
one-frame active segment.

## Results

| Planned duration | Completed pairs | Route service P50 / P95 / P99 | First-half to second-half median | Final schedule lag | Peak queue | Final fixture | RSS observed peak | GRO2 pread bytes | GRO2 frame writes / bytes / syncs |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 60 s | 60/60 | 243.7 / 462.4 / 501.2 ms | 131.9 → 369.7 ms | 0.6 s | 0 | 210,054 B | 11,354,112 B | 35,099,548 | 120 / 48,480 B / 120 |
| 300 s | 300/300 | 1,185.7 / 2,277.3 / 2,370.4 ms | 641.8 → 1,793.6 ms | 180.3 s | 0 | 1,038,534 B | 13,402,112 B | 796,497,628 | 600 / 242,400 B / 600 |

The 300-second planned run finished all 300 pairs only after falling 180.3
seconds behind the one-pair-per-second schedule. Queue depth remained zero
because this fixture serializes offers with completion; the growing lag and
service times show that it did not sustain the offered cadence. RSS trend was
stable under this bounded run, with sampled rather than guaranteed peak
coverage. The 60- and 300-second runs are not a 7x24-hour stability result.

Quantiles use nearest rank. With fewer than 1,000 samples, P99.9 is the maximum
sample. The report and one-second raw samples are in `persistent-soak-report.json`,
`persistent-soak-60s-1pps.jsonl`, and `persistent-soak-300s-1pps.jsonl`.

GRO2 pread totals sum the unchanged per-pair samples. Frame counters cover
active WAL frame writes and file growth observed after successful fsync.
They exclude directories, manifests, metadata, filesystem and device-layer
writes. Process disk I/O includes the fixture process's other
files and is not GRO2-only or device write-amplification evidence. Owner/network
latency is not measured by this fixture.
