# Dual Execution Durable Parallel Verification

## Scope and revision

This is an offline simulated validation of two independent Execution partitions,
`(1,7)` and `(1,10)`, registered in one `TradingApplicationHostGroupV1`.
No venue connection or live order was used. The source revision locally tested
is `14d8e49824f69082a88568ecccab075484927839` plus the uncommitted changes
listed in the pull request diff; CI evidence for that earlier revision does not
yet cover these changes. The final pushed commit must replace this revision
field and trigger exact-head CI.

## Host and binaries

- Host: macOS 15.6, arm64 (`Darwin 25.6.0`)
- Compiler: Apple Clang 21.0.0
- Language/build: C++20, CMake Debug and Release
- Debug scenario binary SHA-256: `56b3bff21e95732645702c4bfbcc8e1fd50108ca258794b266517e5a340f1c52`
- Release scenario binary SHA-256: `711f457f175d7f5121dbcac94c5c89df59a2827c3cdf64a1c71e794c2db145dd`

## Concurrency observation

A direct Debug scenario run emitted:

```json
{"dual_execution_owners":2,"same_host_group":true,"window_overlap_ns":6431750,"partition_7_position":4,"partition_10_position":4,"slow_partition_reserved_while_pending":4,"partition_7_window_ns":[1400401673817333,1400401680251791],"partition_7_thread":8436180943539470855,"partition_10_window_ns":[1400401673820041,1400401682727208],"partition_10_thread":6698138231025910259}
```

The owner-side command windows overlapped by 6,431,750 ns and ran on distinct
threads. While partition 10 was held after durable Unknown publication,
partition 7 completed; partition 10 retained reservation 4 and Position 0.
Both partitions then completed with Position 4.

## Durable isolation and recovery

Each partition has a distinct source registry and single-source manifest, source
identity, Ingress WAL, GRC1/GRC2 journals and anchor, route evidence, GRO2 WAL,
Risk/OMS state, storage worker, and simulated Gateway queue. Shared market
reference evidence is immutable. The scenario uses distinct command, execution,
reservation and plan IDs (plans 86 and 87; executions 602 and 1602).

After stopping both owners, recovery independently reconstructed one fill,
Position 4, the matching GRO2 Ready and Unknown records, and exactly one Gateway
handoff for each partition. Recovery made no additional Gateway claim and did
not retry Unknown.

## Verification results

- Focused dual Execution CTest: 10 consecutive Debug passes.
- Full Debug CTest: 214/214 passed.
- Full Release CTest: 214/214 passed (151.71 seconds).
- `git diff --check`: passed before documentation updates; rerun before commit.
- Exact-head GitHub CI: pending until this change is committed and pushed. Earlier
  PR checks were green on the prior head for Ubuntu Debug/Release; both macOS
  Debug/Release jobs were queued. They are not evidence for this source change.

## Limits

These results establish the simulated durable route path and its local recovery
behavior. They do not establish venue connectivity, exchange acceptance, live
trading safety, or production deployment behavior.
