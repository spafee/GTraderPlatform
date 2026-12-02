# ADR-0017: Source retirement requires durable terminal and consumer barriers

Status: Proposed contract. No source retirement is implemented or authorized by this ADR.

## Context

GTS1 retains registered WALs, while GTM2/GTM3 manifests describe immutable
required sets. Additive generations preserve earlier streams. Removing an old
stream from a later required set would let a missing fill, cancellation or
correction disappear from a new projection unless every consumer has crossed a
verified terminal boundary. A local maximum sequence is not proof that the
upstream producer has ended that stream.

## Decision

A retirement proposal names the exact tenant, producer, partition and epoch,
the registered WAL device/inode, and a terminal **raw** producer sequence. A
versioned upstream adapter must durably attest that this is the final sequence
for that epoch and that replay through it is available. Until an adapter with
this contract exists, the proposal is unavailable. A timeout, a gap retry
exhaustion, a new epoch, or an empty local queue is not terminal evidence.

The source must remain registered and readable while a barrier is prepared.
Ingress must have durably classified every raw sequence through the terminal
sequence, with no unresolved gap, unclassified message, corrupt tail or
uncertain registration. Its durable and classified watermarks must both equal
the terminal sequence. Later records for the retired epoch are conflicts,
not silently redirected to a successor epoch.

The barrier must use a stable observed source cut. Hold a cross-process
registry membership lock, or use a versioned retry protocol that proves the
same result, from the precheck through transition publication. Record the
GTS1 file identity, durable append position or new registry generation, the
full active stream membership and each active WAL identity and raw/classified
watermarks. Recheck all of them before and after transition-frame fsync and
require exact equality during publication. A concurrent registration, changed
active watermark or replaced registry makes publication unconfirmed until a
new barrier is validated. On recovery, validate the recorded membership and
watermarks as an immutable prefix of the current append-only registry/WAL
lineage, with the same file identities and no sequence regression. Later
authorized events may advance active watermarks; later source registrations
must appear in a validated additive successor generation and in every current
active-set completeness check. A historical frame stays valid as evidence of
its cut, but cannot by itself certify a later current source set.
GTS1 now exposes a stable registry cut, and the simulated retirement preflight
captures every opened WAL identity, byte cut and watermark with both consumer
checkpoints. This remains a local exact cut; historical-prefix recovery and
the active/retired manifest transition are separate requirements.

For every economic fact or correction sourced at or before the terminal
sequence, the durable Fact Ledger and OMS recovery markers must agree.
Position and Risk each require a durable consumer checkpoint that binds the
same manifest lineage, source file identity, terminal raw sequence, exact OMS
journal device/inode and byte position, and exact correction journal and
reconciliation-checkpoint identities, positions and versions, along with
their own applied economic identities/version. The transition frame binds
these same evidence identities and positions. If an existing token cannot
express one of these fields, a new versioned token is required; the current
GPC1 token is insufficient. These positions describe the checkpoint cut;
future valid appends may advance them while recovery verifies the bound
prefix, lineage and monotone progress. The checkpoint is written only after
that consumer's business state is durable. Reopening both checkpoints and the
bound OMS/correction files after a simulated crash must establish the barrier
again; an in-memory observed scan is insufficient. A missing or older
consumer checkpoint blocks retirement.

Publish a separate immutable retirement transition frame, with length,
version, CRC and commit marker, binding the predecessor GTM3 identity and the
terminal and consumer evidence, including the recorded GTS1 identity,
membership/version and active-source cuts. Fsync the frame and its parent
directory before reporting publication. An uncertain fsync is recovered by
inspecting that exact frame, the stable registry/source cut and all bound
evidence; blind republish at the same path is forbidden. The next manifest
may omit the source from its **active** set only after this transition is
recovered and validated. It still records the source
as retired history, including its WAL identity and terminal sequence. GTS1
never deletes the old registration as part of this transition. Physical WAL
deletion is a separate retention decision and is outside this ADR.
Consumers rebuilding from origin must still read retired history. A consumer
may skip that WAL only after it has recovered a durable materialized baseline
whose checkpoint binds the retired evidence and proves the same economic
state. Marking a stream retired alone never subtracts its prior fills.
Terminal raw sequence closes only the old ingress epoch. It does not prove
that an old execution will never be corrected. A correction arriving through
a new active epoch may target retained old history: the correction consumer
must reopen that history, validate the target and predecessor revision, apply
the correction in OMS, and advance both Risk and Position checkpoints before
exposing a new complete cut. Any new correction pending that reconciliation
makes the cut unavailable. The old baseline cannot be reused unchanged after
such a correction. If the adapter cannot provide replay and coverage for the
new epoch, retirement remains unavailable; no claim of correction finality is
inferred from the old terminal sequence.

Readers must distinguish `Active`, `RetirementPending`, `RetiredHistory` and
`Unavailable`. Position and Risk may expose a complete local cut from the new
active set only when they validate the full predecessor lineage and retirement
frame, plus their own checkpoint. A failed validation returns unavailable with
the offending source and reason. A direct read of a successor manifest without
the transition chain remains inspection-only. No current API may infer this
state from `manifest.matches(registry)` or the absence of the old stream.

## Authority and limits

