# Execution fact ingress contract V1

Status: proposed C++20 in-process contract; not a network or durable-storage schema.

## Scope

This increment accepts normalized trade reports into a process-local immutable fact ledger. It establishes replay, identity-conflict, business-execution-id, and producer-sequence behavior. It does not connect to a gateway, mutate OMS orders or reservations, perform matching, derive positions, or claim durable commit.

## Trade report

`TradeReportV1` contains the existing `EventEnvelopeV1` plus venue execution ID, venue session ID, order ID and revision, account, venue, instrument, side, integer quantity lots, and integer price ticks. The envelope tenant is authoritative for tenant scope. Event identity is `(tenant_id, producer_id, partition_key, event_id)`; event sequence scope is `(tenant_id, producer_id, partition_key)`.

Required values are non-zero except a price/quantity must be positive; side must be Buy or Sell; envelope schema version must be 1. All quantities and prices use instrument-defined lots and ticks; this contract does not perform FX, tick conversion, or rounding.

## Append semantics

- A valid new event identity, unique venue execution key `(tenant_id, venue_id, venue_session_id, execution_id)`, and contiguous sequence after the first accepted sequence for its producer partition is appended once.
- Repeating the same identity with identical report contents returns `Replay` and does not append again.
- Reusing an event identity with different contents returns `IdentityConflict`.
- Reusing a venue execution key under another event identity returns `ExecutionConflict`.
- A sequence not greater than the highest accepted sequence for that stream returns `OutOfOrder`.
- A sequence greater than the next expected sequence returns `SequenceGap` and does not mutate the ledger. The missing sequence can be appended and the rejected report retried with its original event identity.
- The first accepted sequence establishes an in-memory baseline; this component cannot detect missing records before that baseline. Durable ingress must recover its starting checkpoint and replay missing source messages.
- Invalid, conflicting, or out-of-order inputs do not change the ledger.
- The ledger serializes concurrent appends with one process-local mutex. Its O(n) conflict and sequence checks are acceptable only for this bounded simulation.

## Explicit limitations

No event correction, trade cancellation, partial-fill aggregation, durable journal/WAL, crash recovery, distributed fencing, authentication, compliance decision, risk reservation, order-state update, or clearing/settlement behavior is implemented. This code is not approved for live routing or production accounting.

## Acceptance scenarios

1. A valid trade report appends and can be read by event identity.
2. Exact replay does not increase the fact count.
3. Same event identity with altered contents is rejected.
4. Duplicate venue execution ID in the same tenant/venue/session is rejected.
5. A lower or equal stream sequence is rejected; a sequence gap is rejected without mutation, then succeeds after the missing report is appended and retried.
6. Invalid identifiers, side, price, quantity, or envelope version are rejected without state change.
7. Two concurrent appends of one report yield exactly one append and one replay.
