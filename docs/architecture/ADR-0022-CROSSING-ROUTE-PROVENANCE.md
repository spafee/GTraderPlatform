# ADR-0022: Durable route provenance for offline Crossing recovery

> GRO1 的外发和交叉撮合附件已退役，历史实现见原文。当前约束见 [ADR 0035](ADR-0035-RETIRE-GRO1.md)。

> 本文涉及 GRO2 外发、存储门禁及全读专项的内容已失效。见 [ADR 0034](ADR-0034-MEMORY-ONLY-EXECUTION.md)。

**Status:** Offline implementation verified with fixtures
**Date:** 2026-12-04
**Scope:** Issue #5, Crossing, OMS, Risk, EMS/GRO1/GRO2, Ingress, Position and Settlement

## Offline implementation update (2026-12-05)

The historical gap described below is addressed by an additive offline
adapter. OMJ V9 atomically creates the original Crossing external hold and
fixes its GRO1 or GRO2 plan ID. CRO1 stores a secondary route witness. A
separately fsynced CHH1 handoff binds the original OMJ/GRK, registry,
manifest, GTB/GIR and two internal source WAL prefixes, plus the external
stream and expected venue session. GRO1 uses additive proof frames; GRO2 V7
Ready names CHH1 and its typed adapter writes Unknown before publishing a
private Gateway queue reservation. Older GRO2 frame versions remain readable.

Both adapters can hand off the residual of a verified legacy pair when Risk
has explicitly configured the quarantine inventory and migration directory.
CHH1 version 2 retains the LPQ1 prefix and the exact LPM1 migration record
alongside the original GTB and independent GIR evidence. V1 pairs share an
internal ingress source; V2 and V3 pairs use distinct internal sources. The
external stream is independently registered in each case. A healthy append to
the same LPQ1 inventory preserves the issued proof. Replacement, corruption,
or loss of the retained evidence makes the handoff unavailable. Both journals
verify the retained prefix and exact appended frame before returning durable
success. The adapters recheck the complete handoff evidence before and after
persisting Unknown. Recovering an Unknown route never issues a second claim.

After Unknown, the adapter verifies the retained historical prefixes and
current OMJ route choice. OMS also checks that the original hold's initial
lots are accounted for by remaining, cancelled and recorded external fill
lots. The joint economic publication gate additionally requires the current
Risk route binding and rechecks all four economic authorities. A strict
Ingress admission callback uses the route verifier; classification and
Risk/OMS reconciliation remain separate durable steps. This is an offline
simulation contract and grants no live venue send permission.

## Original recovery limitations

`DurablePairRecovery` originally persisted a pair proposal, expected Ingress
events and OMS reservation IDs. It could compare two already classified fills
with those fields and apply the OMS pair command. The binding itself is supplied
by the caller; it is not evidence that an EMS route owner accepted the pair.
Its V1/V2 records cannot establish independent route provenance after restart.

The original Crossing recovery test reserved the external residual in
`DurableReservationLedger` and stopped. GRC1/GRO2's simulated external route
uses a separate preallocated Risk/OMS state. Sending the residual through that
route as a fresh reservation would count the same quantity in two authorities.
The test's OMS hold is therefore neither Gateway delivery nor an economic
external fill.

For the offline incremental adapter, GRO1 can use the same OMS ledger as the
Crossing hold and the durable Risk admission. Its route planner checks that
exact external reservation before enqueue. A new additive GRO1 type-5 frame
binds a Ready route to a simulated venue session and registered source stream;
the verifier requires the route's durable Unknown handoff, retained WAL cut,
source epoch, report scope, causation, quantity and price. GRO2's private GRC1
state remains a separate adapter requiring a single-owner handoff before it
can be used for this Crossing residual. The route verifier alone does not
classify an Ingress raw report or settle the external fill.

