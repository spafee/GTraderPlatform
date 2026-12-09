# Runtime partition scheduler implementation plan

> Use the executing-plans and test-driven-development workflows. Keep the
> scheduler and causal integration independently verifiable.

**Goal** — One Runtime owner advances multiple registered event loops with a
fixed visit budget, fair progress and per-partition lifecycle and fault results.

**Architecture** — Wrap the existing event loop. Keep its executor, commands and
completion polling authoritative and borrow its lifetime. The causal execution
owner registers its internal loop through its existing application boundary.

**Tech stack** — C++20, CMake, CTest, embedded and installed Runtime SDK.

**Spec** — [Single-owner Runtime partition scheduler](../specs/2026-12-05-runtime-partition-scheduler-design.md).

## Task 1 — Runtime registry and bounded rounds

Add `runtime/include/gtrader/runtime/in_memory_partition_scheduler_v1.hpp`,
`runtime/src/in_memory_partition_scheduler_v1.cpp` and the matching Runtime
test. Add the library, install header and test entries in `runtime/CMakeLists.txt`.

- [x] Define `PartitionKeyV1` with tenant and partition, fixed-capacity
  `InMemoryPartitionSchedulerV1`, and caller-owned `PartitionVisitV1` samples
  carrying the key and original event-loop result. Use an explicit
  `register_loop`, `run` with a writable sample span, and `request_stop` by key.
  Distinguish invalid configuration, wrong owner, busy recursion, duplicate,
  attached, full and sealed registrations where they apply. Keep attach and
  scheduled execution entry points private to the existing loop and scheduler.
- [x] Exercise two real executor/loop pairs in the Runtime test. Verify visit
  order with one sample slot, cursor preservation with an empty span, and
  maximum one visit per slot even with spare output capacity. Use retained
  sequence values and callbacks to assert progress when another partition is
  full, idle, faulted or waiting for a completion.
- [x] Add negative cases for another owner, duplicate key, a second scheduler,
  oversized registration, unbound loop, callback recursion, and direct
  ticking and stopping of an attached loop. Verify graceful drain with an
  outstanding completion and the difference between the original terminal
  result and later terminal samples.
- [x] Run the new target to show the missing API or a failing expectation.
  Implement the registry, lifecycle checks and bounded rotation. Use the
  construction thread as immutable scheduler owner. Clear attachment only
  on that owner after all registered loops remain valid through destruction.
- [x] Run the new target alongside partition executor, event loop and
  hot-path Runtime tests. Build and install the Runtime SDK and verify that
  its scheduler header and library are consumable.

## Task 2 — Causal execution integration and evidence

Modify `owner_causal_execution_loop_v1.hpp/.cpp` and
`tests/grc2_route_outbox_v1_test.cpp`. Keep current direct entry points for
existing callers who do not register the loop with a scheduler.

- [x] Add a regression in the existing causal GRC2 route flow to call
  `register_with(InMemoryPartitionSchedulerV1&)` after the normal owner bind.
  Add a second ready partition on that scheduler. Use a small visit budget
  and check both partitions' progress, including during GRC2 storage waits.
  Check wrong executor vs. recovered stream identity, fill, rejection, replay
  and stop with pending work. Assert the same durability and economic
  boundaries the current causal fixture verifies.
- [x] Implement registration after the current bind and the stream/executor
  identity check. Route the fixture's lifecycle and ticks via scheduler
  operations, and preserve the existing test's failure and restart cases.
- [x] Run the causal tests and the installed SDK consumer.
- [x] Record fixed-load throughput, per-partition P50/P99/P99.9, maximum wait
  and completion rate for the in-memory scheduler.
