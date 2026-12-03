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

The simulator's quantity invariant is:
\`external_hold + internal_hold + executed + cancelled + available = original_lots\`.
All values are unsigned integer lots with instrument-specific units; do not use for multi-asset conversion without Instrument Master metadata.

Idempotency is scoped to \`(tenant,command_id)\`. An exact retry of a successful command returns \`Replay\`; an exact retry of a rejected command returns its first rejection, even if order state has since changed. Different arguments with the same ID return \`IdempotencyConflict\`. Rejected commands with valid IDs are recorded, including \`NoCapacity\` and \`NotFound\` (client must use a *new* ID for a different admission attempt). In direct ReservationLedger use, this result cache is process-local; the durable wrapper journals results and rebuilds it after restart. OMS \`Side\` is the same strong type as \`contracts::Side\` used by Crossing and execution facts. Reservation IDs are tenant-scoped and tombstoned after release. Order revision mismatches are rejected. Internal pair allocation uses one local mutex; this is NOT a cross-node atomic commit. Distinct account/venue/instrument and buy/sell validation are minimal checks, NOT authorization.

## Boundaries of the first implementation
- Not connected to risk tokens, compliance authorization, a real gateway or settlement. The offline flow validates normalized Ledger facts; it does not authenticate a venue feed.
- The local OMS journal supports restart replay, but not fencing across failover, live cancel-replace across revisions or floating risk reservations.
- In the simulator, external holds remain until explicit release, confirmed fill, or cancel confirmation. Do not infer a market acknowledgment from an OMS request.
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

## 2026-11-21 offline recovery increment

The original process-local statement above describes the first slice. `DurableReservationLedger` now wraps every simulator mutation with a single-writer, mutex-ordered command/result journal. It returns a business result only after the fixed-size frame and commit marker are written and the local file is fsynced. Recovery replays commands in recorded order and checks each recomputed result against the stored result. A corrupt committed frame, unknown version, result mismatch or writer contention fails closed. A truncated final frame is removed and fsynced before acceptance. The wrapper never exposes mutable access to its underlying ledger. This preserves successful and rejected command outcomes, holds, executed quantity and cancel-pending state across simulator restart. The process-local `ReservationLedger` remains available for focused unit tests; callers needing restart semantics must use the durable wrapper.

The next simulator slice adds an external cancel-pending lifecycle. `request_cancel_external` retains the full hold; a confirmed late fill moves only its quantity from external hold to executed; `confirm_cancel_external` moves the residual hold to cancelled. `release_external` rejects a pending cancellation. The legacy unscoped external execution ID is deduplicated against internal fills; the V2 venue/session-scoped key is independent, with its previous OMJ type-14 first outcomes retained on replay. `apply_confirmed_external` checks a BusinessApplied ingress fact against the OMS order and external reservation before calling the OMS fill operation. The `OMJ1` command journal writes format version 3 for these new command types and still reads versions 1 and 2. This does not establish venue cancel acknowledgments or authorize live routing; the application must supply an authenticated venue adapter and map its confirmation semantics before use outside the simulator.

If a BusinessApplied fact was delayed in application until after a simulated cancel confirmation, its quantity is reclassified from that reservation's cancelled residual to executed. This preserves the order quantity invariant and avoids a Ledger/OMS mismatch; the correction is bounded by the reservation's remaining cancelled quantity and execution ID deduplication. A venue adapter must establish the authoritative event order before using cancel confirmation in production. The test does not establish that a real venue can report a fill after its cancel acknowledgment.

## Current contract references

[OMJ1 compatibility](../interfaces/OMS_DURABLE_COMMANDS_V2.md) specifies the supported frame versions and current writer choices. [Simulated OMS and execution flow](../interfaces/EXECUTION_FLOW_V1.md) specifies identity scopes, linked authorities and the current local acceptance evidence.
