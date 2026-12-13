# GRO2 retained-history cost attribution — Issue #322

## Provenance and scope

- Source base: main commit `cf26149cece077d492331c4e58587574baa90ca7`; instrumentation and benchmark parser are the uncommitted changes in the associated candidate PR.
- Fixture: Release `gtrader_grc2_route_outbox_v1_test`, built on macOS 25.6.0 arm64 (8 logical CPUs).
- Benchmark schema: `gtrader-grc2-retained-route-history-benchmark-v5`.
- Scenario: offline retained-history recovery, serial Ready/Claim through one GRO2 worker.
- Matrix: 256, 4,096 and 32,768 Ready/Claim pairs crossed with archive segment capacities 128, 1,024 and 8,192 frames. Active segment capacity remains 4 frames.
- Repetitions: 100 per point for 256 and 4,096 pairs; 10 per point for 32,768 pairs. No warmups. All nine raw JSON files include binary SHA-256, per-sample values, host and run metadata.

## Measurement definitions

- `archive_validation_ns` times the complete `read_archive_file` operation. It includes open/identity/lock/read/snapshot checks, the supplied content callback and record visit; it is an inclusive interval, not additive with the hash interval.
- `archive_hash_ns` times only SHA-256 over each archived segment's bytes. It is a subset of archive validation time.
- `cut_store_verify_ns` times `custodied_file_matches` for an already opened continuation cut store, including custody/path checks and byte comparison.
- These timers and counters are compiled only for metrics test fixtures. In a metrics-enabled run, `steady_clock` reads and atomic aggregation add measurement overhead; compare its service timings with the prior v4 baseline as diagnostic, not as an uninstrumented performance win/regression claim.

## Claim phase P50

Times are milliseconds. Archive validation includes SHA-256 and content visits, so do not add the columns.

| History pairs | Segment frames | Runs | Archive validation | SHA-256 | Cut-store verification |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 256 | 128 | 100 | 9.437 | 2.595 | 0.070 |
| 256 | 1,024 | 100 | 8.056 | 2.588 | 0.070 |
| 256 | 8,192 | 100 | 7.721 | 2.543 | 0.069 |
| 4,096 | 128 | 100 | 97.520 | 41.017 | 0.081 |
| 4,096 | 1,024 | 100 | 75.064 | 40.537 | 0.078 |
| 4,096 | 8,192 | 100 | 77.508 | 40.536 | 0.085 |
| 32,768 | 128 | 10 | 803.303 | 326.946 | 0.095 |
| 32,768 | 1,024 | 10 | 615.647 | 323.411 | 0.097 |
| 32,768 | 8,192 | 10 | 611.573 | 323.937 | 0.105 |

The larger history increases both inclusive archive validation and hash time substantially. Cut-store byte verification remains small for this fixture. The 10-run largest-history P99/P99.9 values equal or approximate observed maxima and do not characterize rare tails. This single-host serial fixture does not cover concurrent owners, queue saturation or process crashes under load.

## Reproduction

```sh
cmake -S . -B /tmp/issue322-gro2-attribution -DCMAKE_BUILD_TYPE=Release
cmake --build /tmp/issue322-gro2-attribution --target gtrader_grc2_route_outbox_v1_test --parallel 2
python3 -B tools/benchmark_grc2_offline.py \
  --binary /tmp/issue322-gro2-attribution/gtrader_grc2_route_outbox_v1_test \
  --scenario route-retained-history --history-pairs 4096 \
  --archive-segment-frames 1024 --warmup 0 --runs 100 \
  --output /tmp/issue322-history-4096-segment-1024.json
```

Repeat for all nine history/segment combinations using the run counts above. `SHA256SUMS.txt` contains hashes for every raw JSON report.

## Remaining Issue #322 evidence

This adds archive/hash/cut-store timing attribution but does not establish crash-under-load integrity equivalence, a multi-owner queue result, or cross-domain reuse of Segmented Journal, Verified Checkpoint, Trusted Manifest and Recovery/Replay. Those acceptance items remain open.
