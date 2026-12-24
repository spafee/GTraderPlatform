# ADR-0004: Durable single-stream execution ingress journal

> 本文涉及 GRO2 外发、存储门禁及全读专项的内容已失效。见 [ADR 0034](ADR-0034-MEMORY-ONLY-EXECUTION.md)。

Status: **Proposed; simulation-only implementation on `feature/durable-execution-ingress-journal`.**

## Context

The process-local `ExecutionFactLedger` can deduplicate economic facts but cannot prove that an inbound report survived process restart. Issue #4's 2026-11-19 autonomous engineering decision defines `TransportAccepted`, `DurableCommitted`, and `BusinessApplied` as distinct stages and makes durable ingress the owner of raw stream order while the ledger remains the owner of economic facts.

## Decision

Implement a single configured `(tenant, producer, partition, epoch)` stream in `ExecutionIngressJournal`. V1 accepts normalized `TradeReportV1` records. The durable file is an explicit big-endian format, independent of C++ object layout:

`magic[4] | frame_length:u32 | format_version:u16 | epoch:u64 | payload | CRC-32:u32 | commit_marker:u32`

The payload contains the event envelope and all normalized trade-report fields. The whole frame is written, then `fsync` completes before `commit_durable()` returns `DurableCommitted`. Creating/opening the journal also syncs its parent directory. `apply_committed()` applies the durable record to the in-memory fact ledger and returns `BusinessApplied`; `append()` composes both steps for the normal simulator path.

The 2026-11-20 follow-up introduces disk V2: a one-byte kind after the epoch distinguishes a trade from an envelope-only non-economic classification. V1 frames remain readable as trades, and new frames append as V2 without rewriting the file. The Journal owns raw producer sequence and the reconstructed classified watermark. A non-economic message consumes sequence and is not added to the economic ledger. The ledger retains its direct-append gap guard for callers without a Journal; the Journal's ordered replay uses a private ledger path that does not infer raw continuity from economic facts. The caller is responsible for safely identifying an informational source message before using `append_non_economic`.

The 2026-12-02 strict simulated path adds GTW V7 `RawUnclassified` and V8 `EconomicAuthorized`. V7 has the full V2 trade payload with a different version and kind. Its fsync advances only the durable raw sequence. V8 is a fixed frame containing event ID, producer sequence, V7 ending byte offset and V7 CRC, followed by the ordinary frame CRC and commit marker. It must immediately follow its V7 and can classify only that pending raw report. `classify_raw_trade()` requires the caller's background authority callback before V8, fsyncs V8, rechecks authority, then applies the fact. Denied or unavailable evidence leaves V7 durable, no Fact Ledger entry or complete source cut, and the Journal fails closed. Recovery never converts a bare V7 into a fact, even when current evidence later becomes favorable. A complete V8 is replayed into the Ledger only with a supplied callback that currently authorizes the report; otherwise recovery fails closed and exposes no usable cut. This favors source unavailability over an unsupported economic claim. Older non-strict V1/V2 sources remain readable, but non-strict recovery of V7/V8 is not allowed.

The V8 marker records a prior authorization decision and exact raw frame, but not a self-contained historical GRO2/source authority witness. Current evidence is rechecked on every recovery, so missing or changed authority can block previously marked facts. The full raw payload is a normalized `TradeReportV1`, not venue wire bytes. A raw report with no V8 requires explicit reconciliation before the source can progress. Risk/Settlement source consumers must treat a missing complete-prefix cut as unavailable; some older observer APIs intentionally return unavailable on V7/V8 until their authority integration is extended. This is still an offline simulator boundary, not a live trading acceptance.

The first observed sequence is the configured stream's local starting baseline. Later records must be contiguous. Exact event retries are idempotent; changed payloads and sequence conflicts are rejected without another journal frame. A different stream or epoch cannot be appended to the same instance.

On a raw sequence gap, the journal writes a checksummed `GTG1` sidecar for the configured tenant, producer, partition and epoch. It stores the expected and first observed sequence, first/last request timestamps and used attempt count. `next_backfill_request(now_seconds)` durably records each request before returning `Request`; requests are spaced by five seconds, limited to three, and expire 60 seconds after the first request. `Exhausted`/`TimedOut` never mean business success and do not advance the WAL or ledger. `service_gap()` sends the bounded missing range to a `BackfillTransport` adapter and alerts on transport failure, exhaustion or timeout. The included test adapter simulates a producer; no venue protocol adapter is supplied. Arrival of the missing sequence commits normally and clears the sidecar after WAL fsync. Recovery removes a sidecar already satisfied by a committed WAL frame, otherwise restores the request budget. A corrupt or wrong-stream sidecar fails closed.

On recovery, complete V1/V2 frames are checksum- and marker-checked in order and replayed into a fresh ledger or non-economic classification map. An incomplete final frame is an uncommitted tail: truncate to the last complete committed frame and sync the truncation before accepting more input. A complete bad marker, bad checksum, unknown format version or kind, stream/epoch mismatch, sequence violation, or business-ledger conflict fails closed. No later input is accepted by an unhealthy instance.

Once a WAL contains V7 trade history, later opens preserve that trade
admission policy. A V9 verifier can authorize replay of the individual
witnessed fact. A mixed journal also needs a recovery admission decision for
each legacy economic trade before publishing a complete snapshot. Economic
appends through the legacy entry point are rejected for this source. A fresh
trade enters through the strict raw and classification path. A legacy-only
journal remains readable under the legacy contract. Read-only recovery scans
apply the same admission rules as a full journal open.

