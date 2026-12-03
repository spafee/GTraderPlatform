# Simulated OMS and execution flow V1

Scope: versioned logical types for single-host offline simulation. See [OMJ1](OMS_DURABLE_COMMANDS_V2.md) for OMS byte encoding and [Ingress WAL V2](EXECUTION_INGRESS_JOURNAL_V2.md) for source recovery.

## Identities and owners

| Identity | Scope | Authoritative link |
| --- | --- | --- |
| Intent | `(tenant_id, intent_id)` in the Risk ledger | `ExecutionIntentV1` describes account, book, venue, instrument, side, price and open quantity. Risk associates the intent with an admission command and an opaque token local to that Risk ledger. |
| Crossing proposal | Audit envelope plus buy and sell intent IDs | Crossing emits a candidate. `AdmittedPairV1` supplies the two OMS order IDs, revisions and reservation IDs used by the confirmed-pair flow. |
| Order and revision | `(tenant_id, order_id)`, with revision checks on commands and confirmations that supply one | OMS owns the order and its quantities. |
| Reservation | `(tenant_id, reservation_id)` | OMS binds the hold to the order and revision, and binds the peer reservation for an internal pair. Released reservation IDs stay allocated. |
| External route | `plan_id` within the Outbox journal | EMS binds an admitted intent and Risk token to the OMS order, revision and external reservation. The durable Outbox records Ready and the one-time handoff claim. |
| Delivery event and sequence | `EventIdentityV1` is `(tenant_id, producer_id, partition_key, event_id)`. A durable Ingress stream adds an epoch to `(tenant_id, producer_id, partition_key)`. | Ingress owns sequence and WAL durability. Scope a historical event to its source epoch with `SourceEventKeyV2` or the per-leg epochs in `PairBindingV2`. |
| External execution | `(tenant_id, venue_id, venue_session_id, execution_id)` in the Fact Ledger and scoped OMS commands | A normalized `TradeReportV1` references its OMS order and revision. The Fact Ledger stores the validated economic fact. The same tuple identifies a correction target in `ExecutionTargetKeyV2`. |
| OMS command | `(tenant_id, command_id)` for deduplicated commands | OMS stores the payload and first result. An exact successful retry returns `Replay`, an exact rejected retry preserves its status, and different arguments return `IdempotencyConflict`. |

The legacy OMS external fill path uses zero venue and session in the OMS execution key. Internal pair fill identities are tenant-scoped in OMS. The scoped external fill, correction and cancellation paths carry venue/session identity explicitly.

The shared `contracts::Side` encodes Buy and Sell. `ExecutionIntentV1` and `TradeReportV1` use unsigned integer lots and signed integer ticks under the configured instrument. Order quantity and reservation accounting use lots. Report input requires positive price and quantity. See [Execution fact ingress V1](EXECUTION_FACTS_V1.md) for event conflict and sequence status.

## Confirmation and replay

OMS reserves both sides of an internal pair in one operation. The quantity equation is `internal + external + executed + cancelled + available = order.lots`. The confirmed-pair service reads both source facts and validates their order/revision, account, venue, instrument, side, reference price, quantities and internal reservations before transferring equal lots to executed. The registered recovery entry point reopens the declared sources and rechecks recovery policies and WAL evidence before scanning pair checkpoints. V9 external route evidence is incompatible with either leg of an internal pair.

The external flow binds a Risk admission, a durable OMS hold and an Outbox plan before the simulator generates a report. Ingress returns `DurableCommitted` after local WAL sync and publishes the validated fact at `BusinessApplied`. The scoped Risk/OMS reconciliation flow uses the durable fact, route binding and a caller-supplied OMS command ID. The legacy `apply_confirmed_external` entry point rechecks a recovered V9 witness and requires its reservation ID to match the admitted hold. OMS retains the remaining hold while cancellation is pending. Applying a BusinessApplied fill moves its quantity to executed. Applying cancel confirmation moves the residual hold to cancelled. A later accepted fill can consume that cancelled residual under the simulator's ordering contract.

## Verification

- [Execution flow](../../tests/execution_flow_test.cpp) covers internal confirmation, paired and external replays, conflicting source or reservation evidence and V9 authority.
- [Cross-journal recovery](../../tests/cross_journal_recovery_test.cpp) covers paired recovery and registry preflight, including source authority revoked after opening.
- [Combined acceptance](../../tests/risk_correction_combined_acceptance_test.cpp) generates a Crossing proposal, then runs the candidate's OMS pair reservation and an external reservation concurrently against the same order. It reopens OMS, Risk, Ingress and Outbox after a partial fill while the venue cancel is pending. The remaining hold still blocks both legs of an internal reservation, the repeated fill and stale report leave the same facts, and the Unknown Outbox offers no new claim. It then drives cancel confirmation, the late fill and correction through Position and Settlement. A fresh child checks durable replay and the losing command's first result. When the internal contender wins, the fixture releases its holds before retrying external admission. Pair application is covered by the execution-flow and cross-journal fixtures above.
