# ADR-0006: Replayable execution position delta

Status: Proposed; offline simulation only.

## Input and authority

`PositionDeltaProjectionV1` rebuilds from the `ExecutionFactLedger` owned by one healthy `ExecutionIngressJournal`. That ledger contains only `BusinessApplied` economic `TradeReportV1` facts; a merely `DurableCommitted` input does not change the projection. The ledger owns economic fact identity and deduplication, while the OMS owns order and reservation state. This projection owns neither. It does not accept a Crossing proposal or simulated Gateway candidate as a fill.

The V1 source identity is the immutable event key `(tenant_id, producer_id, partition_key, event_id)` inside each fact's versioned envelope. The Ledger additionally rejects a reused `(tenant_id, venue_id, venue_session_id, execution_id)` for a different event. The projector takes a locked, deterministic Ledger snapshot; on restart the Ingress WAL replays that Ledger and the projector rebuilds from its facts. `source_fact_count` and `source_sequence` expose the resulting fact count and the Ingress classified raw sequence for audit. These are observed source markers, not a persisted subscriber offset.

## Arithmetic and query

The projection groups by `(tenant_id, account_id, instrument_id)` and sums integer lots: Buy adds, Sell subtracts. It fails closed if a quantity or intermediate sum exceeds signed 64-bit range. `delta_lots` returns unavailable for a key with no observed facts; a recorded zero means observed buys and sells netted to zero. The result is **net executed-lot change** from the supplied Ingress stream, not the account's settled opening balance, close/open classification, cleared position, cash, margin or PnL.

The cross-journal test also observes a real recovery lag window: two Ledger facts already yield +30/-30 deltas while OMS executed lots remain zero. This is a pending OMS reconciliation state, not proof that the pair has completed. It then rebuilds after OMS confirmation and across three process restarts. The confirmed simulated pair consistently yields +30 lots for the buy account and -30 for the sell account; OMS execution remains 30 per leg and repeated delivery does not add another position delta. A separate boundary test keeps the delta unavailable at `DurableCommitted`, makes it visible after `BusinessApplied`, and verifies replay after restart.

## Correction and next contract

V1 `TradeReportV1` has no correction link, reversal kind or venue protocol evidence. A correction must therefore not be encoded as an ordinary V1 trade. A later version needs an immutable correction event naming the original economic identity, its own source identity and schema version, and explicit reversal/replacement arithmetic. The Fact Ledger must validate that chain before the projection consumes it. Until then, this module is simulation only. Multiple partitions require a versioned subscription registry and a consistent cross-stream snapshot; no global position or exactly-once claim follows from this single-stream rebuild.
