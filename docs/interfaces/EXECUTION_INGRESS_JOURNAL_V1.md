# Durable execution ingress journal V1

Status: proposed local simulation contract; not a network schema or production storage guarantee.

## Scope and ownership

`ExecutionIngressJournal` owns one raw input stream identified by `(tenant_id, producer_id, partition_key, epoch)`. It persists normalized `TradeReportV1` input and its producer sequence. `ExecutionFactLedger` owns the deduplicated economic facts produced by applying those reports. This increment does not map raw transport messages or support non-economic classifications.

The first accepted report establishes the local sequence baseline. Each following report must be exactly the next sequence. A gap returns `SequenceGap`; a stale sequence is rejected; neither writes a frame. Exact durable retries return `Replay`. A changed payload with the same event identity returns `IdentityConflict`.

## Acknowledgments

1. `TransportAccepted`: the local caller supplied an input; this does not prove durable storage.
2. `DurableCommitted`: the complete V1 frame and commit marker were written and `fsync` returned successfully. `commit_durable()` exposes this boundary.
3. `BusinessApplied`: the durable report was appended to the process-local fact ledger. `apply_committed()` exposes this stage; `append()` runs both stages in order.

Write, `fsync`, or recovery failure is fail-closed. A failed write or sync never returns `DurableCommitted`; the instance stops accepting records until reopened. If a sync error leaves commit durability uncertain, recovery decides from the on-disk frame and exact retries remain idempotent.

## V1 file format and recovery

Each frame is fixed length and encoded big-endian:

`GTW1 | frame_length:u32 | format_version:u16 | epoch:u64 | EventEnvelopeV1 fields | TradeReportV1 fields | CRC-32:u32 | commit_marker:u32`

Length and format version are checked before decoding; checksum covers the header and payload. Unknown versions are rejected. Recovery replays only complete frames with a valid checksum and commit marker. Bytes left at the end that do not form a complete frame are treated as an uncommitted final write, removed with `ftruncate`, and synced before the journal becomes healthy. A complete malformed/corrupt frame, sequence discontinuity, stream mismatch, or business conflict fails closed without skipping the record.

The file format is independent of C++ object layout. It is V1 only; no migration tool or backward compatibility beyond rejecting unknown versions is supplied here.

## Explicit limitations

One local stream and one serialized caller only; concurrent calls and cross-process writers are unsupported, and there is no multi-writer fencing. Source backfill, timeout/quarantine, non-economic record classification, persistent business-rejection state, multi-partition fairness, distributed replication, gateway integration, and live trading are also out of scope. A local `fsync` does not imply cross-node durability or a production RPO guarantee.

## Acceptance scenarios

- Durable append and restart replay restore the sequence watermark and exactly one economic fact.
- A crash after `DurableCommitted` and before `BusinessApplied` replays the fact once.
- Exact retry is a replay; sequence gap leaves file size, watermark, and ledger unchanged.
- A truncated final write is removed while earlier committed facts remain.
- A complete checksum/marker failure or unknown version stops recovery without applying that frame.
