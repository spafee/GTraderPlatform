# ADR-0002: OMS quantity holds across internal crossing and external routing

Status: **Proposed**. Branch: feature/oms-reservation-ledger-v1.

## Ownership
OMS owns order version and allocation of **executable** order quantity. Risk owns capital/limit reservations, separately. EMS owns routing decisions. Crossing owns candidate proposals, never executable trades. Execution Fact Ledger owns validated immutable execution facts.

## First implementation
\`ReservationLedger\` is a deliberately in-memory, single-process, mutex-serialized **simulation** built atop the existing Crossing branch. Its supported commands are:
- register order
- reserve external quantity
- atomically reserve both sides of internal candidate (no transaction across Risk)
- release external or linked internal holds
- cancel unreserved quantity
- snapshot remaining quantities

The invariant for this prototype, which does not yet process confirmed fills, is:
\`external_hold + internal_hold + cancelled + available = original_lots\`.
All values are unsigned integer lots with instrument-specific units; do not use for multi-asset conversion without Instrument Master metadata.

Idempotency is scoped to \`(tenant,command_id)\`. An exact retry of a successful command returns \`Replay\`; an exact retry of a rejected command returns its first rejection, even if order state has since changed. Different arguments with the same ID return \`IdempotencyConflict\`. Rejected commands with valid IDs are recorded, including \`NoCapacity\` and \`NotFound\` (client must use a *new* ID for a different admission attempt). This result cache is process-local and is not restart-durable. OMS \`Side\` is the same strong type as \`contracts::Side\` used by Crossing and execution facts. Reservation IDs are tenant-scoped and tombstoned after release. Order revision mismatches are rejected. Internal pair allocation uses one local mutex; this is NOT a cross-node atomic commit. Distinct account/venue/instrument and buy/sell validation are minimal checks, NOT authorization.

## Consequences / limitations
- Not connected to risk tokens, compliance authorization, matching engine, real gateway, ledger or settlement.
- No durable event journal, WAL, crash recovery, fencing across failover, trusted execution facts, partial fill, cancel-replace across revisions or floating risk reservations.
- In the prototype external holds remain until explicit release. Do not imply market cancel acknowledgment or fill.
- It is forbidden to route live orders using this ledger.
- Do not merge PR as production-ready functionality.

## Acceptance cases
1. Buy and sell opposite sides get one atomic internal hold.
2. Cross competes with external reserve: only one request may reserve overlapping full quantity.
3. Reservation retries do not double count.
4. Stale revision / wrong account / mismatched venue or instrument / overbooking reject.
5. Cancellation cannot touch held quantity.
6. Release both legs; IDs remain tombstoned after release.

## Follow-up
Add authoritative order revisions with partial-fill/correct/cancel fact reducer; durable deterministic command journal/snapshot/replay with corrupt log handling; distributed fencing and recovery; separate, trusted risk-limit reserve and compliance proofs; typed network-neutral schemas with schema evolution tests.
