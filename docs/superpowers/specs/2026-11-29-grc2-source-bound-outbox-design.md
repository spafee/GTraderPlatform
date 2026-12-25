# Source-Bound GRC2 Outbox for Simulated Gateway

> **历史记录，停止执行。** GRO1、GRO2 外发和专属验收已退役。下列步骤、命令及未勾选事项仅供追溯。参见[当前架构](../../architecture/CURRENT.md)和[交接 #337](https://github.com/spafee/GTraderPlatform/issues/337)。

Status: implementation design for Issue #73, offline simulation only. It
implements step 4 of `2026-11-29-execution-projection-reconciliation-design.md`
for one active Ingress source. It grants no real venue or production send
authority.

## Why this slice is needed

After a classified fill releases Risk quantity, GRC2 can durably admit a new
order against the applied source cut. Today that order has no Outbox path.
GRO2 V1/V2 bind only frozen empty-source GRC1 admissions. Their verifier
rejects nonempty sources, and `open_registered_sources()` can return
`WriterBusy` while the GRC2 storage owner holds the active Ingress WAL.
GRO2 V3 is a format reservation, not an authorization implementation.

The desired observable result is a simulated admit-A/fill-A/admit-B/send-B/
fill-B/restart chain. B is sent only after GRC2 durable ACK, owner
`BusinessApplied`, a current fully classified Ingress cut, durable GRO2 V3
Ready and Unknown, and a matching simulated Gateway session. The test must
show a blocked claim for any missing or changed proof.

## Authority and ownership

- One background storage worker retains the active Ingress writer lock. It
  serializes Ingress commits, GRC2 writes, GRO2 V3 validation/append, and
  route resolution. No Outbox verifier reopens the active Ingress journal.
- The business owner only submits fixed-size requests and consumes copied
  completion values through preallocated bounded rings. It never reads a
  journal, queries a physical database, waits for fsync, or publishes a
  Gateway claim itself.
- `Grc2CommitGateV1` mints a process-local typed route permit only after a
  matching GRC2 ACK has been witnessed and its prepared Ready command is
  applied to Risk/OMS. The permit contains the exact ACK, admission, and
  external hold. A raw ACK, a public completion struct, an in-memory cut, or
  a decoded GRO2 frame cannot substitute for this permit.
- On startup, `CausalRecoveryV1` may mint a recovered permit for a Ready
  GRC2 command only after interleaved replay reconstructs that command's
  same admission and hold. No permit exists while replay is incomplete.
- The storage worker owns the GRO2 writer after the GRC1 Outbox has been
  closed for the transition. It resolves subsequent V2 and V3 Unknown plans
  itself; a second GRO2 writer is not opened concurrently. Existing V1/V2
  bytes and empty-source send rules remain unchanged.
- This first slice registers exactly one GQD1 decision journal and its GRF1
  reference source for the partition before storage startup. Both original
  writers are quiesced and released; the storage worker recovers the fixed
  GQD1 configuration and trusted GRF1 cut, owns the GQD1 lock, and reads
  candidate receipts by record index. It rejects missing, busy or changed
  evidence at startup and claim time. Candidates for A and B are persisted
  before this handoff. Concurrent strategy evaluation, multiple decision
  journals, and a live reference replacement need a later ownership
  protocol; they are unavailable in this slice.

## Fresh route protocol

1. The owner receives GRC2 `BusinessApplied`, then enqueues a route request
   carrying the typed permit, plan ID, candidate record index in that one
   registered GQD1 journal, and expected simulated Gateway session. All are
   scalar or preallocated value fields.
   Queue full returns backpressure without creating a Ready or claim.
2. On its storage thread, the worker requires healthy exact manifest and
   registry evidence for the single registered source. It validates the
   active Ingress journal's complete classified prefix and file identity
   against the permit's positive GRC2 Ingress cut. New durable facts ahead of
   that cut, including an unclassified raw record, make the claim unavailable
   until a newer safe admission is used. The owner cut itself is volatile;
   GRC2's witnessed durable cut and current journal are the send evidence.
3. The worker verifies the GRC2 anchor and journal prefix through the ACK,
   command/admission/hold equality, the GQD1 candidate receipt and GRF1
   reference cut. GRO2 V3 Ready stores the existing 404-byte route/evidence
   field layout: fields 13–21 are the GRC2 ACK, field 41 hashes its journal
   path, fields 34–40 and 44–45 bind the manifest/registry, field 46 is the
   expected Gateway session, and field 47 stays zero. The GRC2 frame itself
   binds the classified source cut and full source authority.
4. A claim first reserves a slot in a dedicated simulated Gateway queue
   whose producer is this storage thread and whose consumer is bound to the
   expected session. Full or unavailable queues leave Ready unchanged.
   Immediately before and after appending GRO2 V3 Unknown, the worker
   revalidates the source, GRC2, manifest, registry, candidate, reference,
   and Ready record. Only a fully fsynced Unknown permits publication of the
   reserved slot. A failed or uncertain fsync cancels the reservation; the
   route is unavailable for automatic retry.
5. `Unknown` is a one-way handoff state, not a venue ACK. It is never
   automatically resent, including after restart. Gateway response remains
   `HandoffObserved`, not `VenueAcknowledged`.

## Ingress resolution and recovery

The same storage worker resolves each classified economic report against a
persisted session-bound Unknown plan. V2 keeps its legacy GRC1 binding. V3
also checks the GRC2 frame, witness, source authority, and historical source
prefix before copying a bound trade to the owner. A report for a Ready-only,
wrong-session, wrong-plan, or changed-source route cannot apply Risk, OMS, or
Position. Non-economic classification still advances only the source cut.
Recovery uses the same V2/V3 lookup before interleaved replay, with no fresh
claim until all prior Ingress and GRC2 facts are applied. A recovered V3
Unknown remains Unknown; a recovered Ready may be claimed only with the
reconstructed permit and current source proof.

## Failure cases and evidence

Test current-prefix advancement, in-place change, file replacement,
manifest membership drift, registry cut drift, missing GRC2 witness, stalled
owner projection, wrong session, GQD1/GRF1 mutation, GRO2 Ready replay and
conflict, Unknown fsync failure, Gateway queue full, and restart after
Unknown. Verify no Gateway claim leaks on every failure. Preserve an
explicit bounded test for route request and completion queues. Run full
macOS Debug/Release CTest, independent review, exact-head Ubuntu/macOS
Debug/Release CI, and post-merge main CI. Record measured pure memory,
durable-ready, and Gateway simulated round-trip latency separately; no
invented SLO or production throughput claim.

## Rejected shortcuts

- Reopening the active Ingress WAL from Outbox creates a competing writer
  and can fail `WriterBusy`.
- Relaxing GRC1's empty-source rule would give old GRO2 records authority
  they did not persist.
- Reading a concurrently growing GRO2 file without its owner cannot prove
  a just-observed Unknown was fsynced.
- A volatile applied cut or raw GRC2 ACK alone cannot prove both durable
  admission and owner business application.

This design still excludes corrections, multiple active source composition,
cross-host fencing, authenticated live market data, actual venue ACK,
physical power-loss tests, and real orders. Those remain Issue #73/#4/#5
acceptance boundaries and require separate decisions and evidence.
