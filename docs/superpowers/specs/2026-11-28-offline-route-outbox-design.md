# Offline route outbox between OMS holds and simulated Gateway

> **历史记录，停止执行。** GRO1、GRO2 外发和专属验收已退役。下列步骤、命令及未勾选事项仅供追溯。参见[当前架构](../../architecture/CURRENT.md)和[交接 #337](https://github.com/spafee/GTraderPlatform/issues/337)。

## Purpose

The project charter includes an OMS Outbox before EMS/Gateway. The current
offline route planner returns a process-local value after Risk and OMS checks,
and the simulated Gateway can turn that value into a fill. A process crash
between planning and dispatch has no durable record of which plan was made or
whether it was handed to the Gateway simulator. This slice adds an append-only
local handoff boundary. It does not enable a real network send.

## Ownership and states

- OMS remains authoritative for order quantity and external holds; Risk
  remains authoritative for admission and liability. The Outbox owns only the
  proposed route plan and its simulated handoff state. It cannot reserve
  quantity, create fills or release an OMS hold.
- `Ready`: a complete plan, original intent and Risk admission have been
  written and fsynced after `RoutePlannerV1` validated them. An exact repeat
  of the same plan is a replay; a repeated PlanId with different data is a
  conflict.
- `HandoffUnknown`: before returning a plan to the simulator, the Outbox
  durably records that it may have been handed off. Reopening this state must
  never automatically return the plan again. Even if the caller crashed
  before seeing it, the outcome is conservative and requires explicit
  reconciliation or a new, separately authorized plan.
- A failed or uncertain write/fsync gives no successful handoff. Recovery
  parses only complete length/version/CRC/commit frames, truncates a torn
  final frame after the last valid cut, and rejects a complete corrupt frame
  or semantic conflict. The WAL is single-writer and bound to its path/device
  and inode; duplicate writers fail closed.

## Validation

- Enqueue reconstructs the plan through `RoutePlannerV1` using exact
  `ExecutionIntentV1`, `AdmissionV1`, order/revision/reservation IDs, complete
  GTM3/GTS1 source set, current OMS and Risk. It fsyncs the resulting plan
  and the admission/intent identity before making it available for claim.
- Claim uses the route planner's read-only bound-plan verification, including
  exact saved plan fields, rather than appending another Risk binding. If any source
  is missing/replaced, a fill/cancel/correction is unresolved, the OMS hold
  changed, or Risk/OMS diverged, the claim is unavailable and remains Ready.
  After persisting `HandoffUnknown`, it returns the exact saved plan once.
- This is local cooperative ordering, not an atomic transaction across OMS,
  Risk, source WAL and Outbox. The state refers to a simulated handoff and is
  not a venue ACK, order acceptance or proof that a packet was sent.

## Acceptance

1. Strategy quote → intent → durable Risk admission → OMS external hold →
   route plan → Outbox Ready → HandoffUnknown → simulated Gateway fill →
   durable Ingress/OMS/Risk/Position is covered in one offline integration.
2. Restart before claim exposes the same Ready plan; restart after claim
   returns Unknown without an automatic second handoff. Same PlanId and
   payload replays; changed payload conflicts. A plan is not returned when
   enqueue or claim fsync fails, and recovery handles both survival/loss of
   an uncertain complete last frame.
3. Missing/replaced registered source, stale OMS hold, divergent Risk/OMS or
   unresolved confirmed fact rejects claim without advancing Outbox state.
   Complete corrupted frames reject recovery; torn tail is repaired only
   after a prior complete frame.
4. Local Debug/Release tests, exact-head Ubuntu/macOS Debug/Release CI,
   independent review, merge under existing authorization and post-merge CI.

## Limits

No real Gateway adapter, credentials, socket, transport ACK, external retry,
terminal order status, cross-host fencing or production durability claim.
`HandoffUnknown` is intentionally not auto-retriable. Later real venue work
must specify idempotency and authoritative order-status recovery before it
can use an Outbox dispatch path.
