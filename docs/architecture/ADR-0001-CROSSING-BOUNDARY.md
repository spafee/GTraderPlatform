# ADR-0001: Internal Crossing is a domain, not an EMS-only algorithm

**Status:** Proposed — pending business/compliance/technical sign-off  
**Scope:** Strategy, Risk, OMS, EMS/SOR, Crossing, Gateway, Execution Fact Ledger  
**Date:** 2026-11-13

## Decision

Internal Crossing is a **separate business capability and code module**, orchestrated by the EMS as one possible execution destination. Its runtime placement is a separate concern: co-locating Crossing with EMS in a process is permitted if the contracts and authoritative state ownership are maintained.

- **OMS:** owns order acceptance, parent/child relationship, remaining executable quantity and lifecycle state.
- **Risk:** owns pre-trade admission, limit reservation, exposure updates and kill switch decisions.
- **Compliance:** owns account/product/venue eligibility, conflict checks, required approvals, price formation and audit policy. Any actual internal match must be explicitly permissible under applicable regulations and venue rules.
- **EMS/SOR:** owns routing and the decision to try internal liquidity; if not executable, routes remaining quantity externally only after atomic/order state checks.
- **Crossing:** owns future matching order book, fair-price candidate formation and independent matching rules.
- **Gateway:** owns external protocol sessions/venue order submissions, not economic truth.
- **Execution Fact Ledger:** owns validated immutable execution facts; a Crossing *proposal* must never be recorded as a trade.

## Current implementation boundary

`applications/crossing` exposes a deterministic C++20 `propose()` eligibility predicate returning `Candidate` plus a `ProposalV1` or a reason for rejection. It **does not** reserve inventory, match an executable order, update the OMS, debit risk, send to a venue, create a trade or publish a settlement event. There is no live exchange integration.

V1 checks: valid identity and event envelope; same tenant, distinct accounts, same venue and instrument, opposite sides, nonzero risk token, external permitted-account-pair list and reference price inside both limits; quantity is the minimum of remaining quantities. The purported risk token and policy snapshot are **unverified caller-provided values** at this stage. No real authorization can be inferred.

## Candidate-to-trade protocol (future; NOT implemented)

```
EMS -> OMS: executable quantities / order revisions
EMS -> Risk + Compliance: independently verified admission tokens
EMS -> Crossing: candidate request
Crossing -> EMS: candidate (no economic effect)
EMS -> OMS/Risk: coordinated reserve; unique reservation ID with TTL/fencing
Crossing: atomic match/abort under sequenced matching partition
OMS/Risk: confirm & update reserves, or abort/release
Ledger: consume proven, deduplicated trade facts (NOT candidate)
EMS: route only the verified residual to external Gateway
```

Unknown commit outcomes, failed policy validation, expired price references, non-unique match IDs and unavailable recovery authorities must cause **fail-closed/no automatic external retry** until resolved and reconciled. Design a unified idempotency scope across OMS/Risk/Crossing/Gateway; not just a locally incrementing ID.

## Rejected alternatives

- Crossing solely as a private EMS strategy: confuses execution orchestration with multi-order matching and economic fact ownership.
- Matching candidates directly into the Fact Ledger: cannot establish execution legality or finality.
- Using current `propose()` as a Dark Pool or order internalization facility: no permissions, reservations, pricing governance or audit finality.

## Versioning and compatibility

First contracts are `ExecutionIntentV1`, `EventEnvelopeV1` and `ProposalV1`: **logical in-process C++ types only**, not stable C ABI or wire/storage Schema. They do not replace any GTEP legacy `trading::v*` interfaces. Migrations require contract tests, a versioned adapter and explicit rollback.

## Open questions

Instrument and venue identity; contract lot/tick multiplier; market-pricing admissibility and recency; regulatory account segregation and permitted crossing mechanism; policy snapshot signing/revocation; risk reservation ownership; atomic match/fence after failover; trade finality and reporting obligations; queue/time priority; order revisions and cancellation races; cross-day corrections.