Risk's external source scan may observe internal pair facts in the same
registered source set. For a configured pair/route directory it excludes an
internal report after verifying either a canonical GTB V3 binding or a GTB
V1/V2 pair with a valid LPM1 migration record. Both paths verify the GIR1
route, completed pair checkpoint, two exact Ingress facts and OMS pair
command. The scan rechecks the evidence before exposing results. An
uncheckpointed pair, unknown source fact, missing route or changed WAL
leaves the scan unavailable. Risk receives the same directory configuration
on restart.
All Risk/LPQ/EMS pair inspection now uses
`PairOpenMode::InspectExistingReadOnly` (`O_RDONLY`, nonblocking shared lock).
It validates a complete binding/checkpoint without `fsync`, truncation, repair,
or reconciliation; a torn extra tail is reported as corrupt without changing
the original bytes. `RecoverExisting` remains the explicit writer recovery
path. A concurrent pair writer makes an inspection fail closed.
The configured pair directory accepts route-proven V3 pairs and inventoried
legacy V1/V2 pairs. For a legacy pair without a migration record, Risk reports
`NeedsReconciliation` only when its normalized path, device, inode, length
and CRC match one entry in an explicitly configured LPQ1 inventory. The
read-only LPQ1 reader holds a nonblocking shared lock and
revalidates the inventory file cut and all retained source identities across
the scan. Missing or changed evidence remains unavailable.
Every entry in this dedicated directory must use the canonical `pair-*.gtb`
name and pass either the V3 proof or exact LPQ1 identity check. Renaming an
unproven pair keeps the scan unavailable. Retain the original WAL under an
independently justified archival cut. A verified legacy blocker suppresses
pending fill/cancel vectors and keeps consumer checkpoints, Crossing
handoffs and route planning fail-closed.

## Decision

### Original authority map

| State | Owner | Recovery evidence | Missing edge |
| --- | --- | --- | --- |
| Order quantity and first command result | `oms::DurableReservationLedger` | OMJ WAL, including rejected `reserve_external` attempts | No durable link from an external hold to GRO2 |
| Internal pair proposal and OMS hold identities | `DurablePairRecovery` GTB V1/V2 | GTB binding and optional checkpoint | Binding is caller supplied; no independent EMS acceptance |
| External Gateway route | `DurableGrc1RouteOutboxV1` / GRO2 | GRC1 cut and GRO2 Ready/Unknown | GRC1 has a separate Risk/OMS simulator, so a Crossing hold cannot be reserved there again |
| Source ownership and economic facts | Ingress source registry/manifest and `ExecutionIngressJournal` | GTS/manifest and validated Journal WAL cut | Both internal sources and the external residual must share one scan boundary |
| Position and Settlement | Fact derived projections and durable consumer checkpoints | Classified source cuts | A pending raw tail or unknown route must block a complete cut |

`apply_confirmed_pair` and `apply_confirmed_external` now revalidate the
Journal cut before a direct Ledger read and before the OMS effect. That
closes revoked-admission consumption but does not authenticate the caller's
internal route or give a Crossing residual an external Gateway route.

1. Keep `DurableReservationLedger` as the sole order and hold authority for
   this Crossing scenario. Keep Risk's admission and liability state distinct
   from OMS. Crossing proposes; EMS accepts a route; Ingress classifies reports;
   Fact Ledger owns immutable economic facts.
2. Add an append-only, fsynced internal route acceptance record issued by the
   simulated EMS route owner before either leg is exposed to Ingress. Its
   versioned identity binds tenant, pair command, intent/order/revision,
   proposal/policy/reference IDs, the two OMS holds, both expected source
   stream/epoch/event identities, and the source registry/manifest cut. A
   complete record's file identity, prefix cut and CRC form the route witness.
   The pair binding references this witness; self-declared matching fields
   alone cannot establish it.
3. New strict pair recovery requires the route witness, both currently
   classified Ingress cuts, exact OMS holds and current Risk/source authority
   before it applies the pair command. It rechecks source and route cuts before
   publishing a result. A missing, changed, ambiguous or sync-uncertain proof
   is unavailable, not a negative execution fact or permission to reroute.
4. Bind the residual to the **existing** OMS external hold. The simulated
   GRO2 route must consume a durable handoff of that hold and Risk admission;
   it must not reserve the same lots a second time in GRC1's private OMS state.
   Until the adapter can prove this single-owner handoff, no Gateway claim or
   economic classification is permitted. Gateway observation remains distinct
   from venue acknowledgement. Strict Ingress admission or V9 reconciliation
   must prove the source, session, route state, order, hold and report fields.
5. Replay existing OMS command IDs to their first recorded result, including
   refusals. An unknown external outcome is reconciled under its original ID;
   a fresh ID is used only for a genuinely new, proven remaining quantity.

