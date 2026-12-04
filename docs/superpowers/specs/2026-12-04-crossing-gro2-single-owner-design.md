# Crossing residual through GRO2: single quantity owner

**Status:** design under review, offline simulation only
**Issue:** #5
**Base:** PR #207 `6013d7878ce487f12f720c52fa11caf9a7f55453`

## Intent and existing state

A Crossing pair may leave quantity for an external route. The existing
`DurableReservationLedger` (OMJ) already owns that hold and its first command
result. `DurableGrc1RouteOutboxV1` can only route a `VerifiedRiskOmsCutV1`
from its own GRC1 preallocated Risk/OMS state. Feeding the same residual as
another GRC1 reserve would count one order in two OMS authorities. GRO1 already
routes the original hold in a bounded offline adapter; this design supplies a
GRO2 route for that same hold without a second reserve.

## Chosen contract

1. Define a separately versioned Crossing handoff proof containing the exact
   OMJ and GRK journal cuts, original order/revision/reservation/quantity,
   Risk token and route binding, venue session, registered source stream,
   manifest and registry cuts, and the route plan ID. It names the external
   stream within the three-source Crossing manifest and separately proves the
   internal pair through GTB V3 and GIR1. Build it only from the
   existing durable OMS and Risk ledgers after strict source and pair proof
   checks. The proof is a retained, fsynced record with its own file identity
   and prefix CRC. Its payload has a domain tag so it cannot be decoded as
   a GRC1 receipt.
2. Introduce one fsynced, single-writer route ownership registry keyed by
   `(tenant, original OMS reservation)`. Its first decision fixes one route
   kind and plan ID; replay of the exact choice is idempotent and any GRO1 or
   GRO2 alternative is a conflict. Both adapters must verify this registry
   before durable Ready, before Unknown, and immediately before Gateway queue
   publication. No direct route API may bypass it in the Crossing flow.
   Recovery reopens the registry before either outbox; an uncertain ownership
   write blocks both choices instead of letting each choose independently.
   The fsynced handoff retains the ownership registry device/inode and exact
   choice prefix. Any recovered adapter must reopen that expected identity;
   a new registry at the same pathname cannot validate an old handoff. If a
   path replacement occurs before any handoff, the old instance cannot issue
   one, so the abandoned choice grants no send authority.
3. Add an additive GRO2 Ready version that references this Crossing handoff
   by identity and exact cut. Preserve existing V1–V6 decoding and claim
   behavior. A new typed outbox entry point verifies the handoff and original
   ledgers; it never invokes GRC1 reserve or accepts a GRC1 receipt as a
   Crossing proof. A legacy entry point cannot claim the new version. Give
   the typed adapter narrow friend access to `GatewayClaimQueueV1`; do not
   expose raw queue reservation as a public API.
4. On a fresh claim, acquire the same bounded Gateway queue reservation,
   recheck original OMS/Risk/source/route proof, durably append GRO2 Unknown,
   then recheck proof before publishing to the queue. A failed or ambiguous
   post-Unknown check leaves Unknown and requires reconciliation under the
   original plan ID. Recovery can claim only an exact durable Ready before
   Unknown; it cannot append a new Ready under a replay receipt.
5. An Ingress admission verifier accepts a raw report only when the source,
   expected venue session, report scope, plan ID, original reservation, lots
   and price match the Unknown route and retained handoff. The verifier
   selects that external stream from the full registry, rather than using
   GRO2 V2's single empty source assumption. Strict Journal
   classification and Risk/OMS fill reconciliation remain separate durable
   steps. Neither Gateway observation nor Unknown means a venue execution.
6. The joint economic publication gate reopens the same authorities and must
   still reject pending raw, unreconciled trade/cancel, changed source or
   changed handoff evidence. Extend the gate to reopen and verify this new
   handoff and route ownership; a generic Risk/OMS consistency check alone
   does not prove which outbox owns the residual. Do not weaken
   Position/Settlement authority.

At claim time, the handoff's OMJ/GRK cuts must still be exact. After Unknown,
legitimate fills and cancels advance those journals; reconciliation verifies
the immutable historical handoff prefix and a monotonic current ledger that
contains the original reservation and route binding. The later cut must not
be required to equal the old cut. Any missing prefix, conflicting command or
unverifiable journal continuity remains unavailable.

## Recovery and failure cases

Test original OMS command refusal replay; exact residual hold after pair
recovery; duplicate or changed Ready; queue backpressure; sync failure before
Ready and Unknown; crash before and after Unknown; lost claim result; wrong
session/source/plan/hold/quantity/price; changed Risk/OMS or handoff inode;
raw durable then deferred classification; replay after restart; two external
partial fills and cancel-pending late fill. At each cut, verify quantity
conservation, one original OMS owner, no duplicate economic fact, and no
complete publication while evidence is missing. Keep old GRO2 WALs readable.
Race two distinct plan IDs, and race GRO1 against GRO2 for the same hold;
only the recorded owner may ever reach Gateway publication. Verify that
reconciliation succeeds after legitimate journal advancement but rejects a
replaced historical prefix.

## Alternatives rejected

- Reserve the residual in GRC1: duplicates the quantity authority.
- Treat GRO1's successful route as a GRO2 claim: bypasses GRO2 Ready/Unknown
  and recovery behavior.
- Store only a hash of the OMJ/GRK path: a replaced file or changed prefix
  could satisfy the same logical values without the retained durable cut.

## Constraints and rollout

No real venue send, production deployment, funds operation, new secret or
permission. Keep new files and frame versions additive. Use a separate
worktree and Draft PR. Require local Debug/Release CTest, exact-head Ubuntu
and macOS Debug/Release CI, independent review, and postmerge main CI.
Independent physical hosts remain deferred at the user's request.
