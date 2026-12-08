# GRO2 fixed-history prefix-cost sweep

## Setup

- Revision: `c32f31115f80b3bdc327cbfc0829ce180637ca62` (same production and
  benchmark source as the joint candidate; this evidence file was added after
  the measurements).
- Platform: macOS 26.7.3, Mac14,7, 8 logical CPUs; Apple clang 21.0.0.
- Build: Release, `/tmp/gtrader-issue4-gro2-release-20261208`.
- Binary SHA-256: `ae3a549e445f9322fdf3b2a349913a23bb23e4c6a824a94e1699b905104427ea`.
- Each run seeded a fixed Ready/Unknown history, reopened it, then measured
  `healthy()` scans and Ready/Unknown appends. Each append includes the current
  full-prefix validation and durable sync. One run was made at each history
  size; this is a diagnostic sample, not a benchmark distribution.

## Commands and results

```sh
cmake --build /tmp/gtrader-issue4-gro2-release-20261208 -j6 --target gtrader_gro2_prefix_cost
/tmp/gtrader-issue4-gro2-release-20261208/gtrader_gro2_prefix_cost --fixed 1000 50
/tmp/gtrader-issue4-gro2-release-20261208/gtrader_gro2_prefix_cost --fixed 10000 50
/tmp/gtrader-issue4-gro2-release-20261208/gtrader_gro2_prefix_cost --fixed 100000 10
```

| Seed pairs | Frames | File bytes before append | Logical bytes per full-prefix scan | Reopen | Validation P50 | Ready append P50 | Ready sync P50 | Unknown append P50 | Unknown sync P50 | Samples |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1,000 | 2,000 | 808,000 | 0.808 MB | 6.305 ms | 0.087 ms | 0.142 ms | 0.024 ms | 0.143 ms | 0.023 ms | 50 |
| 10,000 | 20,000 | 8,080,000 | 8.08 MB | 48.497 ms | 0.585 ms | 1.088 ms | 0.036 ms | 1.082 ms | 0.035 ms | 50 |
| 100,000 | 200,000 | 80,800,000 | 80.8 MB | 494.951 ms | 8.061 ms | 0.059 ms | 15.706 ms | 0.060 ms | 10 |

With 50 samples, the tool's nearest-rank P99/P99.9 values are the maximum
sample; at 10 samples they are also the maximum and should not be read as tail
percentiles. This single sweep shows append and reopen cost rising with seeded
history under this fixture. The benchmark's validation-byte value is the
logical seeded file length used by the full-prefix verification, not a kernel
trace of bytes actually read from storage. It does not measure device writes,
filesystem amplification, queueing, network, worker attribution, or long-run
stability. No integrity check was disabled.