The internal decision is issued by a new EMS-owned writer. `execution_flow`
must consume a read-only verified witness because the existing EMS library
already depends on `execution_flow`; linking `execution_flow` back to EMS
would make the build graph cyclic. The witness binds the GTB V3 route ID and
durable decision cut, and pair reconciliation checks the writer's current
file identity and exact retained prefix. An absent verifier cannot satisfy
V3. Existing GTB V1/V2 remain explicit legacy recovery contracts rather
than silently acquiring V3 provenance.

The route decision frame contains the pair and registered source cut, but
does not contain its own file identity. After that frame is fsynced, EMS
captures its device, inode, byte length and prefix CRC. GTB V3 persists
those values alongside the route decision ID. This ordering avoids a
circular file identity dependency and makes a copied or replacement route
file fail V3 verification.

## Recovery and compatibility

- Read GTB V1/V2 records without rewriting them. A historical checkpoint may
  be verified under its original contract; an uncheckpointed V1/V2 binding is
  not promoted into a newly authenticated internal route.
- New route and binding formats use separate versioned frames and additive
  files. A torn final frame requires truncation and sync before reuse; a
  complete CRC or identity mismatch fails closed. Preserve original WALs.
- After any crash, reopen OMS, Risk, route, Ingress and consumer checkpoints
  independently. Publish a complete Position or Settlement cut only after all
  classified source prefixes and both economic consumers reconcile.
- A pending V7 raw report or unknown route outcome blocks complete checkpoints
  without being silently classified informational or blindly retransmitted.

Historical GTB V1/V2 without independently verifiable route provenance must
be inventoried as `NeedsReconciliation`, with the original WAL retained.
`LegacyPairQuarantineV1` records the normalized source path, device/inode,
length and CRC in an additive LPQ1 journal and revalidates that identity on
restart. Each decoded entry exposes the original GTB version and the explicit
`LegacyPairDispositionV1::NeedsReconciliation` reason. The LPQ1 disposition
keeps the legacy pair blocked until a separately persisted LPM1 record can be
verified. LPM1 binds the retained GTB and LPQ1 identity to independent EMS
GIR1 route evidence. Verification also checks the exact classified Ingress
facts and requires the original OMS pair command's durable first result to
be successful. Publishing the migration record preserves the GTB, LPQ1 and
OMS journals and issues no new OMS command. Risk revalidates the proof and
the observed cuts before joined Crossing, Position and Settlement publication.
The offline acceptance uses historical-format fixtures. Real archive
verification requires the original checkpointed GTB, the independently
retained EMS decision and its originally recorded GIR1 cut, and the matching
Ingress and OMS journals. The GIR1 cut includes device, inode, prefix length
and CRC. The registered source identities and epochs must match the decision
and the source registry and manifest used by the Risk scan.
See the [LPQ1 interface contract](../interfaces/LEGACY_PAIR_QUARANTINE_V1.md).

Before replay or append, the LPQ1 writer checks the retained GTBs,
the previously validated inventory cut and the requested GTB at the decision
boundary. A replacement observed at that point cannot return Replay or add
a record for the displaced file.
Writes use append mode to preserve existing bytes. Before publishing a new
entry in memory, the writer verifies that only the expected frame was added.
If another writer changes bytes despite the file lock, the writer fails closed
and requires recovery; the original GTB files remain untouched.

## Rejected approaches

- Treating a Crossing candidate or OMS reservation as the fill: neither is an
  execution fact.
- Reusing a self-asserted GTB pair binding as independent route proof: it has
  no separate durable route decision.
- Reserving the residual again in the existing GRC1 Risk/OMS simulator: this
  creates two quantity authorities for one order.

## Acceptance boundary

Deterministic tests must cover two-leg partial fills, external residual fill,
cancel pending/late fill, duplicate and changed execution IDs, wrong
source/session/scope, first rejected result replay, sync uncertainty, torn and
corrupt route frames, two-source restart, and Position/Risk/Settlement cuts.
The invariant is `internal_reserved + external_reserved + executed <=
authorized_lots` at each durable OMS cut, with exactly one economic fact for
each accepted execution. This ADR only specifies an offline simulation; real
Crossing legality, venue identity/finality, external-effect atomicity,
cross-host fencing and independent physical-host validation are unproven.
