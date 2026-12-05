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

- [ ] Define `PartitionKeyV1` with tenant and partition, fixed-capacity
  `InMemoryPartitionSchedulerV1`, and caller-owned `PartitionVisitV1` samples
  carrying the key and original event-loop result. Use an explicit
  `register_loop`, `run` with a writable sample span, and `request_stop` by key.
  Distinguish invalid configuration, wrong owner, busy recursion, duplicate,
  attached, full and sealed registrations where they apply. Keep attach and
  scheduled execution entry points private to the existing loop and scheduler.
- [ ] Exercise two real executor/loop pairs in the Runtime test. Verify visit
  order with one sample slot, cursor preservation with an empty span, and
  maximum one visit per slot even with spare output capacity. Use retained
  sequence values and callbacks to assert progress when another partition is
  full, idle, faulted or waiting for a completion.
- [ ] Add negative cases for another owner, duplicate key, a second scheduler,
  oversized registration, unbound loop, callback recursion, and direct
  ticking and stopping of an attached loop. Verify graceful drain with an
  outstanding completion and the difference between the original terminal
  result and later terminal samples.
- [ ] Run the new target to show the missing API or a failing expectation.
  Implement the registry, lifecycle checks and bounded rotation. Use the
  construction thread as immutable scheduler owner. Clear attachment only
  on that owner after all registered loops remain valid through destruction.
- [ ] Run the new target alongside partition executor, event loop and
  hot-path Runtime tests. Build and install the Runtime SDK and verify that
  its scheduler header and library are consumable.

## Task 2 — Causal execution integration and evidence

Modify `owner_causal_execution_loop_v1.hpp/.cpp` and
`tests/grc2_route_outbox_v1_test.cpp`. Keep current direct entry points for
existing callers who do not register the loop with a scheduler.

- [ ] Add a regression in the existing causal GRC2 route flow to call
  `register_with(InMemoryPartitionSchedulerV1&)` after the normal owner bind.
  Add a second ready partition on that scheduler. Use a small visit budget
  and check both partitions' progress, including during GRC2 storage waits.
  Check wrong executor vs. recovered stream identity, fill, rejection, replay
  and stop with pending work. Assert the same durability and economic
  boundaries the current causal fixture verifies.
- [ ] Implement registration after the current bind and the stream/executor
  identity check. Route the fixture's lifecycle and ticks via scheduler
  operations, and preserve the existing test's failure and restart cases.
- [ ] Run the causal tests and the installed SDK consumer. Capture Linux
  owner syscall trace for the actual scheduled path and the existing worker
  and injected-I/O controls. Record fixed-load throughput, per-partition
  P50/P99/P99.9, maximum wait and completion rate, with worker and transport
  measurements reported independently. Verify exact-head four-matrix CI
  and main after merge under the existing delivery rules.
