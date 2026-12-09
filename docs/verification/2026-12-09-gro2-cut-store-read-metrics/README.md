# GRO2 cut-store read attribution

## Scope and source

This offline measurement adds a test-only counter for bytes in retained
continuation cut-store reads that completed content and file-identity
validation. It complements the validated archive-file byte counter from PR
#319. The cut-store counter is a subset of `gro2_bytes_read`; do not add it to
the `gro2_pread_bytes_total` value. Failed and partial reads, metadata calls,
and reads performed by other modules are not included in these attributed
byte counters. Integrity checks and production behavior are unchanged.

The measurement fixture used original stacked source revision
`8ada067fc32420b2c6fdaa21b653b994f75762a7`. The cut-store read metric has
since been replayed onto refreshed main and revalidated locally; the Release
fixture used for the recorded samples had SHA-256
`3a1568849335dbc1f0f2beb2c0f2ff71a7d3a9401ba720ac6862e47b6264293d`.
Host: macOS 26.7.3 arm64, Apple Clang 21.0.0.101. Both runs used one persistent
recovered storage worker, one Ready/Claim pair per second, active segment
capacity 64, and a 512 MiB temporary storage cap.

## Results

| Duration | Completed pairs | Rotations | GRO2 `pread` bytes | Validated archive bytes | Verified cut-store bytes | Pair-service P50 | First/second half median |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 60 s | 60/60 | 1 | 21,912,368 | 19,057,896 | 3,239,640 | 7.37 ms | 5.97 / 10.30 ms |
| 600 s | 600/600 | 18 | 251,359,120 | 3,323,737,104 | 34,704,960 | 46.81 ms | 25.40 / 68.08 ms |

For the 600-second run, the first/second-half mean validated archive reads per
pair were 2.64 MB and 8.44 MB. The corresponding cut-store means were 57.0 KB
and 58.6 KB per pair. Cut-store reads therefore remained near the same average
rate across the two halves, with periodic reset at rotation; validated archive
read volume increased by about 3.2 times. Pair-service median increased by
about 2.7 times. The request and completion queues stayed at depth zero, the
producer schedule lag peaked at 279 ms, sampled RSS peaked at 12.6 MiB, and
the sampler classified RSS as stable.

These byte counts show that archive verification accounts for much more
historical read volume than retained cut-store verification in this workload.
They do not time either path separately, so they do not establish that archive
reads caused the service-time increase. No storage optimization is proposed by
this result; any such change needs its own design and must preserve the current
integrity checks.

## Artifacts and verification

- [60-second raw samples](persistent-soak-60s-1pps.jsonl), SHA-256
  `8b737c9d02e4f34e4fde654acbd8c5b789a63d02dfc9ba413039f2f91fc1786e`.
- [600-second raw samples](persistent-soak-600s-1pps.jsonl), SHA-256
  `1db722437b07a44411d5924f963599e4f42ea7fcb150018199916d0fe8de513e`.
- [Machine-readable report](persistent-soak-report.json), SHA-256
  `1db85364ded5466b176a48fc33760997b2da41133fea6333d6d94ed9c9cb1e8c`.

Local verification on the exact source commit:

- Debug full build and serial CTest: 213/213 passed.
- Release full build and serial CTest: 213/213 passed.
- `tests/gro2_persistent_soak_test.py`: 5/5 passed against both Debug and
  Release fixture binaries.
- The integration test confirms nonzero cut-store bytes in a rotating fixture
  and equality between raw per-pair samples and report totals.
- `git diff --check` passed before the measurement run.

All inputs were offline and simulated. This does not establish venue behavior,
production readiness, or long-duration 7x24 stability.
