# Event Loop completion liveness: offline acceptance record

Status: PR #103 merged as `c7d65f84465cd374b3cdf5bf8fbf2d4a37939271`; exact-head push/PR and post-merge main CI passed Ubuntu/macOS Debug/Release 4/4 each. This is an offline Safe Mode simulation. It sends no live order, uses no trading account, and establishes no venue ACK or production SLO.

## Implemented boundary

- `InMemoryPartitionEventLoopV1` visits a fixed set of completion ports once each, then attempts one FIFO command per tick. A port `RetryLater` leaves that completion in place. `Fatal` latches the loop closed.
- `InMemoryPartitionExecutorV1::pending()` uses two bounded atomic loads and a clamp. It is approximate telemetry and never authorizes admission or Gateway work.
- `OwnerDurableSimulationLoopV1` uses preloaded descriptors and the existing Gate, GRC1 worker, GRO2 Outbox worker, simulated Gateway, report SPSC queue, Ingress owner bridge, and in-memory Projection. The old causal fixture now calls `tick()` for the normal path. Gate-issued `VerifiedRiskOmsCutV1` is the only input to `submit_fresh`; `TransportAccepted` grants no claim. The adapter reserves report queue space before taking a Gateway response and retains a cut on Outbox backpressure.
- After a simulated fill has entered the bounded report handoff, `retire_route_ports()` removes the Outbox reference so the fixture can release the source-registry lease before background Ingress recovery. Projection continues through the Event Loop.

## Local evidence

The existing owner/durable causal fixture tests wrong correlation, duplicate command, a persisted `LimitExceeded` rejection with no route cut, no claim before GRC1 ACK, GRO2 `Appended` plus `Claimed` before the simulated fill, partial fill to Risk reserved 2 / OMS executed 2 / Position 2, failed GRO2 Unknown without a claim, and Ingress replay/rejection/gap without a second economic fact. It now also publishes a classified non-economic Ingress event through the same bridge and Event Loop and verifies that Projection advances without changing Position.

The Runtime test includes deterministic A/B/C queue saturation: A's ACK is consumed on tick 3 while B remains at the FIFO head and C remains queued; B and C then commit in source order. The real adapter fixture also queues B and C while A's GRC1 worker is paused. Once the ACK is published, one `tick()` consumes it while B remains queued; A proceeds through Outbox and Gateway, then B/C durable `LimitExceeded` outcomes complete in source order. B/C are deliberately no-route rejected business commands, so this does not prove three simultaneous routed fills or parallel Gateway handoffs.

The Linux `strace -ff` owner and worker TID check is still gated in `.github/workflows/cpp.yml` for this fixture. Local macOS cannot provide that Linux result. The checked owner window includes the actual adapter `tick()` calls and excludes setup/recovery I/O. Exact-head Linux CI confirmed worker/owner TID separation, clean owner syscall windows, and rejection of injected owner `openat` in both Debug and Release.

Local macOS Debug and Release full builds each completed 75/75 CTest before the test-only allocation probe was moved to a separate translation unit (116.72 s and 115.60 s respectively). After that move, the affected owner/durable and Gateway-stop tests passed 2/2 in each mode. The trace parser regression suite completed 11/11. An independent read-only review identified four Important boundary issues and one Gateway-stop/full-queue ordering issue; all were corrected and the reviewer found no remaining Critical/Important issue.

The first PR HEAD `f9304fd` failed Ubuntu Release Build under GCC `-Werror=mismatched-new-delete`: the test-only allocation probe defined `operator new/delete` in the large fixture translation unit. The probe was moved to its own test source file; local Debug/Release affected tests passed after the change. The final HEAD `e649766c81e4291612657f7c413bba927f3da8d1` passed [push CI](https://github.com/spafee/GTraderPlatform/actions/runs/46838681269) and [PR CI](https://github.com/spafee/GTraderPlatform/actions/runs/46838691757), 4/4 each. The first run's cancelled jobs and failed Build remain historical evidence, not counted as green.

## Repeatable Release sample

Run `python3 tools/measure_owner_durable_event_loop.py --binary <Release fixture> --runs 100 --raw docs/verification/2026-12-02-event-loop-release-raw.csv.gz`. Environment: macOS 26.7.3 arm64, Darwin 25.6.0, Apple clang 21.0.0, CMake 4.4.3, Release, 100 fresh-process runs on 2026-12-02. [Compressed raw CSV](2026-12-02-event-loop-release-raw.csv.gz) includes 405,171 measured owner ticks. The fixture samples up to 4,096 early ticks per run; those ticks include the completion ports and one command attempt, predominantly while awaiting GRC1 ACK. No allocation was observed inside the instrumented `tick()` calls.

| Metric | N | P50 | P99 | P99.9 |
| --- | ---: | ---: | ---: | ---: |
| Owner tick, ns | 405,171 | 83 | 167 | 3,542 |
| GRC1 ACK wait from worker release, ns | 100 | 112,541 | 208,625 | 216,625 |
| Gateway response observation after Outbox completion, ns | 100 | 292 | 25,333 | 62,917 |
| Outbox release to fill handoff, ns | 100 | 1,205,792 | 2,686,959 | 2,693,500 |

Median fixture tick calls per wall second: 1,522,736.8. Median process CPU time / wall time: 2.564, which includes spinning test workers. These are observations of a local offline fixture; wall metrics have only 100 samples, so P99.9 is the largest observed sample rather than a stable tail estimate. The tick-call rate includes storage and recovery wall time and is not a compute-only throughput claim. Neither these samples nor the source test explain historical EMS tail latency. One earlier 20-run attempt saw an Ingress completion assertion fail without captured completion status; subsequent diagnostic builds completed 100/100 runs twice. The isolated failure is unresolved, so this record does not claim absence of flakiness.

## Remaining gates and scope

[Post-merge main CI](https://github.com/spafee/GTraderPlatform/actions/runs/46839618878) passed Ubuntu/macOS Debug/Release 4/4. This slice is integrated. The first consumer proves one simulated route plus queued durable no-route business outcomes. Multiple simultaneous routed fills, all fault permutations, a second-domain reuse count and broader Issues #73/#4/#5 remain open.
