# Same Host Group Parallel Execution Partition Check

## Scope

This offline check starts one process and one `TradingApplicationHostGroupV1` with two independent owner threads. Each owner registers its own `InMemoryPartitionExecutorV1` and event loop, on partition keys `(1, 7)` and `(1, 10)`. The controller submits 64 ordered commands to each partition. The fixture records each successful submission and owner-side command completion, then requires the two measured windows to overlap, at least one cross-partition command submit-to-completion interval pair to overlap, and the `std::thread::id` tokens to differ. The tokens identify threads within each trial; they are not portable OS thread identifiers.

This establishes parallel scheduling and command processing for independent Runtime Execution partitions in one Host group. It does not exercise separate GRC1/GRC2 WALs, Risk/OMS state, Gateway claims, or durable causal route recovery. The prior report in [parallel-execution-load.json](parallel-execution-load.json) remains historical evidence for two independent Host groups with those persistent routes; its process-level overlap is not evidence for this same-group requirement. End-to-end durable Execution partition concurrency still needs its own fixture before making that broader claim.

## Environment and evidence

- Host: Apple M2, arm64, macOS 15.6; APFS
- Build: AppleClang 21.0.0, Debug
- Source revision: `2f7e927ff2bed14ac01577c88de7d5e2ff23025d` plus the current worktree changes
- Fixture SHA-256: `05ec2b3bb63151051dacb301ba253245b17e32af44579eefe1fa96462af06186`
- Two warmup trials and 12 measured trials
- Raw trial data: [same-hostgroup-parallel-execution.json](same-hostgroup-parallel-execution.json)

Each partition completed 768 commands across the 12 measured trials. Every trial had at least 1,949 overlapping cross-partition command intervals. The measured execution-window overlap was 24.417–213.542 microseconds (median 48.208 microseconds). Throughput is reported using the combined Host-group trial windows; these local Debug measurements are fixture observations, not production capacity or latency guarantees.

## Reproduce

```sh
python3 -B tools/benchmark_trading_host_group.py \
  --binary /path/to/gtrader_grc2_route_outbox_v1_test \
  --warmup 2 --runs 12 --parallel-execution-partitions \
  --source-revision "$(git rev-parse HEAD)" \
  --compiler 'AppleClang 21.0.0' --build-type Debug \
  --cpu-model 'Apple M2 arm64' --filesystem APFS \
  --output /path/to/same-hostgroup-parallel-execution.json
```

The output path must not already exist. Every trial rejects missing commands, repeated partition keys, reused owner threads, invalid measurement windows, or a zero/nonmatching overlap value.
