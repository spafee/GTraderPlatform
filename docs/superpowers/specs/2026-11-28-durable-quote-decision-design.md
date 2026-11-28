# Durable offline quote decision journal V1

## Intent

Issue #5 requires replayable Market Data to Strategy decisions. GRF1 now
publishes a trusted reference cut and GRO1 can gate a simulated handoff, but
`QuoteIntentEvaluatorV1` holds its quote history only in process memory. A
restart loses the exact quote, evaluation time and first decision. This slice
records those inputs and outputs before returning a strategy decision.

## Authority and scope

`GQD1` is one local append-only journal for one `StrategyIntentConfigV1` and
one trusted GRF1 reference cut. It is an offline simulator record, not market
data provenance or a durable order command. The header binds the complete
strategy config, reference cut identity, and GQD1 file device/inode. A fixed
invocation frame binds call order, normalized quote, evaluation time, exact
decision status/reason and optional intent. Frames have a version, fixed
length, CRC and commit marker. File size is bounded at 16 MiB. No raw feed,
wire schema, external clock proof or venue authority is inferred.
The lock and file identity checks target accidental local conflicts, not a
writer that ignores locks and deliberately rewrites bytes and checksums.

The journal opens a no-follow regular file under an exclusive local writer
lock. Before returning a decision it writes a complete frame, fsyncs the file
and parent directory, and checks the named path still names the open inode.
Short write, uncertain sync, replacement, malformed header/frame, torn tail
or capacity exhaustion closes the writer and returns unavailable. It never
truncates a torn frame or silently treats a torn header as a new journal.
An explicit synchronized recovery may certify a surviving complete frame;
it cannot retroactively prove an earlier ACK. Recovery retains the exact
call order and reruns the pure evaluator with the original reference value;
any computed output mismatch is corruption. The file-sync and parent-sync
operations are separate injectable hooks for deterministic fault tests.

The caller supplies the original GRF1 path and strategy config at recovery.
GRF1 gains a read-only historical cut lookup by publication sequence; GQD1
compares its recorded cut identity to that inspection cut and verifies the
complete GRF1 file. This does not mint a historical trusted cut. A stale cut
permits inspection of already durable decisions but no new quote evaluation.
Appending requires a separately supplied `TrustedMarketReferenceCutV1` that
matches the original cut and is current at the check point. A new reference
generation starts a new GQD1 journal and evaluator. Quote-only duplicate
replay matches the existing evaluator rule: a changed evaluation timestamp
does not mint another intent or frame and returns the original decision.
Conflicting duplicate or source/sequence/time faults are durable terminal
decisions, so restart cannot clear a locked evaluator. Once locked, later
`Locked` calls are not appended. The wrapper checks GRF1 currentness before
the deterministic evaluator; `StaleReference` is an unjournaled unavailable
result because it depends on external catalog state. A failed append returns
`Unavailable/JournalUnavailable`, not the computed decision.

The journal can show the input that led to a candidate; it cannot prove that
a later Risk admission used that candidate, that the feed was authentic, or
that GRF1 stayed fixed after the observation. GQD1 and GRO1 are separate
journals and have no atomic transaction.

## Acceptance

1. Persist candidate and no-signal decisions, restart, verify exact replay
   and continue only under a current matching cut. Reject different config,
   cut, file identity, malformed payload and changed reference file.
2. Persist terminal gap/conflict/time errors and show the same lock after
   restart. Exact duplicate returns the original decision without minting a
   second intent or frame.
3. After GRF1 advances, historical decisions remain inspectable with the
   original trusted cut, while new evaluation fails closed. A fresh journal
   with the new cut may evaluate new quotes.
4. Fault inject short write, file fsync failure, parent sync failure, torn
   first/later frame, and capacity. Decode rejects out-of-range enum values,
   malformed optional intents and file identity changes. No uncertain
   decision is returned.
5. Run full local Debug/Release CTest, exact-head Ubuntu/macOS Debug/Release
   CI, review, merge and post-merge CI separately.
