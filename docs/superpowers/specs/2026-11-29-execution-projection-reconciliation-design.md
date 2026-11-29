# Execution Ingress to In-Memory Projection Reconciliation

Status: proposed P0-4 design for Issue #73; offline simulation only. This is
not a production Gateway or a claim that Issue #73 is complete.

## Intent and authority

The owner partition must consume a durably classified execution report and
advance Risk liability, OMS order/hold state, and execution-lot Position
projection without storage I/O, allocation, or a wait for durability. The
existing `TradeReportV1`, `IngressStreamV1`, `oms::Order`,
`oms::ReservationView`, and `risk::AdmissionV1` remain the domain contracts.
Ingress owns raw sequence and its GTW WAL; the Fact Ledger owns economic
identity; OMS owns order quantity; Risk owns the reserved liability; Position
is a derived execution-lot view. No module infers a venue ACK from GRO2 or
the simulated Gateway's `HandoffObserved` response.

## Current boundary that must change

`ExecutionIngressJournal` is a single-writer, writer-locked WAL.
`open_registered_sources()` opens another recovered journal and can return
`WriterBusy`. The current Outbox owns frozen source journals and explicitly
rejects any source with a nonzero durable sequence. A second concurrent
Ingress writer cannot be added alongside that Outbox verifier. GRO2's
zero-filled reserved fields and empty-source rule are retained for old
records; a nonempty source must not be made eligible by relaxing one check.

## Runtime flow

1. A single background storage owner owns each active Ingress journal. Its
   bounded input ring accepts a copied normalized report. It calls
   `commit_durable` and `apply_committed` on that thread only. It emits a
   typed `BusinessApplied` receipt only after the WAL and Fact Ledger have
   accepted the exact report. `TransportAccepted` and `DurableCommitted`
   alone cannot update the owner projection.
2. The owner consumes the receipt in source sequence order. In this simulated
   adapter, `TradeReportV1.envelope.correlation_id` is the durable GRO route
   plan ID. The storage owner resolves that ID to exactly one persisted
   HandoffUnknown plan and its Risk token/OMS reservation. The new versioned
   route record stores the expected simulated `venue_session_id` before
   Unknown; the Gateway may consume that claim only while bound to the same
   session. This is a handoff constraint, not a venue ACK. The report must
   match that persisted session and plan scope. A Ready-only plan, absent
   session cut, duplicated or changed binding is unavailable pending
   reconciliation. A
   future real-venue adapter must durably map its own venue order key to this
   plan ID before normalizing a report; it cannot guess from OrderId alone.
   The preallocated transition checks the admission token, order/revision,
   account, venue,
   session, instrument, side, open hold, execution identity, quantities, and
   Position slot before changing any state. After all checks, Risk reserved
   lots and OMS external hold decrease, OMS executed lots and signed Position
   lots increase. All updates are infallible within one owner event. A
   duplicate exact execution replays without changing quantities; a changed
   payload, missing hold, overflow, or capacity limit fails closed.
3. The owner publishes a monotonic applied source cut only after all three
   in-memory views advance. The cut includes stream identity, classified
   sequence, exact WAL prefix, projection generation, and process-local
   issuer identity. It is an observation of volatile business state, not a
   new durable fact. A newer durable report makes an older cut ineligible
   for fresh Outbox authorization until the owner catches up.
4. One storage owner serializes Ingress writes and Outbox source validation;
   it does not reopen the active writer-locked WAL. The Outbox compares the
   owner cut with the exact current source prefix and complete manifest set.
   A new versioned route record binds that cut and the expected simulated
   Gateway session. Existing GRO2 records and
   recovery keep their empty-source semantics. Failed or uncertain Unknown
   fsync still leaves no published Gateway claim, and Unknown never retries.
5. Later admissions must record their causal Ingress cut. A versioned GRC2
   command binds the exact source cut already applied on the owner before
   that command was prepared. The legacy GRC1 file is a verified immutable
   predecessor: its admissions precede all Ingress facts in this simulation.
   GRC2 may also start on a manifest-bound empty source: its explicit
   genesis cut binds stream, file identity and zero bytes/sequence. It does
   not use `IngressClassifiedPrefixCutV1`, which only represents a positive
   classified sequence. Switching from GRC1 to GRC2 quiesces GRC1, fixes
   its final durable prefix as the predecessor, and never resumes GRC1
   appends for that partition.
   Recovery replays that GRC1 prefix, then for each GRC2 command replays
   Ingress through the command's bound cut before applying the command, and
   finally applies remaining classified Ingress records. A cut beyond the
   WAL, a changed predecessor, or an Ingress fact that depends on a later
   admission is unavailable. Replaying all admissions before all fills is
   forbidden because it can falsely exceed a limit that a prior fill freed.
   Before the first owner fill, GRC1 must be quiescent: every reserved request
   has a durable ACK and its owner apply has completed. The first fill
   permanently freezes new GRC1 submissions and invalidates old GRC1 cuts
   for fresh route claims. A pending GRC1 request cannot race a fill; the
   owner projection returns `Grc1Pending` without mutation while that
   request is unresolved. The gate revokes legacy route authority before
   making released risk quantity visible to another thread. Outbox holds a
   nonblocking atomic claim lease from GRC1 authorization through Gateway
   queue publication or cancellation. The first fill freezes GRC1 with a
   compare-and-swap only when no claim lease is in flight; otherwise it
   returns retryable `ClaimInFlight` without changing quantities. This closes
   the final validation-to-publication window without waiting on owner. The
   storage owner starts GRC2 only after the immutable GRC1 predecessor cut is
   recorded. Otherwise a fill can invalidate a prepared GRC1 command or make
   subsequent GRC1 replay falsely exceed the original risk limit.