- [x] Capture the Linux owner syscall trace for the actual scheduled path and
  the worker and injected-I/O controls. Verify exact-head four-matrix CI and
  main after merge under the existing delivery rules. Exact head
  `086bd500c3a9bcd3ac175c550c26f667fc3c1afe` passed push and PR Ubuntu/macOS
  Debug/Release matrices (4/4 each); both Ubuntu configurations passed the
  scheduled causal-owner trace, worker-sync proof and injected owner-I/O
  controls. The post-merge main commit `ef8bc0b74700d73790c3eca7fcd109bf95a30e57`
  also passed all four configurations. See [PR #244](https://github.com/spafee/GTraderPlatform/pull/244),
  [push CI](https://github.com/spafee/GTraderPlatform/actions/runs/47515836960),
  [PR CI](https://github.com/spafee/GTraderPlatform/actions/runs/47515841042)
  and [post-merge main CI](https://github.com/spafee/GTraderPlatform/actions/runs/47518882450).

## Offline scheduler measurement

### Independent Execution partition concurrency, 2026-12-09

Clean-rebuilt the current checkout's `gtrader_grc2_route_outbox_v1_test` Debug
target and ran its `owner-loop-parallel-execution-load` scenario for two
warmups and twelve measured trials. Each trial used two independent Execution
owners for partitions 7 and 10, with 64 accepted/completed commands per
partition. Both owners ran on distinct worker threads, all twelve measured
trials had overlapping Execution windows and overlapping command intervals,
and the measured window overlap ranged from 28.0 to 55.8 microseconds. The
complete per-trial timing, binary SHA-256 and exact source revision are in
[`2026-12-09-independent-execution-partition-parallelism.json`](../../verification/2026-12-09-independent-execution-partition-parallelism.json),
which records the clean rebuild from source revision `9996d96941cecdb0bf2a24faf9f01731e5b430e6`. This confirms real same-host parallel execution for the bounded fixture; it does not measure durable multi-partition storage throughput or longer-duration contention.

Local AppleClang 21 arm64, C++20 with `-O3 -DNDEBUG`, one owner and eight
partitions, 1024 slots per executor, three visits per run. Each of 40,000
batches offered one command to each hot partition and, every 64th batch, one
command to each cold partition. The owner ran three scheduler calls after each
batch. The loop used one empty completion port, preallocated timing buffers,
and no disk or network operations. One warmup process preceded the measured
process. The run completed 162,500 of 162,500 commands in 30.58 ms, or
5.31 million commands per second including submission and timing. Each
partition was visited within three scheduler calls.

Times in microseconds. Enqueue wait runs from the attempted submission to
command commit. Visit intervals use the sample observations immediately
after each scheduler call and include the rest of that call's visits.

| Partition | Completed / offered | Enqueue wait P50 / P99 / P99.9 | Max wait | Visit interval P50 / P99 / P99.9 | Max interval |
| --- | ---: | ---: | ---: | ---: | ---: |
| 1 | 40,000 / 40,000 | 0.250 / 0.917 / 22.625 | 154.916 | 0.375 / 1.625 / 43.750 | 383.625 |
| 2 | 40,000 / 40,000 | 0.209 / 0.875 / 12.334 | 382.459 | 0.375 / 1.667 / 43.583 | 383.708 |
| 3 | 40,000 / 40,000 | 0.208 / 0.750 / 18.917 | 383.250 | 0.375 / 1.583 / 43.792 | 383.833 |
| 4 | 40,000 / 40,000 | 0.167 / 0.791 / 18.666 | 383.833 | 0.375 / 1.750 / 44.083 | 384.209 |
| 5 | 625 / 625 | 0.417 / 6.916 / 47.209 | 47.209 | 0.375 / 1.709 / 44.166 | 384.250 |
| 6 | 625 / 625 | 0.416 / 6.875 / 22.375 | 22.375 | 0.375 / 1.625 / 43.500 | 384.417 |
| 7 | 625 / 625 | 0.458 / 9.500 / 107.041 | 107.041 | 0.375 / 1.791 / 42.541 | 384.708 |
| 8 | 625 / 625 | 0.458 / 9.541 / 107.167 | 107.167 | 0.375 / 1.709 / 43.583 | 384.708 |