A strict worker syncs a GTW V10 policy frame before it becomes ready when
the WAL has no prior V7 history. V10 contains the complete stream identity.
It consumes no producer sequence. New source cuts cover the synced marker
and earlier classified prefix cuts remain valid. A policy-only source has a
nonzero byte cut with sequence zero. Recovery preserves the policy
on an empty or informational-only source. Existing trades before V10 require
ordinary recovery admission. A V1/V2 economic frame after V10 is invalid.
A worker that cannot persist or verify the marker cannot publish readiness.

Route-wired GRC2 storage checks the persisted Unknown route against the
current classified Ingress prefix before writing a fresh economic trade.
The candidate sequence must follow the route's admission cut, and the report
must match the route's session and order identity. If authority cannot be
established for the next report, the writer durably retains a V7 raw frame
and stops with an unclassified source. Neither the GRC2 source witness nor
the Fact Ledger advances. On restart that source exposes the raw report for
reconciliation and withholds the recovered economic snapshot. Authorized
reports retain the existing codec and post-commit source and route checks.
Existing WAL files are left as written.

## Consequences and limits

If a committed trade conflicts with the ledger during business application, the instance retains the report and rejection reason for inspection and fails closed. Recovery deterministically replays the committed WAL prefix and exposes the same offending report/reason on every restart; it never skips that economic input or acknowledges a later one. The original report is durable in the WAL. Other partitions must use separate journal instances/files to remain available.

The quarantine decision is now an adjacent, fsynced `GTQ1` marker containing stream epoch, offending event ID, raw sequence, rejection status and checksum. It is written through a temporary file, renamed, and directory-synced. If a crash occurs after the trade WAL commit but before classification, recovery derives the same conflict and creates the marker. A mismatched or orphan marker fails closed. `prepare_repair_candidate()` accepts an explicit corrected trade with the same raw envelope, validates the original quarantined frame against the audit state, copies the valid prefix to a new exclusive file, appends and replays the correction, and leaves the source untouched. The operator must review this separate candidate and explicitly select it in a simulator; there is no automatic source promotion or live repair.

For deterministic fault tests, the optional `before_sync` callback can inject a failure before the frame `fsync`; a successful callback never substitutes for the real `fsync`. This proves the no-ACK branch on a simulated sync error, not actual storage hardware failure.

The separate `execution_ingress_fsync_fault` CTest executable interposes its own `fsync` symbol. It forwards ordinary calls to the system implementation and returns `EIO` only for the target WAL descriptor. This verifies that the production `::fsync` call's error path does not return a durable ACK or advance business state without introducing a replaceable sync callback into the production API. It is deterministic syscall fault injection, not a failing physical storage device.

Before writing a frame and again after its `fsync`, the single writer compares the open WAL file's device/inode with the named path using `fstat`/`lstat`. Missing, replaced, or symlinked paths make the instance fail closed with only `TransportAccepted`; the ledger is not advanced. This catches a path replacement before append and one during the sync hook. The comparison is not an atomic filesystem fencing primitive: a replacement immediately after the second check, network filesystems, and cross-host writers still require a separate ownership protocol. An uncertain frame may exist after a failed final check, so recovery and upstream replay remain necessary.

- `DurableCommitted` proves a single local file `fsync`, not replicated durability, cross-node RPO=0, source replay availability, or production readiness.
- This increment does not implement actual source resynchronization transport, operator quarantine repair, venue-specific identity scope, multiple streams per file, or live Gateway integration. A file-size limit test approximates a short write caused by exhausted capacity; it does not prove actual disk-full handling on a real device. The pre-fsync hook tests a simulated sync error, not an actual failing device.
- `execution_ingress_fsync_fault_test` additionally injects a 9-byte short write followed by `ENOSPC` on the WAL descriptor. It verifies no durable acknowledgement, fail-closed behavior, torn-tail truncation on restart, and successful retry. This is deterministic write-path fault injection; it remains distinct from the manual mounted-filesystem probe of actual device-level `ENOSPC`.
- A business conflict discovered after a durable commit leaves the record durable and the instance fail-closed; operators need a later quarantine and repair workflow before this can be used beyond the simulator.
- A full successful `append()` returns after both durable commit and ledger application. The explicit `commit_durable()` API allows tests and future adapters to model a crash between those stages; restart replay applies the record once.

## Alternatives considered

1. Treat the in-memory ledger as the durable checkpoint. Rejected because restart loses both facts and sequence state.
2. Persist native C++ structs. Rejected because compiler layout and padding are not a stable versioned storage schema.
3. Skip an incomplete tail and keep appending behind it. Rejected because later valid records would be unreachable during ordered recovery; truncate and sync the tail first.
4. Skip complete checksum or commit-marker failures. Rejected because a fully present but corrupted record cannot be distinguished safely from an uncommitted append.

## Verification scope

CTest covers append/restart replay, a real child-process kill after durable ACK, exact duplicate replay, mixed trade/non-economic raw sequence, V1 read compatibility, sequence-gap non-mutation, truncated-tail repair, complete checksum corruption, unknown-version rejection, and file-size-limited short write. Debug and Release runs are required for the PR. These scenarios do not establish a real venue's sequence, identity, or recovery guarantees.