6. Startup finishes that interleaved replay before fresh submission or claim
   is enabled. Recovery cannot infer that a prior volatile projection update
   happened. It must replay idempotently from durable facts. The storage
   owner also emits a typed `ClassifiedNoEconomic` completion for a declared
   non-economic source record, advancing the owner source cut without
   changing Risk/OMS/Position. Cancel confirmations and corrections are not
   no-ops; until their own handlers are implemented, such records keep the
   partition unavailable. A gap, quarantine,
   unsupported correction, unclassified raw report, missing source, changed
   identity, or excess preallocated capacity keeps the partition unavailable
   until a versioned handler or reconciliation resolves it.

## Ownership and capacity

- The owner alone mutates Risk/OMS/Position arrays. Their capacities and
  preload identities are fixed before routing. A changed preload fails GRC1
  replay rather than silently changing prior admissions.
- The storage owner alone accesses mutable Ingress and Outbox journals. The
  owner sees value receipts and atomics, never borrowed mutable journal
  references or a physical database handle.
- Source membership is manifest-bound. A source from another tenant,
  partition, epoch, device/inode, or unverified WAL prefix cannot advance an
  applied cut. Multiple sources and corrections require ordered, versioned
  cut composition; a single-source implementation does not claim it.
- Backpressure is explicit at every ring and preallocated slot. No accepted
  report is dropped silently. Worker stop reports unresolved accepted IDs;
  restart reconciles those IDs from the WAL before admitting new work.

## Delivery sequence and acceptance

1. Implement and test the owner-only, preallocated fill transition and
   signed Position lot projection. The test must prove exact duplicate
   replay, changed-payload conflict, partial fill, overfill, wrong scope,
   capacity, wrong thread, and zero allocation/storage calls on that path.
2. Add the versioned route/session binding and durable Unknown lookup, then
   the background Ingress writer with typed business/non-economic receipts. Test
   delayed/failed fsync, durable-before-business crash, lost completion,
   duplicate report, Ready-only or mismatched session reports, source
   gap/quarantine, bounded rings, and shutdown.
3. Add GRC2 causal cuts, genesis cut, interleaved startup replay, and the
   source applied cut. Verify the admit-A/fill-A/admit-B same-limit sequence across repeated
   restarts, unchanged liabilities and positions, new durable facts ahead of
   the volatile cut, and no fresh route while replay is incomplete.
4. Add the nonempty-source Outbox format and serialized validation path.
   Test changed source prefix, manifest membership, file replacement,
   stalled projection, failed Unknown fsync, full Gateway queue, and Unknown
   after restart. Keep GRO2 compatible and fail closed on unknown versions.
5. Run an integrated simulated Gateway → Ingress → Fact Ledger → owner
   Risk/OMS/Position scenario, then Debug/Release local CTest, supported
   owner-thread storage syscall tracing, independent review, exact-head
   Ubuntu/macOS Debug/Release CI, and post-merge main CI. Report measured
   latency separately from the durability wait and simulated Gateway round
   trip; do not invent throughput or SLO results.

The first implementation commit covers step 1, then work proceeds through
the remaining steps before treating P0-4 as accepted. Process-kill,
multi-source correction, real venue recovery, and cross-node fencing remain
separate Issue #73/#4 acceptance work even after this local chain passes.

## Current implementation boundary

`AsyncPartitionStorageOwnerV1` serializes one registered Ingress source and
GRC2 writes on a background thread. `BackgroundIngressResolverV1` joins each
classified economic receipt to a persisted GRO2 V2 `HandoffUnknown` route
with matching manifest, registry, source file and venue session evidence.
`AppliedIngressProjectionV1` advances preallocated Risk/OMS/Position on its
owner thread and publishes a process-local cut after success. A non-economic
classification advances that cut without changing quantities.

`Grc2CommitGateV1` admits a later command only against that applied cut, and
`CausalRecoveryV1` reconstructs the frozen GRC1 predecessor before
interleaving classified Ingress and GRC2 records at their recorded cuts.
Recovery with a mismatched predecessor, WAL, route binding or result keeps the
state and new submissions unavailable. The integrated simulated Gateway
test consumes a durable claim, produces a matching report, applies a later
admission and verifies the quantities again after restart.

This implementation handles one active source and no corrections. The
integrated GRC2 simulation passes resolved economic values through the owned
bounded bridge before owner application. The test caller still coordinates
the resolver thread and bridge lifetime; a production runtime adapter is
not established. One process-kill window has been tested after durable
non-economic classification and before owner apply. Manifest-wide cut
composition, other crash windows, real venue recovery and cross-node fencing
remain separate Issue #73/#4 acceptance work. The volatile cut is an
observation of owner state, not durable send authority.
