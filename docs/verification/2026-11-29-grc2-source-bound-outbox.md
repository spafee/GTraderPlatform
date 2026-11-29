# GRC2 source-bound simulated Outbox checkpoint

Status: Draft PR #90 checkpoint for Issue #73. This is an offline
single-source simulation, not an end-to-end or production acceptance.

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
- macOS Debug full build and CTest: 68/68 passed.
- macOS Release full build and CTest: 68/68 passed.
- `git diff --check`: passed.
- Independent read-only review found the original GQD1 ownership test gap
  and noncanonical CRC acceptance; both received covering tests and fixes.
- Draft PR head `ad32f99` had four successful CI matrix jobs. The V2 lookup
  and full-queue/file-replacement changes in this update need fresh
  exact-head CI after push.

## Remaining before merge or Issue acceptance

The running storage owner does not yet own GRO2/GQD1/GRF1 route processing
or accept bounded route requests. Interleaved restart and B fill projection
tests remain. There is no real venue ACK or live trading path.
Issue #73 remains open.
