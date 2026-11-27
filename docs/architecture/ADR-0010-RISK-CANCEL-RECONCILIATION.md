# ADR-0010: Durable external cancel confirmation and Risk capacity

Status: Proposed offline contract. This ADR does not authorize venue orders, cancel requests, Risk capacity release, or production use.

## Problem and authority

OMS already has `request_cancel_external` and `confirm_cancel_external`. Confirmation moves the residual external hold to cancelled quantity, while a later confirmed fill can consume that cancelled quantity. Risk currently reserves admitted lots and reduces the reservation only for an Ingress-confirmed fill. It has no cancel release command. Calling OMS confirmation alone is not evidence that a venue cancelled the residual; releasing Risk capacity from that command can admit too much exposure when a late fill arrives.

Ingress owns the durable raw venue receipt and producer sequence. The Fact Ledger owns the immutable confirmed business fact and deduplication. OMS owns order quantity, hold and cancel state. Risk owns admission and lot capacity. Neither OMS nor Risk may manufacture a venue cancellation from a local request, timeout, transport disconnect, or absence of a fill.

## Proposed contract

Introduce a versioned `ExternalCancelConfirmedV1` economic input in a separate implementation slice. Its immutable identity includes tenant, venue, venue session, producer/partition/epoch/sequence, event ID and a venue cancel acknowledgment ID. Its scope includes account, order ID and revision, reservation ID, side, instrument, and the venue-reported cancelled residual lots. The input references the original OMS cancel request ID. Ingress must durably classify it before either OMS or Risk applies the cancellation. An acknowledgment without all scope fields, or one that cannot be tied to a registered source and live OMS hold, is quarantined rather than inferred from order fields.

The first supported rule is a full residual cancellation of one external reservation. The cancelled quantity must equal the OMS hold's remaining active lots at the confirmed input's observed cut. The current `confirm_cancel_external(command_id, tenant, reservation)` cannot enforce that equality: it cancels the hold's quantity at application time. The implementation must add an atomic expected-lots and observed-cut precondition to the OMS command, or serialize all fill and cancel application for that reservation across validation and confirmation. A mismatch quarantines the fact and keeps routing closed; it must never let OMS record one quantity while Risk transfers another. A partial venue cancellation, replace, correction, multi-order cancel, or cancellation that races an unclassified fill is unavailable until its own versioned rule is defined. A venue acknowledgment may be duplicated; an identical scoped fact replays, while the same identity with different scope or quantity is a conflict.

Before changing Risk capacity classification, persist a Risk binding from the confirmed cancel fact to the Risk admission token, OMS reservation and caller-selected OMS command ID, including source file identity. Then apply the OMS confirmation and Risk active-to-liability transfer with idempotent command results. The two journals are not atomic: after either write, any route plan must reject while the confirmed cancel fact is not reflected identically in both journals. Recovery reopens the complete registered source set, validates file identities and the original fact, discovers OMS-only, Risk-only and neither-side gaps, and retries only a previously persisted binding. Missing binding or unavailable source blocks new routing and requires an operator-supplied resolution; it must not guess a token or reservation from an order ID.

The confirmed cancellation moves at most the admission's active reserved residual into a durable `cancelled_pending_late_fill` liability once per cancel acknowledgment identity. Active reserved lots never go below zero, and both active reserved and this liability count against the same Risk limit; the transition does not free capacity for new admissions. The current Risk `consume_fill` accepts only active remaining lots, so the implementation must add a distinct durable late-fill transition: an Ingress-confirmed fill first consumes active remaining lots and then, when the OMS hold is confirmed cancelled, consumes any residual from this admission's pending-late-fill liability. Its scoped execution identity must be deduplicated across both paths, and Risk/OMS must agree on the same lots after replay. A late fill exceeding active plus liability fails closed. A later explicit venue finality rule may free the unconsumed liability after the correction/late-fill window is known and durably closed; no immediate reusable-capacity release is claimed.

## Acceptance before executable cancellation

- A cancel request, timeout, disconnect, or local OMS confirmation without a matching durable Ingress fact does not release Risk capacity.
- An identical cancel acknowledgment and command replay after restart changes neither OMS nor Risk quantity twice. A reused acknowledgment ID with different scope or lots fails closed.
- Inject crashes after Ingress classification, Risk binding, OMS confirmation and Risk active-to-liability transfer. Each restart either recovers a complete prior result or exposes a gap; route planning remains closed until the two journals and source fact reconcile.
- Interleave partial fills before and after cancel confirmation, including duplicates, producer gaps and a late fill consuming OMS cancelled quantity. Check `external + internal + executed + cancelled <= authorized` in OMS and admitted/reserved/liability bounds in Risk at every step.
- Insert a confirmed fill between cancel-fact validation and OMS confirmation; the expected-lots/cut check must reject or serialize it, without a mismatched Risk transfer or new route.
- Missing, replaced or incomplete registered source sets and ambiguous order-to-token mappings cannot produce a complete scan or new route.
- Run the exact combined HEAD on Linux and macOS in Debug and Release with CMake/CTest and independent review. This ADR alone satisfies none of those runtime gates.

## Deferred decisions

The real venue's cancel acknowledgment payload, finality window, partial cancel semantics and correction protocol need protocol evidence. The implementation must choose an event schema and journal version after that evidence or keep the adapter simulation-only. Cross-host fencing, atomic cross-journal transactions, upstream consumer ACK and production risk limits remain outside this contract.
