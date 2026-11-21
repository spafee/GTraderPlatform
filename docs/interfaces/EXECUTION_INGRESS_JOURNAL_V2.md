# Durable execution ingress journal V2

Status: proposed single-process simulation contract. This is a disk format, not a venue protocol or production storage guarantee.

## Ownership and sequence

The journal takes a nonblocking exclusive advisory lock on its WAL file before recovery. A competing local writer returns `WriterBusy`, remains unhealthy, and cannot acknowledge input. Closing the owner releases the lock. Callers must not replace or remove the WAL path while it is open; the lock is inode scoped and does not fence remote hosts.

One journal instance owns a configured `(tenant_id, producer_id, partition_key, epoch)` stream. The first accepted record establishes its local sequence baseline; each subsequent record must have the next raw producer sequence. A gap returns `SequenceGap` without writing or applying the input. The caller must obtain and retry the missing input; this prototype does not issue backfill requests. A stale or changed input, or an event ID reused across trade and non-economic records, is rejected. A fresh process recovers the raw durable sequence from the WAL. `last_classified_sequence()` records the highest raw record classified and applied by this process; recovery reclassifies every valid frame in order. The economic `ExecutionFactLedger` remains a separate projection and need not contain a fact at every raw sequence.

`append(TradeReportV1)` records a trade. `append_non_economic(EventEnvelopeV1)` records an envelope-only informational classification, consumes its raw sequence, and creates no economic fact. The latter is only safe for a caller that has already classified the source message as non-economic; this library does not parse or authenticate a venue payload. `Seq10 trade → Seq11 non-economic → Seq12 trade` therefore produces raw watermark 12 and exactly two economic facts, including after restart.

## Durable frame and acknowledgments

`gap_state()` exposes a persisted `GTG1` sidecar scoped to tenant/producer/partition/epoch. Its 76 bytes contain those keys, expected and first observed raw sequence, first/last request timestamps, attempt count and CRC. `next_backfill_request(now_seconds)` returns `Request` only after persisting an attempt; it waits at least five seconds between requests, caps requests at three, and returns `TimedOut` after 60 seconds. `service_gap()` calls a supplied `BackfillTransport` for exactly `expected..observed-1` and reports transport failure, exhaustion or timeout through `alert()`. Requests are recorded before delivery, so a crash before delivery conservatively consumes one attempt. The adapter owns alert deduplication and the venue protocol; the test adapter is simulation-only. Restart restores the attempt budget. A filled gap clears the sidecar only after the missing frame is durable; recovery reconciles a crash between those operations.

New frames are fixed 160-byte big-endian V2 records:

`GTW1 | frame_length:u32 | format_version:u16=2 | epoch:u64 | kind:u8 | EventEnvelopeV1 fields | TradeReportV1 fields | CRC-32:u32 | commit_marker:u32`

Kind `1` is a trade; kind `2` is non-economic. Kind `2` requires all trade fields to be zero; its envelope is the classification record. The CRC covers every byte before the CRC. A V1 frame is 159 bytes with no kind byte and is interpreted as a trade. A single file may contain V1 followed by V2 frames. Unknown versions or kinds fail closed.

`TransportAccepted` is a local receipt only. `commit_durable()` returns `DurableCommitted` only after the complete frame and commit marker have been written and `fsync` has succeeded. `apply_committed()` then applies a trade to the process-local ledger or records a non-economic classification; `BusinessApplied` acknowledges that stage. The combined `append()` returns status `DurableCommitted` with ACK level `BusinessApplied` for a trade. `append_non_economic()` returns status `ClassifiedNonEconomic` with ACK level `BusinessApplied`. An exact retry returns `Replay` and creates no further fact.

An I/O failure fails the instance closed and never reports a new durable ACK. If a short write reached the file, restart removes the incomplete tail before accepting more input. Recovery checks frame length, version, CRC, commit marker, stream, epoch, raw sequence, and trade application. A complete malformed frame or business conflict fails closed without skipping it. Every restart replays the valid prefix in order into a fresh in-memory ledger; the classified watermark is reconstructed rather than stored in a separate unsynchronized checkpoint.

## Tests and limits

A committed trade that fails ledger application remains in the WAL. `quarantined_report()` and `quarantine_reason()` expose the offending input and deterministic reason in the failed instance and after restart; the journal refuses later input. The optional `before_sync` fault hook only injects failure; success still executes the real file `fsync`.

The matching `GTQ1` quarantine marker is a 36-byte big-endian sidecar: magic, epoch, event ID, producer sequence, rejection status, CRC-32. It is file-synced and renamed before directory sync. Recovery recreates it after a crash between WAL commit and business application, or compares it byte-for-byte with the derived conflict. An unrelated marker prevents reopening. `prepare_repair_candidate(corrected_report, new_path)` requires the exact original envelope, verifies the source frame's checksum and payload, and writes a new exclusive WAL containing the valid prefix and corrected report. The original WAL and marker remain unchanged. A human must audit the candidate before switching a simulator to its path; no live promotion is provided. Deleting the marker or truncating the WAL is not a supported repair.

CTest covers the mixed sequence, V1 read compatibility, process kill after durable ACK, duplicate restart replay, corrupted committed frames, torn tails, and a file size limit that causes a short write. The file size limit simulates an exhausted write allowance; it is not a real disk-full or `fsync` fault. Single externally serialized caller and one local stream only. The current interface lacks automatic bounded backfill, persistent gap/quarantine state, safe classification of invalid trade payloads, cross-process fencing, venue identity normalization, and multi-partition recovery. A complete business-invalid trade can be durable and then fail recovery closed; an operator repair path is still required. A local `fsync` does not prove replicated durability or live trading readiness.
