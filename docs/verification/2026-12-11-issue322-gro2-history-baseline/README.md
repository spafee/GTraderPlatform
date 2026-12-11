# GRO2 retained history baseline for Issue #322

## Provenance and scope

- Source revision: PR head `124e6567f0231b29e39a1c8bbca0323e55aa3b53`, merged to main as `5c351d5a906f342358ee53272bfbd7603cb7aeb8`.
- Fixture: Release `gtrader_grc2_route_outbox_v1_test`.
- Binary SHA-256: `4b8342775b51434d4702caf8e70277bd10ad058006b1f88aa8f5b35f44361860`.
- Host: macOS 25.6.0, arm64, 8 logical CPUs.
- Scenario: offline `route-retained-history`; serial Ready/Claim through a recovered retained GRO2 worker.
- Matrix: 256, 4,096 and 32,768 Ready/Claim pairs crossed with archive segment capacities 128, 1,024 and 8,192 frames. Active segment capacity is 4 frames.
- Repetitions: 100 per point at 256 and 4,096 pairs; 10 at 32,768 pairs; no warmups.

Each JSON contains the raw samples, sample count, binary/source metadata, CPU and elapsed time, RSS, GRO2 reads, Ready/Claim owner submit, queue, worker service and fsync, plus Claim rotation P50/P99/P99.9. P99.9 is the maximum for these sample counts and is not a reliable rare-tail estimate, especially at 10 repetitions.

## Results

Times are milliseconds; RSS is the fixture's observed maximum. Equivalent pair throughput is derived from serial Ready+Claim worker service and is not network throughput.

| History pairs | Segment frames | Runs | Ready service P50/P99 | Claim service P50/P99/P99.9 | Claim rotation P50/P99 | Equivalent pairs/s | Claim GRO2 read MB | RSS MB |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 256 | 128 | 100 | 1.94 / 2.98 | 14.23 / 16.91 / 17.37 | 7.45 / 9.44 | 60.61 | 6.05 | 8.8 |
| 256 | 1,024 | 100 | 1.70 / 2.57 | 12.55 / 14.39 / 17.60 | 6.53 / 7.47 | 68.98 | 6.05 | 9.5 |
| 256 | 8,192 | 100 | 1.82 / 3.77 | 13.45 / 24.25 / 24.28 | 7.00 / 16.85 | 62.77 | 6.05 | 12.0 |
| 4,096 | 128 | 100 | 14.32 / 21.90 | 106.20 / 129.61 / 134.43 | 64.64 / 77.45 | 8.13 | 96.03 | 19.9 |
| 4,096 | 1,024 | 100 | 10.25 / 15.26 | 81.52 / 90.51 / 91.75 | 51.43 / 57.90 | 10.79 | 96.03 | 19.8 |
| 4,096 | 8,192 | 100 | 10.70 / 14.40 | 84.20 / 101.83 / 108.93 | 52.68 / 67.67 | 10.38 | 96.03 | 22.9 |
| 32,768 | 128 | 10 | 119.01 / 192.30 | 869.74 / 1,173.45 / 1,173.45 | 533.70 / 709.79 | 0.97 | 767.87 | 92.4 |
| 32,768 | 1,024 | 10 | 82.09 / 86.15 | 645.96 / 676.29 / 676.29 | 412.07 / 434.36 | 1.36 | 767.87 | 99.6 |
| 32,768 | 8,192 | 10 | 83.42 / 91.74 | 654.16 / 690.46 / 690.46 | 418.28 / 451.24 | 1.34 | 767.87 | 102.8 |

Larger retained history raised worker service and read volume. At 32,768 pairs Claim read about 768 MB per sample; 1,024- and 8,192-frame segments had similar service in this run, while 128-frame segments were slower. This single-host baseline does not select a production segment size.

## Limits and remaining Issue #322 evidence

This fixture exercises retained archive reads, active WAL appends, fsync, worker queue timing and rotation, but does not independently time archive hashing or cut-store validation. It is serial, has no offered-load backlog, and does not measure a multi-owner queue, network or venue path. It does not test process crashes during the benchmark. The paired persistent soak reports queue depth, schedule lag, sampled RSS and frame writes separately. Neither fixture alone proves integrity equivalence under faults or long-running production behavior. Treat this matrix as a current-source baseline, not completion of the Issue #322 performance acceptance.

## Reproduction

```sh
cmake -S . -B /tmp/issue322-gro2-release -DCMAKE_BUILD_TYPE=Release
cmake --build /tmp/issue322-gro2-release --target gtrader_grc2_route_outbox_v1_test --parallel 2
python3 -B tools/benchmark_grc2_offline.py \
  --binary /tmp/issue322-gro2-release/gtrader_grc2_route_outbox_v1_test \
  --scenario route-retained-history --history-pairs 4096 \
  --archive-segment-frames 1024 --warmup 0 --runs 100 \
  --output /tmp/issue322-history-4096-segment-1024.json
```

Repeat for all nine size/capacity combinations; choose 10 runs for 32,768 pairs and 100 runs for the other sizes to match this matrix. SHA-256 checksums for the reports are in `SHA256SUMS.txt`.
