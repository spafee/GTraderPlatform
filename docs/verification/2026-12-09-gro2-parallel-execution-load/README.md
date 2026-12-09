# GRO2 Parallel Execution Load Check

## Scope

This offline benchmark runs two independent Host group processes at the same time. Each process creates its own temporary route directory, WALs, Execution owner thread, Strategy owner thread, and persistent workers. It runs the existing fixed Execution, hot Strategy, and cold Strategy workload in baseline and paused-storage conditions. The benchmark accepts a paired trial only when the measured monotonic-clock workload windows overlap.

This checks concurrent load across isolated Execution fixtures. It does not measure two Execution owners registered in one shared Host group, nor does it make claims about live CTP or exchange behavior.

## Environment and evidence

- Host: Apple M2, arm64, macOS; filesystem: APFS
- Build: AppleClang 21.0.0, Release
- Source: `78279c9180f66f9d6810f38557f6014b193e0323`
- Fixture SHA-256: `932d0c749e1a5e5465bc22fc0f67d11e382212df9cd1c0af0eb4180fa06d17fa`
- Two warmup pairs and 12 measured pairs per condition; each pair ran two independent Host groups
- Raw trial data: [parallel-execution-load.json](parallel-execution-load.json)

The smallest observed overlap between the two Execution workload windows was **15.55 ms** in baseline and **19.36 ms** while storage was paused. Across every paused lane, all 64 hot and 8 cold Strategy commands completed during the Execution pause. Both lanes completed their fixed Execution workload and reported the expected four fill lots.

| Condition | Execution completions | Hot Strategy completions | Cold Strategy completions | Execution completion latency P99 | Producer backpressure |
| --- | ---: | ---: | ---: | ---: | --- |
| Baseline | 48 | 1,536 | 192 | 5.71 ms | Hot Strategy only |
| Storage paused | 48 | 1,536 | 192 | 23.39 ms | Hot Strategy only |

Counts combine both lanes across 12 measured pairs. The fixture deliberately uses a bounded queue of two and owner visit budget of one. Timing values are local offline fixture measurements, not service-level guarantees.

## Reproduce

```sh
python3 -B tools/benchmark_trading_host_group.py \
  --binary /path/to/gtrader_grc2_route_outbox_v1_test \
  --warmup 2 --runs 12 --execution-lanes 2 \
  --source-revision 78279c9180f66f9d6810f38557f6014b193e0323 \
  --compiler AppleClang-21.0.0 --build-type Release \
  --cpu-model 'Apple M2 arm64' --filesystem APFS \
  --output /path/to/parallel-execution-load.json
```

The output path must not already exist. Each process reports absolute `steady_clock` workload boundaries; the runner checks their intersection before summarizing throughput.
