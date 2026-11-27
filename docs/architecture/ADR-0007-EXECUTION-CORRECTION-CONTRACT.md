# ADR-0007: Versioned execution correction contract

Status: Proposed contract. A local, offline Reverse prototype has GTW version 3 logical correction receipt on the original ProducerSequence stream, a GTC2 correction journal, logical chain validation, scoped OMS fill/reverse commands, a single-correction GTR2 binding/checkpoint, and a single-stream position rebuild. It is not a complete production correction path. Replace, raw venue-message evidence, multi-source checkpoint coordination, venue adapter mapping, and the required validation matrix remain open.

## Authority and trigger

A venue may cancel or correct an execution after the original `TradeReportV1` became `BusinessApplied`. That later message must be an immutable **new event**, never an edit to the GTW1 input or the existing Fact Ledger entry. Ingress owns the raw stream sequence and durable receipt; the Fact Ledger validates the economic chain; OMS owns the order fill and reservation adjustment; Position Projection derives the effective lots from validated facts. A Crossing candidate or a locally inferred price change is not a correction trigger. Actual venue protocol identity and correction semantics must be supplied by an adapter before this contract can be enabled outside simulation.

## Proposed V2 logical event

The wire schema is not specified by a C++ struct. A future versioned ingress format must carry these logical fields explicitly and retain the raw venue message for audit:

| Field | Required meaning |
| --- | --- |
| `schema_version`, `event_kind` | New correction schema version; `Reverse` or `Replace`, never a V1 ordinary trade kind. |
| `source_event_key` | Immutable `(tenant_id, producer_id, partition_key, epoch, event_id)` plus raw producer sequence. It identifies this correction delivery, not the original execution. |
| `correction_id` | Stable idempotency key scoped by `(tenant_id, venue_id, venue_session_id)`; identical redelivery must replay the first result. |
| `target_execution_key` | `(tenant_id, venue_id, venue_session_id, execution_id)` of the original economic execution. |
| `target_source_event_key` | Original immutable event key plus the GTW source epoch, so reused venue identifiers cannot silently retarget a chain. V2 Ledger storage must retain that epoch; the current V1 Ledger snapshot does not. |
| `revision`, `predecessor_revision` | Monotonic chain position. The original trade is revision 0; each correction names exactly the accepted previous revision. |
| `replacement` | For `Replace`, a complete corrected account, instrument, side, order/revision, integer lot quantity and tick price. For `Reverse`, absent. Partial patches are forbidden. |
| `reason`, `venue_evidence` | Versioned reason and raw protocol reference; unavailable evidence blocks production mapping rather than being fabricated. |

The original execution key remains stable across revisions. `correction_id` is not a replacement `execution_id`, and a corrected lot quantity is the new **total effective quantity**, not a delta to append. Changing tenant or target execution identity is invalid. Account, instrument, side or order changes require an adapter-supported venue correction and OMS validation; the projector must not accept such changes by itself.

## Acceptance and replay rules

The Ledger admits a correction as `BusinessApplied` only after finding its target original and exact predecessor revision. An identical `(source_event_key, correction_id, payload)` is a replay. Reuse of either key with different content, a fork at one revision, a revision gap, or a target mismatch is a conflict. Arrival before the original or a predecessor remains pending/quarantined with an explicit backfill request; it must not affect OMS or Position Projection. Reconnect epochs remain part of source identity and cannot reset the correction chain. A recovered WAL must reconstruct the same accepted chain and conflict state before any consumer ACK advances.

The effective contribution of a validated chain is the latest accepted revision: original V1 trade until corrected, zero after `Reverse`, or the full `replacement` after `Replace`. Rebuild subtracts the prior effective contribution and adds the new one using checked signed arithmetic. It must not append a second independent trade. If a subscribed chain is incomplete or conflicting, the affected projected position is unavailable; zero must not stand in for missing evidence. A corrected fill needs a separate durable OMS correction command and cross-journal checkpoint, idempotent on `correction_id`, before it can be reported reconciled. Reusing `apply_pair_fill` or `apply_external_fill` would double count.

## Required verification before enabling V2

Tests must cover identical redelivery, changed-payload reuse, correction before original, predecessor gap, two competing revisions, reverse and replacement arithmetic, changed account/side rejection or explicit OMS handling, crash after Ingress durability, crash after Ledger application, crash after OMS correction fsync but before ACK, checkpoint fsync uncertainty, and repeated restart. Run the combined Linux/macOS Debug/Release matrix on the exact PR head. The current V1 ingestion and projection remain unchanged until the V2 wire format, venue adapter mapping, Ledger chain validator and OMS correction operation exist and pass those tests.

## Offline prototype boundary

GTW version 3 records the logical Reverse payload on the same durable ProducerSequence stream as ordinary trades and non-economic events. Its receipt is checked for gaps, event-ID reuse and replay across kinds; it does not yet retain an adapter's raw venue bytes or evidence. GTC2 is a separate derived correction journal and does not own that sequence watermark. Either journal's `DurableCommitted` is not a consumer ACK or proof that OMS and Position Projection applied the correction. GTW's contiguous `last_classified_sequence` stays behind an unresolved correction; it is not advanced by GTR2 in this slice. The single-stream V2 projector returns unavailable if a GTW correction lacks a matching GTC2 record, or if its original, correction chain, OMS reverse, or GTR2 consumed marker is missing or inconsistent. It also requires every durable sequence to be classified, except the final Reverse sequence covered by GTR2; a later durable pending event makes the projection unavailable. It rechecks the sequence watermarks and named GTW/GTC2/OMJ/GTR2 file identities before returning, and fails closed after path replacement. A caller omitting GTR2 can only rebuild an uncorrected stream.

For one offline correction, the GTR2 binding is fsynced before the correction is exposed. It fixes the target, original source key, correction source key, correction ID and stable OMS command ID. Reconciliation requires the recovered GTW original and raw logical correction to match the GTC2 chain, applies the durable OMS reverse, then fsyncs a consumed marker. It checks the named GTW/GTC2/OMJ file identities before reconciliation, again before a new marker, and before returning Replay for a previously consumed correction. If marker fsync fails or its tail is torn, recovery rechecks the same binding and retries the idempotent OMS command; a complete corrupt marker or mismatched identity fails closed. A checkpointed binding is checked against the present Ingress and OMS state without reapplying. This is a single-stream local audit checkpoint, not the raw ingress sequence ACK or a concurrent multi-source snapshot token.

The offline V2 OMS commands identify external fills and corrections by `(tenant_id, venue_id, venue_session_id, execution_id or correction_id)`. The legacy V1 command path retains its older tenant/execution scope for existing journals. Do not enable the V2 path for a venue until raw protocol evidence, multi-source completeness, and the full verification requirements above are satisfied.
