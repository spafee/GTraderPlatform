# Event Loop completion liveness: offline acceptance record

Status: local validation passed; exact-head and post-merge CI pending. This is an offline Safe Mode simulation. It sends no live order, uses no trading account, and establishes no venue ACK or production SLO.

## Implemented boundary

- `InMemoryPartitionEventLoopV1` visits a fixed set of completion ports once each, then attempts one FIFO command per tick. A port `RetryLater` leaves that completion in place. `Fatal` latches the loop closed.
- `InMemoryPartitionExecutorV1::pending()` uses two bounded atomic loads and a clamp. It is approximate telemetry and never authorizes admission or Gateway work.
- `OwnerDurableSimulationLoopV1` uses preloaded descriptors and the existing Gate, GRC1 worker, GRO2 Outbox worker, simulated Gateway, report SPSC queue, Ingress owner bridge, and in-memory Projection. The old causal fixture now calls `tick()` for the normal path. Gate-issued `VerifiedRiskOmsCutV1` is the only input to `submit_fresh`; `TransportAccepted` grants no claim. The adapter reserves report queue space before taking a Gateway response and retains a cut on Outbox backpressure.
- After a simulated fill has entered the bounded report handoff, `retire_route_ports()` removes the Outbox reference so the fixture can release the source-registry lease before background Ingress recovery. Projection continues through the Event Loop.

## Local evidence

The existing owner/durable causal fixture tests wrong correlation, duplicate command, a persisted `LimitExceeded` rejection with no route cut, no claim before GRC1 ACK, GRO2 `Appended` plus `Claimed` before the simulated fill, partial fill to Risk reserved 2 / OMS executed 2 / Position 2, failed GRO2 Unknown without a claim, and Ingress replay/rejection/gap without a second economic fact. It now also publishes a classified non-economic Ingress event through the same bridge and Event Loop and verifies that Projection advances without changing Position.

The Runtime test includes deterministic A/B/C queue saturation: A's ACK is consumed on tick 3 while B remains at the FIFO head and C remains queued; B and C then commit in source order. The real adapter fixture also queues B and C while A's GRC1 worker is paused. Once the ACK is published, one `tick()` consumes it while B remains queued; A proceeds through Outbox and Gateway, then B/C durable `LimitExceeded` outcomes complete in source order. B/C are deliberately no-route rejected business commands, so this does not prove three simultaneous routed fills or parallel Gateway handoffs.

The Linux `strace -ff` owner and worker TID check is still gated in `.github/workflows/cpp.yml` for this fixture. Local macOS cannot provide that Linux result. The checked owner window includes the actual adapter `tick()` calls and excludes setup/recovery I/O. Exact-head CI and injected-open positive controls must be read from the new PR before integration.

Local macOS Debug and Release full builds succeeded and each CTest completed 75/75 on the final source snapshot (116.72 s and 115.60 s respectively). The trace parser regression suite completed 11/11. An independent read-only review identified four Important boundary issues and one Gateway-stop/full-queue ordering issue; all were corrected and the reviewer found no remaining Critical/Important issue. The new Gateway-stop CTest passed in both build modes.

## Repeatable Release sample

Run `python3 tools/measure_owner_durable_event_loop.py --binary <Release fixture> --runs 100 --raw docs/verification/2026-12-02-event-loop-release-raw.csv.gz`. Environment: macOS 26.7.3 arm64, Darwin 25.6.0, Apple clang 21.0.0, CMake 4.4.3, Release, 100 fresh-process runs on 2026-12-02. [Compressed raw CSV](2026-12-02-event-loop-release-raw.csv.gz) includes 346,698 measured owner ticks. The fixture samples up to 4,096 early ticks per run; those ticks include the completion ports and one command attempt, predominantly while awaiting GRC1 ACK. No allocation was observed inside the instrumented `tick()` calls.

| Metric | N | P50 | P99 | P99.9 |
| --- | ---: | ---: | ---: | ---: |
| Owner tick, ns | 346,698 | 83 | 209 | 5,333 |
| GRC1 ACK wait from worker release, ns | 100 | 122,292 | 201,958 | 207,459 |
| Gateway response observation after Outbox completion, ns | 100 | 708 | 75,000 | 85,375 |
| Outbox release to fill handoff, ns | 100 | 1,299,042 | 3,545,500 | 4,186,708 |

Median fixture tick calls per wall second: 958,225.3. Median process CPU time / wall time: 2.287, which includes spinning test workers. These are observations of a local offline fixture; wall metrics have only 100 samples, so P99.9 is the largest observed sample rather than a stable tail estimate. The tick-call rate includes storage and recovery wall time and is not a compute-only throughput claim. Neither these samples nor the source test explain historical EMS tail latency. One earlier 20-run attempt saw an Ingress completion assertion fail without captured completion status; a subsequent diagnostic build completed 100/100 runs. The isolated failure is unresolved, so this record does not claim absence of flakiness.

## Remaining gates and scope

Exact-head Ubuntu/macOS Debug/Release CI, Linux trace positive/negative controls and post-merge main CI must be recorded before this slice is called integrated. The first consumer proves one simulated route plus queued durable no-route business outcomes. Multiple simultaneous routed fills, all fault permutations, a second-domain reuse count and broader Issues #73/#4/#5 remain open.
