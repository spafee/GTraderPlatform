# Owner/durable boundary offline acceptance (2026-12-02)

Related: [Issue #73](https://github.com/spafee/GTraderPlatform/issues/73), [PR #101](https://github.com/spafee/GTraderPlatform/pull/101), [design](../superpowers/specs/2026-11-29-owner-durable-boundary-design.md).

## Scope and causal result

`owner_durable_boundary_v1` uses one preloaded Risk/OMS state and one simulated partial fill. The business owner receives `TransportAccepted` before a GRC1 durable ACK and observes no Gateway claim during the paused Journal worker. It submits the verified cut to the async GRO2 worker only after `BusinessApplied`; the simulated Gateway observes the matching plan, order, revision, reservation and session. The fill crosses a capacity-one SPSC handoff to a distinct Ingress owner, receives a durable Ingress completion, resolves against the session-bound Unknown plan, and reaches the business owner's in-memory projection. After the fill, reserved lots are 2, executed lots are 2 and Position lots are 2.

The same fixture checks immediate Full when the test handoff or Outbox request queue is saturated, NotReady after Outbox stop, no claim after injected GRO2 sync failure, and no automatic claim when that WAL is reopened by a new async worker. WAL bytes may be visible after an injected `fsync` error; visibility is not durability proof. A duplicate report returns Replay after Ingress restart. A same-event report with a conflicting venue session is Rejected without a new cut; a further restart recovers exactly one economic event. A producer-sequence gap is rejected. A newly numbered wrong-session report is outside this specific no-second-fact assertion and would require its own pre-Journal validation boundary.

This is simulated local handoff, not a venue ACK or live trading result. No real order, fund movement or production deployment is part of this fixture.

## Thread and syscall evidence

Linux `tools/check_owner_durable_boundary_trace.py` runs the fixture under `strace -ff -qq -s 256 -e trace=%file,%desc`. It requires `business_route` and `business_projection` windows in the same business TID and `ingress_owner` in another TID. It rejects any traced syscall between the exact owner markers, including an injected `open("/dev/null")` in either owner. Three separately named worker markers must each be immediately followed on a non-owner TID by a successful `fsync` or `fdatasync`. Parser tests cover missing/malformed/extra/unclosed markers, same owner TID, owner `open`, missing/failed worker sync and an intervening worker syscall.

The marker windows surround actual `CommitGateV1`, async Outbox and Gateway polling calls, Ingress submit/completion polling, bridge take and projection apply. Setup, start/stop, recovery and `BackgroundIngressResolverV1::resolve()` are outside these windows. A worker hook identifies the object associated with a sync call; `strace` proves the syscall and TID, while the hook supplies object attribution. This evidence covers the marked offline windows only. In the successful [PR run at `2a50483`](https://github.com/spafee/GTraderPlatform/actions/runs/46829520425), Ubuntu Release reported business TID 5163 for both windows, Ingress owner TID 5170, and GRC1/GRO2/Ingress sync TIDs 5164/5166/5171. Ubuntu Debug reported business TID 5201, Ingress owner TID 5208, and sync TIDs 5202/5204/5209. Both configurations rejected injected `open("/dev/null")` on each owner and passed the clean trace.

## Existing synchronous API caller inventory

Source search at this branch distinguishes direct production callers from offline tests:

| API family | Direct caller path / operation | Boundary conclusion |
| --- | --- | --- |
| `DurableReservationLedger::execute_and_log` | `applications/oms/src/durable_reservation_ledger.cpp` public write methods call the internal append/fsync method; `applications/execution_flow/` invokes the public OMS methods during offline recovery/confirmation. `tests/oms_durable_test.cpp` and execution-flow tests instantiate the ledger directly. | Calling thread can write; this acceptance path instead uses `PreallocatedRiskOmsV1` and `AsyncRiskOmsJournalWorkerV1`. |
| `DurableQuantityRiskLedgerV1::persist` | Public mutation methods in `applications/risk/src/durable_quantity_risk_ledger_v1.cpp` call the internal append/fsync method; `applications/execution_flow/` recovery/confirmed-pair paths and Risk tests consume that ledger. | Calling thread can write; not used by this business owner path. |
| `DurableRouteOutboxV1` six synchronous enqueue/claim methods | Direct external invocations found in `tests/durable_route_outbox_v1_test.cpp`; implementation in `applications/ems/src/durable_route_outbox_v1.cpp`. PR #102 rejects these six calls under `HotPathIoScopeV1`. | A guard is not proof that all unmarked callers are worker-owned; this acceptance path uses `AsyncGrc1OutboxWorkerV1`. |
| `DurableGrc1RouteOutboxV1` synchronous Ready/Claim methods | Direct calls in `tests/grc2_causal_flow_v1_test.cpp` and `tests/durable_grc1_route_outbox_v1_test.cpp`; `applications/ems/src/async_grc1_outbox_worker_v1.cpp` calls them from its worker loop. | The new causal path reaches them only through the async worker. |

The inventory is a direct source-call search, not a complete dynamic call graph or a claim about all application threads. Legacy Risk/OMS/Outbox public APIs remain available for their offline/recovery consumers.

## Verification record

| Gate | Result |
| --- | --- |
| Local macOS Debug targeted `owner_durable_boundary_v1` | 1/1 passed after final review fix. |
| Local macOS Release targeted `owner_durable_boundary_v1` | 1/1 passed after final review fix. |
| Python parser `python3 -B tests/owner_durable_boundary_trace_parser_test.py` | 11/11 passed, including the column-aligned successful `fsync` format observed in Ubuntu `strace`. |
| Full local macOS Debug CTest | 73/73 passed after final review fix (`/tmp/gtrader-owner-boundary-debug-20261202`, `ctest --output-on-failure`, 105.87 s). |
| Full local macOS Release CTest | 73/73 passed after final review fix (`/tmp/gtrader-owner-boundary-release-20261202`, `ctest --output-on-failure`, 109.01 s). |
| Linux owner trace and injected positive controls | Ubuntu Debug/Release in [PR run](https://github.com/spafee/GTraderPlatform/actions/runs/46829520425) passed both injected owner-open failures and the clean three-window/three-sync trace. Local macOS has no `strace`. |
| Ubuntu/macOS Debug/Release CI for code HEAD `2a50483` | [PR run](https://github.com/spafee/GTraderPlatform/actions/runs/46829520425) and [push run](https://github.com/spafee/GTraderPlatform/actions/runs/46829514463): all four jobs successful in each. Earlier runs failed on a parser formatting bug and are superseded. This record-only commit will receive its own exact-head CI. |
| Post-merge main CI | Pending. |

An independent whole-branch review found four Important test-evidence issues. The parser, bounded handoff, failed GRO2 restart, and wrong-session economic-fact assertions were corrected; the reviewer found no remaining Critical/Important issues in the updated branch. These results do not close Issues #73, #4 or #5. Broader old synchronous caller ownership, market-data/strategy/settlement hot paths, cross-host fencing, live Gateway acknowledgements and production latency remain unverified.