Ingress owns raw order and durable classification; GTS1 owns local WAL
identity; the manifest owns declared local membership; OMS owns order and
reservation results; Risk and Position own separate durable consumer state.
No one of these components may assert a second component's progress.
Local file locks and CRC do not provide cross-host fencing, a cryptographic
attestation or external venue completeness. This contract is for simulated
adapters until a real protocol is independently verified.

## Acceptance tests before implementation can claim retirement

1. With two streams and two consumers, publish an additive generation, attest
   a terminal raw sequence, persist both consumer checkpoints, publish the
   retirement transition, restart, and rebuild the same economic quantities
   from the successor active set plus retained history.
2. Refuse a missing, untrusted, regressing or conflicting terminal claim;
   unresolved raw gaps; raw durable/classified mismatch; pending correction;
   and OMS, Risk or Position evidence behind the terminal sequence. Inject a
   later correction from a new epoch that targets a retired execution; the
   old checkpoint must become unavailable until OMS and both consumers
   durably advance using retained history. Register a new source or append an
   active WAL record during publication; no stale barrier may become usable.
3. Crash after each durable step, including uncertain transition-file fsync.
   Recovery either accepts the exact surviving frame and checkpoints or keeps
   the old source required. It never guesses completion from a partial frame.
   Then append a valid event on an active source, publish a later additive
   generation and restart: the historical retirement cut remains valid while
   current completeness includes the later event and every added source.
4. Reject replacement of the old WAL, any predecessor manifest, transition
   frame, OMS journal, correction journal/reconciliation checkpoint or
   consumer checkpoint, even when stream IDs and contents look equal.
   Reject a late event on the retired epoch and an attempt to reuse its
   terminal evidence for a different epoch.
5. Run the complete combined tree on Ubuntu and macOS in Debug and Release,
   review exact HEAD, and keep all effects in offline simulation. Do not
   advance a venue ACK or delete a WAL as a consequence of this transition.

## Sequencing

The initial GTRT1 file is an immutable, exact-cut local transition record.
It writes and reopens a committed frame with file and directory fsync, and its
bound cut includes device, inode, length and CRC. Recovery without a prior
bound cut is only inspection after an uncertain first publication. Recovery
with a bound cut rejects replacement. Later valid appends make its exact
readiness check unavailable; a separate historical verifier can confirm the
saved registry, file and checkpoint prefixes while keeping the old terminal
WAL exact. That historical result does not certify the current business cut or
all new active sources. GTRT1 alone does not authorize a retired source set.
A successor manifest that binds the full frame cut and validates current
active completeness must pass the acceptance tests above before that state is
exposed.

GTM4's first offline reader classifies sources only while the original GTM3
membership and both consumer checkpoints verify. It does not change the
Risk/Position subscription or omit the retained WAL from origin rebuild.
Additional registration requires a later manifest generation; the first GTM4
is unavailable for that changed membership. The full active-set consumer
contract and combined quantity recovery acceptance remain open.

The later GTM5 current reader now returns the source roles alongside Position
and Risk quantities under the same revalidated local cut. Its offline test
adds an economic fill on a still-active successor epoch after the retired
history cut: stale consumer checkpoints close the read, both checkpoints
advance after OMS/Risk reconcile, and restart recovers the old plus new lot
total. A later correction to the old fill again closes the read until both
consumers advance, then restart recovers the corrected total and the same
`RetiredHistory`/`Active` roles. A role is never returned from an unavailable
combined read. The old WAL remains open and required for origin rebuild; this
does not implement an active-only manifest, materialized baseline, physical
retention action or external producer attestation.
The draft prepared-then-sealed GTM4 writer uses a per-user lock file shared by
cooperating local simulator mutators. Its authority depends on every writer
honoring that advisory lock and on the private lock path remaining intact.
GTM4 classification remains inspection-only until the combined Risk/Position
active-plus-history consumer contract and recovery acceptance are completed.

First add a durable Risk consumer checkpoint and a trusted simulated terminal
adapter contract. Then implement the retirement frame and lineage recovery.
Only then allow a successor manifest to distinguish active and retired
sources. Until those prerequisites pass, additive manifests continue to
require every registered source and fail closed on a missing old WAL.

A GTT1 local caught-up candidate may record that one registered WAL reached a
classified raw sequence, but it is invalidated by a later append and does not
prove the producer has closed. It cannot satisfy the terminal adapter
prerequisite. A simulated producer close must itself be durable and prevent
later sends for that epoch before retirement is enabled.

### Reservation evidence in the retired fact archive

GHA1 frame V3 carries the verified reservation ID for each archived V9 trade
and uses zero for other trades. The archive binds the reservation to the
exact trade, registered source and bounded WAL prefix. Publication checks the
live source's typed authority again before sealing. Materialized publication
also replays the Risk journal from origin using Risk's configured verifier.
A read-only confirmation of the report cannot supply the reservation.

Metadata-only recovery checks the archived reservation against the Risk
token when it replays the sealed GRK prefix. It keeps the original WAL as
retained evidence and uses the verified archive without opening that WAL.
Cumulative publication preserves existing typed bindings across extends and
refreshes. The seal records the result of publication-time verification.
Live authority is checked again whenever a new retirement baseline is built
from origin.

Existing GHA1 V1 remains readable for origin inspection. Existing V2
retirement baselines remain readable under their original seal. A new
publication requires a typed archive if its covered live source contains V9
trades. V2 contains no reservation evidence for re-verifying such history.
