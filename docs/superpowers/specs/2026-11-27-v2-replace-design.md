# Offline V2 Replace design

## Intent and boundary

Extend the existing single-stream, single-correction Reverse path so a simulated venue can replace the **total** quantity and price of one previously applied external fill. The original `TradeReportV1` stays immutable. The corrected quantity is an effective total, never an additional fill. This is an offline contract; no real venue adapter or order transmission is enabled.

Issue #5 and ADR-0007 define the required authority split: GTW owns the raw producer sequence, GTC2 owns the derived correction record, the logical ledger validates revisions, OMS owns executed and held quantities, GTR2 owns the cross-journal consumed marker, and Position Projection derives signed lots only after all required evidence agrees. Issue #4 ingress and the existing V1 path remain intact.

## V2 event

Add `CorrectionKindV2::Replace` and a **complete** replacement payload: account ID, instrument ID, side, order ID, order revision, quantity lots, and price ticks. Define this shared value in `schemas` so Execution, OMS and Position use one field contract. All fields are explicit in the versioned GTW and GTC2 frames and in payload equality for replay. A Reverse has no replacement payload. The offline Replace format accepts only predecessor revision 0 and revision 1; its target and original source key must match the immutable original. A later revision needs a new supported contract and is rejected before durable commit. This slice publishes only one correction per stream.

The offline OMS operation accepts a replacement only when account, instrument, side, order, and order revision match the original fill and existing order. GTR2 first compares those fields with the immutable original fact and supplies its original price to OMS. OMS independently verifies the order and hold association, and persists both original and replacement prices. It rejects zero quantity, price ticks at or below zero (matching `TradeReportV1` validation), identity reuse with changed payload, and an increase beyond available external hold plus recoverable cancelled capacity. A changed account, side, instrument, order, or revision remains unavailable until an adapter-specific mapping and OMS transfer contract is designed. The complete payload is still carried so these mismatches are explicit and auditable.

When replacement quantity increases, OMS consumes active external hold first, then cancelled lots, following its existing fill rule. When it decreases, OMS returns the difference to cancelled lots if cancellation was confirmed; otherwise it returns the difference to active external hold, including while cancellation is pending. This preserves the existing Reverse restoration rule. Every adjustment checks overflow and maintains `available + external + internal + executed + cancelled == order.lots`. A price-only Replace has zero quantity movement but still records the new price and correction ID.

OMJ v1-v5 frames remain 100 bytes. A new type-16 Replace command uses an explicit v6, 140-byte frame with 15 64-bit arguments: command ID, tenant, venue, session, execution ID, correction ID, original lots, replacement lots, account, instrument, order ID, order revision, side, original price bits, replacement price bits. Its header length and version select the decoder; CRC and commit marker cover all arguments. Old command types continue writing v5 frames; recovery accepts both lengths in one append-only file. OMS stores a scoped `(tenant, venue, session, correction ID)` record with the full command payload and exposes a read-only proof query that checks target execution, order/hold association, old and new lots, identity fields and both prices. Duplicate command IDs return their first durable result; duplicate scoped correction IDs with changed payload return conflict even if the caller uses a new command ID.

## Durable sequence

1. Persist the GTR2 binding (target, original and correction source keys, correction ID, stable OMS command ID) before exposing the correction.
2. Commit the logical Replace in GTW on the original producer sequence. `DurableCommitted` confirms only that frame.
3. Commit the identical logical payload in GTC2. Replay requires byte-equivalent logical fields; conflicting reuse fails closed.
4. Rebuild the logical chain from the original fact and GTC2. Validate predecessor revision and full replacement payload.
5. Apply one dedicated durable OMS Replace command, idempotent by both command ID and scoped correction ID. Move only the difference between executed and held/cancelled buckets; do not call an ordinary fill or Reverse command. A rejected operation retains its first result across restart, returns `OmsRejected`, leaves GTR2 unconsumed, and keeps Position unavailable. Retrying the same command cannot later change quantities; repair requires an explicit new correction/reconciliation decision, not silent command mutation.
6. Fsync the GTR2 consumed marker. After OMS fsync but before marker fsync, restart retries the same OMS command and observes Replay without moving quantity again. An uncertain marker requires recovery, not a consumer ACK.
7. Publish V2 signed lot delta only if GTW, GTC2, logical chain, OMS replacement record, and GTR2 consumed marker all agree. GTW sequence completeness and named file identity checks still apply.

GTC2 and GTW readers must continue to recover existing Reverse frames. New frames use explicit new format versions and lengths; complete corrupt frames fail closed, while a torn final frame follows the established truncation rule. OMJ reads v1 through v5 and writes a new version for Replace. GTR2's existing binding format can be reused because kind and payload are verified against GTW/GTC2 and the OMS command record; a mismatched kind or payload must fail closed.

## Acceptance evidence

- Original buy 4 lots replaced with 3 yields OMS executed 3 and Position +3; original sell 4 replaced with 5 yields executed 5 and Position -5 when capacity exists.
- Replaying the same correction, using a different command ID for the same correction ID, reusing source event ID with changed quantity/price, or reusing correction ID with another target cannot change quantity twice.
- Missing original, predecessor gap, fork, cross-stream target, changed account/side/order, insufficient capacity, and extra pending GTW event leave Position unavailable.
- Crash after GTW, after GTC2, after OMS fsync, and during GTR2 marker fsync recovers deterministically; torn and corrupt GTW/GTC2/OMJ/GTR2 files follow their documented fail/repair boundaries.
- Restart and repeated replay preserve OMS executed/held/cancelled conservation and projected lots. Path replacement fails closed at each journal boundary.
- macOS and Linux Debug/Release exact-head CMake build, CTest, PR CI and review are required before integration. Local macOS evidence alone is not cross-platform acceptance.

## Open beyond this slice

Multiple corrections per execution, changing account/side/order, internal pair corrections, multi-source SnapshotToken/Completeness, global consumer ACK, raw venue protocol evidence and a production adapter remain open. This design must not be reported as completing Issue #5 or the entire daily development backlog.
