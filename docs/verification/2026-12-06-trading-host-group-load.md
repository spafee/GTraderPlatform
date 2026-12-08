# Offline Trading Application Host group load

[Issue #5](https://github.com/spafee/GTraderPlatform/issues/5) calls for per-partition burst, fairness, and backpressure evidence through the installed Runtime. The fixture uses the existing in-process Host group with two owner threads and one submission thread. The Execution owner handles one simulated fill and one stale-revision command. The Strategy owner alternates visits to hot and cold partitions with a budget of one. The producer offers eight hot quotes per cold quote, for 64 hot and eight cold quotes per trial. Each command queue has two slots.

Each pair runs on fresh temporary journals under `/tmp`. One trial lets storage run normally. The other pauses the existing Execution storage worker before dispatching the two Execution commands. The fixture observes Execution backpressure and holds the pause until both Strategy partitions finish. It requires all 72 Strategy decisions to overlap the accepted interval of at least one Execution command during that trial. The baseline reports its measured overlap, which depends on thread scheduling.

After the measurement, each trial verifies the two Strategy journal prefixes, recovers the exact fill and four-lot position, and resubmits both Execution commands through the existing restart harness. Replay preserves the outcome without another Gateway claim. The Execution commands use historical fixture candidates. The hot and cold quotes provide independent Strategy load.

## Reproduce

Build the `gtrader_grc2_route_outbox_v1_test` target against the installed Runtime. Use the installed consumer configuration in the [CI workflow](../../.github/workflows/cpp.yml) for the desired build type.

```sh
python3 -B tools/benchmark_trading_host_group.py \
  --binary build-runtime-consumer/gtrader_grc2_route_outbox_v1_test \
  --warmup 2 --runs 512 --source-revision "$(git rev-parse HEAD)" \
  --build-type Release --compiler 'Apple clang 21.0.0' \
  --cpu-model 'Apple M2' --filesystem APFS --output /tmp/host-group-load.json
```

Set the build and hardware fields to the environment used for the run. The sampler alternates condition order and keeps individual trials, binary SHA-256, and host metadata. It publishes a fresh report only after every trial and its recovery assertions succeed.

## Retained route publication

Run `ctest --test-dir build-runtime-consumer -R '^trading_application_host_group_retained_gro2_backpressure_v1$' --output-on-failure` to exercise the same hot and cold Strategy load with a different Execution pause. The storage Worker has written Unknown to its first retained successor before the pause. The Gateway consumer is also paused so the test can observe whether a claim becomes visible early.

While the Worker is paused, the Execution owner reports backpressure with the original Ingress cut, a four-lot reservation and no position. Both Strategy partitions finish all 72 decisions while the Gateway queue remains empty. After release and drain, the Gateway has consumed exactly one claim and the cut store still holds the bytes observed during the pause. A fresh recovery verifies those retained offsets, one fill and the four-lot position. Resubmitting the commands preserves the recovered outcome.

## Read the report

- `dispatch_wait_ns` runs from the start of the successful submission attempt through the Owner callback that first observes dispatch. It includes queueing, the dispatch tick, and callback observation.
- `completion_ns` runs from the same start to the Owner callback that observes the logical completion. `post_dispatch_ns` is the difference between the two observation times. It includes asynchronous worker work and any intervening scheduling. The Execution Gateway is an in-process simulation.
- `execution_pause_ns` starts after the controller observes the storage pause and ends immediately before the controller releases it.
- `command_queue_high_water` is the largest approximate executor occupancy sampled after accepted submissions. Producer backpressure counts submission attempts, and Owner backpressure counts visits that report a blocked command.
- `max_visit_gap_rounds` counts Owner visits between consecutive visits of one partition. A gap of two means one visit to the other Strategy partition occurred in between.
- `completions_per_second` uses the same group window for all partitions, from the earliest accepted attempt to the final observed completion. `active_window_completions_per_second` uses each partition's own window. Throughput divides total completions by summed measured time across trials. Latency percentiles use nearest rank across the pooled command samples.

512 pairs provide 1,024 Execution completions per condition. With the default 20 pairs, Execution has 40 samples per condition and its P99 and P99.9 both select the maximum. Measurements describe the specified offline journals and workload.
