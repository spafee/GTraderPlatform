# GRO2 extended persistent soak and process I/O

All runs are offline simulation on the same Apple M2 host, macOS 26.7.3,
AppleClang 21, Debug. The fixture binary SHA-256 is
`8129c323a0be99672a61120370dea60b88bcb725c7abcb4aefaace9b0da3146d`, built
from source revision `0a96dd86fa4d90e3fc22167fa5dfa04f5ddff2e8`. The offered
rate was one Ready/Claim pair per second. Raw per-pair samples and sampler
reports are preserved in this directory and the sibling
`2026-12-08-gro2-diskio-attribution/` and
`2026-12-08-gro2-diskio-repeat/` directories.

## Persistent history growth

| Offered window | Pairs | Pair service P50 / P95 / P99 / P99.9 | First / second half median | Final schedule lag | Sampled RSS peak | Queue peak |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 60 s | 60/60 | 278 / 541 / 572 / 572 ms | 155 / 422 ms | 0.63 s | 10.9 MiB | 0 |
| 300 s | 300/300 | 1,356 / 2,667 / 2,855 / 3,326 ms | 693 / 2,065 ms | 230.57 s | 12.9 MiB | 0 |

The 300-pair run completed, but did not sustain the one-pair-per-second offer:
the final schedule lag was 230.57 seconds. The queue remained empty, so this
fixture exposes service-time growth and missed cadence rather than a growing
queued backlog. The sampler classified RSS as stable over five minutes under
its 2 MiB / 5% tolerance; the maximum is sampled process RSS, not owner-only
memory or a guaranteed peak. The fixture ended with 1,038,534 bytes retained
and 599 complete rotations. P99.9 is the maximum at 300 samples and must not be
read as a stable tail estimate.

The 60-second run wrote 48,480 active GRO2 frame bytes over 120 successful
frame syncs. The 300-second run wrote 242,400 bytes over 600 syncs. In both
runs, successful frame bytes equalled active-file growth and measurement
errors were zero. Summing the per-pair GRO2 reads gives 35,445,124 and
798,237,124 bytes across the two runs, respectively. The largest single-pair
reads were 1,099,916 and 5,239,436 bytes. These counts cover the sampled WAL
worker path.

## Process-accounted disk I/O

The sampler also records macOS `proc_pid_rusage` RUSAGE_INFO_V2
`ri_diskio_bytesread` and `ri_diskio_byteswritten` deltas for the fixture child
process. Linux uses `/proc/<pid>/io` `read_bytes` and `write_bytes`. Apple
documents the macOS counter fields in its
[RUSAGE_INFO_V2 structure](https://developer.apple.com/documentation/kernel/rusage_info_v2).
These are process-level disk I/O counters across the fixture process's files;
they are not limited to GRO2 and do not measure device-layer write
amplification.

| Duration | Run | Process read delta | Process write delta | GRO2 frame write bytes |
| ---: | ---: | ---: | ---: | ---: |
| 60 s | 1 | 48,230,400 | 5,857,280 | 48,480 |
| 60 s | 2 | 37,769,216 | 5,857,280 | 48,480 |
| 120 s | 1 | 34,959,360 | 12,619,776 | 96,960 |
| 120 s | 2 | 53,248 | 12,619,776 | 96,960 |

The two write-counter readings matched at each duration; read-counter values
varied sharply between repetitions, consistent with cache and host-state
sensitivity. The process counters include non-GRO2 fixture files and metadata,
so they cannot be divided by the GRO2 frame bytes to claim a write-amplification
factor. Direct device/block-layer attribution remains unmeasured.

## Layered measurements and limits

The updated sampler reports Ready and Claim worker service, queue wait, and
fsync P50/P99 separately, plus combined pair P50/P99/P99.9 and cumulative GRO2
pread bytes/calls. The raw samples have enough observations to calculate
within-run percentiles, but these runs are not repeated independent load
trials. Owner-only execution time and network time are not measured by this
fixture. No latency SLO, 7x24-hour stability claim, device write-amplification
claim, or live trading conclusion follows from these results.
