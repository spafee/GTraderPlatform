# ADR-0018: Risk correction liability before consumer checkpoint

Status: Proposed contract. No correction-aware Risk mutation or retirement
checkpoint is implemented by this ADR.

## Context

ADR-0017 requires a durable Risk consumer checkpoint that agrees with OMS and
the correction journal at a terminal source cut. GRK1 currently records
admissions, route bindings, fills and confirmed cancellations. OMS can reverse
or replace an external fill, but GRK1 has no matching correction operation.
Thus a CRC-valid Risk file or a read-only `(device, inode, size)` cut cannot
certify corrected economic state. A correction may also restore liability
after the original fill released capacity, while a later admission has already
used that capacity.

## Decision

Risk correction is a separate durable, idempotent consumer transition. It is
bound to one scoped execution `(tenant, venue, session, execution id)`, the
original fill's exact Ingress stream/WAL identity and raw sequence, the exact
GTC2 correction frame and source event, the GTR2 reconciliation binding and
checkpoint, and the OMS command/result. A correction may only be accepted
after the raw correction is durable, its target and predecessor revision have
been validated, and the OMS correction command is durable. GRK1 must persist
its own versioned correction result before the Risk consumer may report it as
applied. A repeated correction with identical identity and payload replays;
same identity with different target, revision, quantity or binding conflicts.
Unmatched or out-of-order corrections leave the Risk cut unavailable.

The current OMS allows one accepted reverse or replace per execution. Risk
uses the immediately preceding effective quantity and the new effective
quantity to compute the exact delta; a second correction on that execution
is unavailable until a separately versioned correction-chain contract exists.
For a **reverse**, the new effective quantity is zero, so Risk restores the
original fill lots to active reserved liability when the hold is active, or
to cancelled-pending-late-fill liability when a confirmed cancellation already
closed it. For a **replace**, Risk changes the effective fill lots to the
replacement quantity and adjusts the same liability buckets by the exact
delta that OMS applied. It preserves the original execution identity and
records the correction revision; it does not create an unrelated fill or
silently erase the original. Account, instrument, side, order and order
revision must match the original bound admission and OMS order exactly.
Changing any of them requires a separate durable transfer design and is
unavailable in this version. The consumer uses checked arithmetic and an
all-or-nothing durable GRK result.

If restored total liability, including both active and
cancelled-pending-late-fill lots, would put a scope over its configured
maximum, Risk records the debt and denies new admissions for that scope. It does not
discard or reject an already confirmed correction merely to keep a limit
green. Existing reservations and fills remain reconcilable. Only a later
durable economic reduction may clear the admission block in this version.
Changing a limit would require a separately versioned durable update with
ordering and replay semantics; current `set_limit` is insert-only. A failure
to persist the debt blocks all route
decisions from that Risk journal until recovery. No admission, release or
cancel path may treat an unresolved correction as spare capacity.

The Risk consumer checkpoint is a new versioned frame, not GPC1 or a reused
GRK1 tail. It binds one manifest generation and predecessor lineage, full
registered source membership and each WAL identity/raw durable/classified
watermark, the Risk journal identity and byte cut, OMS journal identity and
byte cut, every relevant GTC2 correction journal identity/byte cut and GTR2
reconciliation checkpoint identity/byte cut/version, and Risk's applied
correction identities/revisions. It is written after Risk state is durable and
both fill/cancel scans plus correction reconciliation report no pending or
conflicting item. The write rechecks all bound identities, membership and
watermarks before and after fsync. It never reports success when an input
advances during publication. Recovery reopens every bound file, validates
the recorded prefix and correction state, and requires the same economic
quantities. Any missing/replaced/truncated file, newer correction not yet
consumed by Risk, or stale OMS/Risk position makes the checkpoint unavailable.

This checkpoint only proves one local caught-up consumer cut. It does not
assert a terminal raw sequence or producer finality. ADR-0017 still requires
a separate versioned producer close attestation for the exact terminal raw
sequence, a Position checkpoint, stable registry/source barrier and immutable
retirement transition before a manifest can omit an active source. No adapter
close, local journal cut or Risk checkpoint alone authorizes retirement.

## Acceptance evidence

1. Reverse and replace an external fill in offline simulation, including a
   cancelled hold. Verify Risk and OMS quantities, applied revision, replay
   and conflict after restart. A same-number execution in another venue or
   session must remain independent.
2. Free capacity with a fill, admit another order, then reverse the fill.
   Repeat after confirmed cancellation, accounting for both active and
   cancelled-pending-late-fill liability. Verify recorded over-limit
   liability and denial of new admissions after restart. Inject GRK fsync
   failure and verify no route becomes available.
3. Publish a Risk checkpoint only after every source is classified and every
   fill, cancel and correction is durably reconciled. Reopen all files after
   a simulated crash and verify the same cut. Reject a later correction,
   missing source, replaced file, torn frame, altered revision or unmatched
   OMS position.
4. Inject an append or registration during checkpoint publication. The stale
   cut must fail closed. A later additive manifest needs a new checkpoint.
5. Build and run the combined tree on Ubuntu/macOS in Debug/Release. Keep
   all tests offline; no venue ACK, live order or WAL deletion occurs.

## Implementation order

First add Risk correction state and journal recovery, then offline correction
reconciliation and over-limit debt tests. Next add the new Risk checkpoint
frame and crash recovery tests. Only after those pass may ADR-0017's source
barrier and retirement transition consume this evidence.
