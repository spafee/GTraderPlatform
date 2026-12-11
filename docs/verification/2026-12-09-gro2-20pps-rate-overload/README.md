# GRO2 20 pairs/s single-producer overload comparison

## Purpose

Compare 64-frame and 256-frame active GRO2 segments under the same 20-pairs/s schedule target. This extends the 10-pairs/s geometry runs recorded in Issue #4 and checks whether their latency/read-volume trade-off repeats at a higher target rate.

## Setup

- Source commit: `e2cb0e6bdc72a78c98b0bd808f48908735efbf50`
- Release fixture SHA-256: `74718d3142d60e0b139334c38ad3182774f0e8ece7d0c442c57ec2d26bf3a5c1`
- Host: macOS 26.7.3, arm64, 8 logical CPUs
- Compiler: Apple clang 21.0.0 (`clang-2100.1.1.101`)
- Target schedule: 20 Ready/Claim pairs per second
- Archive segment: 1 frame
- Active segments: 64 and 256 frames
- Target windows: 30 and 60 seconds; 600 and 1,200 pairs per run
- 30-second order: 256, 64, then the repeat in reverse order (64, 256)

The production command was `python3 -B tools/gro2_persistent_soak.py --binary <fixture> --output-dir <new-dir> --durations 30 60 --rate 20 --active-segment-frames <64-or-256> --sample-interval 0.25 --build-type Release --revision e2cb0e6bdc72a78c98b0bd808f48908735efbf50`. The two short repeats called the same `run_trial` implementation once per geometry so their order could be reversed without rerunning the 60-second window.

## Results

| Active frames | Target window | Pairs | Wall time to finish | Completed pairs/s | Service P50 / P99 | Final schedule lag | Rotations | GRO2 bytes read |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 256 | 30 s | 600 | 50.255 s | 11.939 | 38.50 / 71.50 ms | 20.305 s | 4 | 829,297,088 |
| 64 | 30 s | 600 | 56.825 s | 10.559 | 45.74 / 88.05 ms | 26.875 s | 18 | 251,359,120 |
| 256 | 30 s repeat | 600 | 50.589 s | 11.860 | 39.17 / 71.68 ms | 20.639 s | 4 | 829,297,088 |
| 64 | 30 s repeat | 600 | 56.487 s | 10.622 | 46.15 / 88.08 ms | 26.537 s | 18 | 251,359,120 |
| 256 | 60 s | 1,200 | 182.257 s | 6.584 | 72.33 / 141.42 ms | 122.307 s | 9 | 1,705,639,648 |
| 64 | 60 s | 1,200 | 210.292 s | 5.706 | 89.90 / 184.17 ms | 150.342 s | 37 | 549,299,840 |

The reversed-order 30-second repeats closely match the first samples: P99 differed by under 0.2% for each geometry, and completed throughput differed by under 0.8%. At both windows, 256 frames reduced P99 service time and schedule lag, while reading about 3.1–3.3 times as many GRO2 bytes and rotating less often. Both geometries showed substantially higher service time in the second half and neither sustained the 20-pairs/s target.

## Scope and limits

The fixture runs one producer and waits for each Ready/Claim pair to finish before submitting the next. The 20-pairs/s value is a schedule target, not concurrent in-flight load. Queue depths are sampled after completed pairs, so their zero values do not establish a zero peak during the pair. This evidence covers a single macOS host and a bounded offline simulation only. It does not prove high-concurrency capacity, multi-host fencing/HA, 7x24-hour stability, or production venue behavior. The process order is controlled for the short repeat, but the 60-second capacity runs were not repeated.

`manifest.json` contains each trial summary and SHA-256 for the raw JSONL files. It omits the machine hostname. The JSONL files preserve the individual route and RSS/disk-counter observations.
