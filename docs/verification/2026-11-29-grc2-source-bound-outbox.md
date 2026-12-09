# GRC2 source-bound simulated Outbox checkpoint

Status: PR #90 merged at `db40bf4e786fa8704e0abfeec48d2f81cc4df67e`.
This is an offline single-source simulation, not a whole-issue or production
acceptance.

## Implemented in this checkpoint

- GRC2 Ready BusinessApplied returns a process-local permit only after the
  gate consumes the exact completion previously polled from its storage
  owner. A fabricated public CausalDurable or stale completion cannot mint
  the permit.
- The transition anchor verifies an older ACK against its current durable
  witness, GRC2 file identity, and ordered journal prefix.
- A background-only V3 Outbox requires the current classified nonempty
  source prefix to equal the GRC2 admission cut. It validates the anchor,
  manifest, registry, recovered GQD1 candidate and GRF1 reference before
  appending GRO2 Ready, and again around durable Unknown. It publishes a
  reserved simulated Gateway claim only after Unknown is durable and the
  active consumer session matches the persisted session.
- A V3 Unknown plan can bind a later classified report only when its source
  prefix is after the GRC2 admission cut and both historical prefixes still
  validate. This lookup is projection evidence, not send authority.
- The same Outbox can resolve a persisted GRC1 V2 Unknown plan under its
  existing manifest/registry binding, with an additional verified historical
  prefix from the active single-source Ingress journal.
- The optional route wiring lets the existing partition storage worker own
  the fixed GQD1/GRF1 evidence and GRO2 writer with the active Ingress and
  GRC2 journals. Business-thread Ready and Claim requests copy a typed permit
  through the preallocated ring. The worker also resolves classified Ingress
  events against that GRO2 owner before copying a bound event to the business
  thread.

## Verification observed

- New test first failed on the missing Outbox API; subsequent negative
  tests failed before the path binding, session and CRC fixes.
- Standalone fixture releases the original GQD1 and GRF1 writers before
  storage startup, confirms a second GQD1 writer is busy, then recovers the
  fixed evidence for Outbox use after the storage owner stops.
- The fixture builds a real GRC1 V2 Unknown before the GRC2 handoff, then
  resolves that record from the recovered V3 Outbox. A full simulated Gateway
  queue leaves the second V3 plan Ready with no Unknown or published claim;
  it can be claimed after the first slot drains. Replacing the Ingress,
  reference, manifest or registry path rejects claim before Unknown.
- A separate child process pauses after GRO2 Unknown fsync and before the
  reserved simulated Gateway slot is published. The child checks zero
  pending claims and signals the parent. The parent kills it, recovers the V3
  Ready/Unknown pair, and confirms another claim returns AlreadyUnknown
  without publishing.
- Whole-branch independent review requested direct mutation coverage. The
  adapter fixture now changes Ingress, GQD1 and GRF1 bytes under their
  existing inodes; it also changes the registered producer in valid-CRC
  manifest and registry frames, and removes the GRC2 anchor witness path.
  Every fault rejects both a new Ready and an existing Ready claim, leaves
  Unknown absent and the Gateway queue empty. Restoring the evidence permits
  the original Ready claim to succeed.
- The worker fixture verifies a busy GQD1 writer prevents startup before
  GRC2 files are created, a full route request ring returns Backpressure,
  and an aliased GRO2/manifest path is invalid. Its simulated
  GRC2 Ready → durable route → Gateway handoff → classified fill chain
  applies one fill to Risk/OMS/Position. A wrong-session report produces no
  resolved trade or business-state change and faults the storage owner for
  recovery.
- Route submission from a second producer thread returns WrongThread. The
  owner submits two route requests plus one backpressured request under the
  hot-path marker with zero counted owner-thread allocations. A one-slot
  completion ring still delivers Ready then Claimed in order. The marker and
  allocator counter do not constitute kernel syscall tracing.
