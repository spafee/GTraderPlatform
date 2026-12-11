# GRO2 persistent-load evidence for Issue #322

## Provenance

- Source revision: `124e6567f0231b29e39a1c8bbca0323e55aa3b53`, merged to main as `5c351d5a906f342358ee53272bfbd7603cb7aeb8`.
- Release fixture SHA-256: `4b8342775b51434d4702caf8e70277bd10ad058006b1f88aa8f5b35f44361860`.
- Offline persistent recovered-worker simulation, active segment capacity 64, storage cap 512 MiB.
- Raw JSONL retains per-pair worker samples and periodic RSS/process-I/O samples. Reports include source/compiler, sample counts, P50/P99/P99.9, separate Ready/Claim fsync and queue timing, archive/cut-store reads, frame writes/syncs, queue depth, schedule lag, RSS and disk-I/O scope.

## Results

| Offered rate | Window | Completed | Pair service P50/P99/P99.9 | First/second-half median | Final/peak schedule lag | Queue peak | Sampled RSS peak | GRO2 pread bytes | Frame writes / syncs |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 pair/s | 60 s | 60/60 | 9 / 17 / 17 ms | 6 / 11 ms | 23 / 66 ms | 0 | 7.9 MiB | 21,912,368 | 120 / 120 |
| 1 pair/s | 300 s | 300/300 | 25 / 54 / 70 ms | 15 / 37 ms | 93 / 116 ms | 0 | 9.3 MiB | 118,501,168 | 600 / 600 |
| 20 pairs/s | 30 s | 600/600 | 47 / 100 / 129 ms | growing | 27,668 / 27,668 ms | 0 | 12.5 MiB | 251,359,120 | 1,200 / 1,200 |
| 20 pairs/s | 60 s | 1,200/1,200 | 92 / 207 / 378 ms | growing | 155,059 / 155,059 ms | 0 | 16.4 MiB | 549,299,840 | 2,400 / 2,400 |

At 1 pair/s the 300-second sample completed, but service rose from a 15 ms first-half median to 37 ms in the second half. RSS was classified stable across halves, while service trended upward. At 20 pairs/s, service P50 exceeded the 50 ms offer interval and final schedule lag grew to about 27.7 s and 155.1 s for the 30- and 60-second offer windows. The queue metric remained zero because this fixture serializes offer and completion; schedule lag is the overload indicator here, not a measured multi-producer backlog.

## Limits

This is one macOS host and an offline fixture. The measured run does not establish production throughput, network latency, multi-owner queue stability, or 7x24 behavior. Process-accounted I/O covers all fixture files and is not device-layer write amplification. RSS is sampled rather than a guaranteed peak. No crash was injected during these load runs; existing deterministic crash, corruption, fsync and Unknown tests remain separate evidence. The high-load result identifies an unsustained 20-pair/s workload at this retained-history growth, so the Issue #322 performance acceptance remains open.

## Artifacts

- [1 pair/s raw samples and report](../2026-12-11-issue322-gro2-soak-active64-1pps/)
- [20 pairs/s raw samples and report](../2026-12-11-issue322-gro2-soak-active64-20pps/)
- [Retained-history × archive-segment matrix](../2026-12-11-issue322-gro2-history-baseline/)

Reproduce with `tools/gro2_persistent_soak.py` using the report's durations, offered rate, active-segment capacity, 1-second sample interval for 1 pair/s, and 0.25-second interval for 20 pairs/s.
