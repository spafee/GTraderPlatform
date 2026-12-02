# Event Loop fault matrix: offline acceptance record

Status: PR #104 merged as main `7034c562267220d773e72a0f7035af3e94f78893`; exact-head push/PR and post-merge main CI passed Ubuntu/macOS Debug/Release 4/4 each. This fixture uses only simulated Gateway traffic and test-owned temporary journals.

## Change and fault contract

`OwnerDurableSimulationLoopV1::poll_gate` checks `CommitGateV1::operational()` before polling an outstanding GRC1 completion. If the Journal worker has stopped or faulted, the owner tick latches `Faulted` instead of waiting indefinitely for an ACK that cannot arrive. It does not create a verified route cut or Gateway claim.

The causal fixture now checks tenant, partition, producer and correlation mismatches at admission. Six additional CTest entries exercise fault boundaries through the actual offline adapter:

| Case | Expected owner and recovery outcome |
| --- | --- |
| GRC1 worker stopped before durable ACK | Next owner tick faults; no verified cut, reservation or claim. |
| GRO2 Outbox stopped with accepted request | Owner faults; plan remains unresolved without Ready/Unknown or claim on restart. |
| GRC1 data sync failure | Owner faults; no in-process cut/claim. A complete frame can replay one reservation on restart, still without a claim. |
| GRC1 short write | Owner faults; recovery repairs the short tail and yields no receipt, reservation or claim. |
| GRC1 durable ACK not observed before worker stop | Owner faults with no in-process cut/claim; restart replays one reserved receipt without a claim. |
| Existing Gateway stop with full report queue | Owner faults without dropping the bounded report handoff. |

The data sync case deliberately treats a fully written but unacknowledged frame as uncertain durability. Recovery may find the frame; no business route is authorized by the failed in-process ACK.

## Verification and limits

Local macOS Debug and Release full builds and CTest passed 80/80 each (105.08 s and 93.43 s respectively). Trace parser regression passed 11/11. [Exact-head push CI](https://github.com/spafee/GTraderPlatform/actions/runs/46841589974), [PR CI](https://github.com/spafee/GTraderPlatform/actions/runs/46841622169), and [post-merge main CI](https://github.com/spafee/GTraderPlatform/actions/runs/46843223445) passed Ubuntu/macOS Debug/Release 4/4 each. Linux PR Debug/Release owner/worker syscall and TID positive/negative controls passed. Independent read-only review found no clear Critical or Important defect; the GRO2 coverage boundary is recorded below.

These deterministic process-local hooks cover selected worker and storage failures. The GRO2 stop case pauses before dequeue/write; it does not cover stop after Ready durability or claim recovery. They do not establish a physical-device failure outcome, a process-kill crash matrix, concurrent routed fills, venue ACK behavior, live trading safety, or completion of Issues #73/#4/#5. The earlier transient Ingress assertion during measurement remains unexplained; this slice does not claim to resolve it.