- After a classified fill advances the source from cut 1 to cut 2, the
  worker rejects a fresh Ready using the old cut-1 permit; the simulated
  Gateway has no pending claim or response.
- The mixed-version fixture first routes A through legacy GRC1 GRO2 V2,
  then the same storage worker classifies A's economic fill from that V2
  Unknown and admits B against the resulting positive source cut through
  GRC2. Its shared GRO2 file contains A's V2 Unknown and B's V3 Unknown;
  C's V3 Ready remains unclaimed when the Gateway queue is full. Route-enabled
  restart replays the V2 fill and both GRC2 admissions to the same
  Risk/OMS/Position quantities without republishing A or B.
- On restart, the storage worker recovers the same GRO2 writer and resolves
  historical V3 reports before business replay. The V2 lookup branch is
  covered by the separate legacy-record fixture above.
  The fixture replays B's fill to the same Risk/OMS/Position quantities,
  reconstructs C's process-local permit only after Ready admission replay,
  and claims C's persisted Ready through the worker. B's prior Unknown is
  not published again. A later wrong-session C report cannot change the
  replayed quantities.
- Independent review found that a failed historical lookup initially bound
  the Gateway queue producer too early. Startup now binds it only after all
  historical reports resolve. A valid GRO2 copy with B's Unknown removed
  fails startup, and restoring the original GRO2 succeeds with the same
  queue object.
- Review also found a startup-to-activation gap: business replay could use
  copied route bindings after GRO2/GQD1/GRF1 changed. Before activation, the
  worker now checks current Outbox, decision and reference evidence, resolves
  every historical report again, and compares the copied binding. Controlled
  swaps of each of those three paths during the activation pause all fail
  recovery; the original files then recover using the same unbound queue.
- macOS Debug full build and CTest: 68/68 passed.
- macOS Release full build and CTest: 68/68 passed.
- `git diff --check`: passed.
- Independent read-only review found the original GQD1 ownership test gap
  and noncanonical CRC acceptance; both received covering tests and fixes.
- Final PR #90 head `5d2f52e2b07b6b0714d091fb11a183356fe2c42d` passed exact-head
  Ubuntu/macOS Debug/Release CI in push and PR runs `46228219047` and
  `46228222366`. Post-merge main run `46228626525` passed all four
  configurations.
- Injected Unknown fsync failure returns IoError with no published claim.
  Reopening the bytes produced by this fixture recovers Unknown and a
  subsequent explicit claim returns AlreadyUnknown; no retry is published.
- Ten local fixture runs per configuration measured distinct phases, in
  nanoseconds, on this macOS host:

  | Phase | Debug median / max | Release median / max |
  | --- | ---: | ---: |
  | Owner-thread Ready request enqueue | 355 / 417 | 167 / 292 |
  | Ready request through durable completion | 764,979 / 786,250 | 358,500 / 368,125 |
  | Claim request through simulated Gateway response | 3,027,167 / 3,069,083 | 1,365,500 / 1,627,209 |

  The intervals include thread scheduling; Ready includes storage work and
  fsync, while Gateway response includes claim processing and simulated
  handoff. They are small offline samples, not a production latency or
  throughput guarantee. The fixture prints raw nanosecond samples when
  `GTRADER_GRC2_LATENCY_REPORT=1`.

## Remaining before merge or Issue acceptance

The route-enabled recovery path now uses its worker-owned V2/V3 lookup;
the older no-route configuration retains its legacy resolver. Kernel
thread-level storage syscall evidence remains unavailable: local `dtruss`
cannot initialize because it requires additional privileges. The scoped
hot-path marker and allocation count do not prove absence of arbitrary
syscalls. There is no real venue ACK or live trading path.
Issue #73 was updated while open in
[comment #7251244917](https://github.com/spafee/GTraderPlatform/issues/73#issuecomment-7251244917)
and was later closed; it remains closed. This evidence does not claim the
remaining live venue, multi-source, cross-host or kernel syscall acceptance.
