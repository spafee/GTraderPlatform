# GRO2 retained history and segment capacity sweep

## Setup

- Source revision: `3aaf7a40212757ef5d36d1b825c16d8766a4d298`.
- Fixture: Release build of `gtrader_grc2_route_outbox_v1_test` from this checkout.
- Binary SHA-256: `940c9a8e8d9e3189c9c45e880953c1349cd22a1dde8ad92a004e5e393a417895`.
- Host: macOS 25.6.0, arm64, 8 logical CPUs.
- Scenario: `route-retained-history`, offline simulation. Each sample rebuilds retained GRO2 history and measures Ready/Claim through the recovered worker, including owner submit, queue, service, fsync and Claim rotation. It also records GRO2 pread calls/bytes and fixture max RSS.
- History sizes: 256, 4,096 and 32,768 Ready/Claim pairs (514, 8,194 and 65,538 retained frames; 0.208, 3.309 and 26.477 MB).
- Archive segment capacities: 128, 1,024 and 8,192 frames. Active segment capacity is 4 frames.
- Repetitions: 100 per point for 256 and 4,096 pairs; 10 per point for 32,768 pairs. No warmup was used.

Each raw JSON report contains its source binary hash, host metadata, all measured samples, per-field nearest-rank P50/P99/P99.9, child CPU time, and elapsed time. The report files are named `history-<pairs>-segment-<frames>.json` in this directory.

## Results

Latency is in milliseconds. Read volume and RSS are median observed values across repetitions. GRO2 read bytes are accumulated during the Ready and Claim operations for one sample.

| History pairs | Archive segment frames | Runs | Ready service P50 / P99 ms | Claim service P99 ms | Claim rotation P99 ms | Equivalent pairs/s | Ready GRO2 read MB | Claim GRO2 read MB | Fixture max RSS MB (median) |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 256 | 128 | 100 | 1.919 / 2.091 | 14.589 | 7.886 | 62.88 | 1.049 | 6.049 | 9.31 |
| 256 | 1,024 | 100 | 1.681 / 1.872 | 13.061 | 6.838 | 71.03 | 1.049 | 6.049 | 9.93 |
| 256 | 8,192 | 100 | 1.786 / 1.960 | 13.652 | 7.197 | 67.19 | 1.049 | 6.049 | 12.65 |
| 4,096 | 128 | 100 | 13.649 / 14.049 | 104.039 | 63.264 | 8.68 | 16.563 | 96.028 | 20.77 |
| 4,096 | 1,024 | 100 | 9.876 / 12.132 | 83.596 | 52.801 | 11.27 | 16.563 | 96.028 | 20.73 |
| 4,096 | 8,192 | 100 | 10.069 / 10.588 | 82.121 | 52.073 | 11.12 | 16.563 | 96.028 | 24.07 |
| 32,768 | 128 | 10 | 111.569 / 112.970 | 827.489 | 509.378 | 1.07 | 132.398 | 767.871 | 104.68 |
| 32,768 | 1,024 | 10 | 78.920 / 79.335 | 624.815 | 402.215 | 1.43 | 132.398 | 767.871 | 104.58 |
| 32,768 | 8,192 | 10 | 77.826 / 78.520 | 619.769 | 399.567 | 1.44 | 132.398 | 767.871 | 107.91 |

## Findings and limits

- Increasing retained history from 256 to 32,768 pairs increased measured worker service substantially. At 32,768 pairs, Claim read about 768 MB per sample and its P99 service time was 620–827 ms across the three segment capacities.
- At 32,768 pairs, P99 Claim rotation was 400–509 ms while Claim fsync P99 was 0.265–0.281 ms, queue wait P99 was 0–0.013 ms, and owner-submit P99 was 0.001 ms. These fields show that retained-prefix/rotation work dominated this fixture's Claim service; they do not measure network latency.
- The benchmark's equivalent Ready/Claim rate fell from 62.9–71.0 pairs/s at 256 pairs to 1.07–1.44 pairs/s at 32,768 pairs. This is the inverse of measured serial worker service time for the fixture and is not a multi-worker or network throughput claim.
- For the same history size, 128-frame archive segments were slower in these measurements. The 1,024- and 8,192-frame results were closer; this single-host run is not enough to select a production segment size. Larger archive segment capacity also raises observed fixture RSS modestly in some points.
- P99.9 is the maximum observed sample for every point: the nearest-rank statistic has only 10 or 100 repetitions. In particular, the 10-run largest-history points cannot characterize rare tails. Do not treat these as reliable P99.9 estimates.
- Network duration and queue depth/backlog are not represented by this serial retained-history scenario. The separate persistent soak samples queue depth and producer schedule lag, but has bounded history/offer counts; neither fixture establishes network service or long-duration queue stability.
- These are offline fixture measurements on one macOS host. They do not exercise live venue traffic, a network path, multiple independent owners, production disk/controller behavior, Linux, crash recovery under load, or 7x24 operation. They do not establish production throughput or safety acceptance.
- A 100-run sweep at 32,768 pairs was too costly for this local run, so that tier has 10 samples. No result was published from the interrupted 100-run attempt.

## Reproduction

Build the fixture in Release mode, then run one point as follows; vary the history and segment values and use the repetition counts above:

```sh
cmake -S . -B /tmp/gro2-history-sweep-release -DCMAKE_BUILD_TYPE=Release
cmake --build /tmp/gro2-history-sweep-release --target gtrader_grc2_route_outbox_v1_test -j 8
python3 tools/benchmark_grc2_offline.py \
  --binary /tmp/gro2-history-sweep-release/gtrader_grc2_route_outbox_v1_test \
  --scenario route-retained-history --history-pairs 4096 \
  --archive-segment-frames 1024 --warmup 0 --runs 100 \
  --output /tmp/gro2-history-4096-1024.json
```
