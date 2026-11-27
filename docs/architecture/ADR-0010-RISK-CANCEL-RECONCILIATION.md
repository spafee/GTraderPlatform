# ADR-0010: Durable external cancel confirmation and Risk capacity

Status: Proposed offline contract. This ADR does not authorize venue orders, cancel requests, Risk capacity release, or production use.

## Problem and authority

OMS already has `request_cancel_external` and `confirm_cancel_external`. Confirmation moves the residual external hold to cancelled quantity, while a later confirmed fill can consume that cancelled quantity. Risk currently reserves admitted lots and reduces the reservation only for an Ingress-confirmed fill. It has no cancel release command. Calling OMS confirmation alone is not evidence that a venue cancelled the residual; releasing Risk capacity from that command can admit too much exposure when a late fill arrives.

Ingress owns the durable raw venue receipt and producer sequence. The Fact Ledger owns the immutable confirmed business fact and deduplication. OMS owns order quantity, hold and cancel state. Risk owns admission and lot capacity. Neither OMS nor Risk may manufacture a venue cancellation from a local request, timeout, transport disconnect, or absence of a fill.

## Proposed contract

Introduce a versioned `ExternalCancelConfirmedV1` economic input in a separate implementation slice. Its immutable identity includes tenant, venue, venue session, producer/partition/epoch/sequence, event ID and a venue cancel acknowledgment ID. Its scope includes account, order ID and revision, reservation ID, side, instrument, and the venue-reported cancelled residual lots. The input references the original OMS cancel request ID. Ingress must durably classify it before either OMS or Risk applies the cancellation. An acknowledgment without all scope fields, or one that cannot be tied to a registered source and live OMS hold, is quarantined rather than inferred from order fields.

The first supported rule is a full residual cancellation of one external reservation. The cancelled quantity must equal the OMS hold's remaining active lots at the confirmed input's observed cut. A partial venue cancellation, replace, correction, multi-order cancel, or cancellation that races an unclassified fill is unavailable until its own versioned rule is defined. A venue acknowledgment may be duplicated; an identical scoped fact replays, while the same identity with different scope or quantity is a conflict.

Before releasing Risk capacity, persist a Risk binding from the confirmed cancel fact to the Risk admission token, OMS reservation and caller-selected OMS command ID, including source file identity. Then apply the OMS confirmation and Risk release with idempotent command results. The two journals are not atomic: after either write, any route plan must reject while the confirmed cancel fact is not reflected identically in both journals. Recovery reopens the complete registered source set, validates file identities and the original fact, discovers OMS-only, Risk-only and neither-side gaps, and retries only a previously persisted binding. Missing binding or unavailable source blocks new routing and requires an operator-supplied resolution; it must not guess a token or reservation from an order ID.

Risk release is bounded by the confirmed cancelled residual and can occur once per cancel acknowledgment identity. It reduces only the admission's remaining reserved lots and never below zero. A subsequent Ingress-confirmed fill against a cancelled OMS hold is accepted only if its economic quantity was still covered by that admission. Until a versioned late-fill liability rule proves safe reuse of the released capacity, the released amount remains unavailable for new Risk admissions; a separate `cancelled_pending_late_fill` liability must be tracked. This deliberately does not claim immediate capacity reuse. A later explicit finality rule may free that liability after the venue's correction/late-fill window is known and durably closed.

## Acceptance before executable cancellation

- A cancel request, timeout, disconnect, or local OMS confirmation without a matching durable Ingress fact does not release Risk capacity.
- An identical cancel acknowledgment and command replay after restart changes neither OMS nor Risk quantity twice. A reused acknowledgment ID with different scope or lots fails closed.
- Inject crashes after Ingress classification, Risk binding, OMS confirmation and Risk release. Each restart either recovers a complete prior result or exposes a gap; route planning remains closed until the two journals and source fact reconcile.
- Interleave partial fills before and after cancel confirmation, including duplicates, producer gaps and a late fill consuming OMS cancelled quantity. Check `external + internal + executed + cancelled <= authorized` in OMS and admitted/reserved/liability bounds in Risk at every step.
- Missing, replaced or incomplete registered source sets and ambiguous order-to-token mappings cannot produce a complete scan or new route.
- Run the exact combined HEAD on Linux and macOS in Debug and Release with CMake/CTest and independent review. This ADR alone satisfies none of those runtime gates.

## Deferred decisions

The real venue's cancel acknowledgment payload, finality window, partial cancel semantics and correction protocol need protocol evidence. The implementation must choose an event schema and journal version after that evidence or keep the adapter simulation-only. Cross-host fencing, atomic cross-journal transactions, upstream consumer ACK and production risk limits remain outside this contract.
