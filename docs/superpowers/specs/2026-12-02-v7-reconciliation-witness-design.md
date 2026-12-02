# Explicit V7 reconciliation witness for economic facts

Status: implementation design for Issue #4. Offline simulation only. Base: main `10112cc` with the exact unclassified raw cut from PR #110.

## Authority boundary

`ExecutionIngressJournal` owns raw bytes, sequence and Fact Ledger application. The background Resolver owns route correlation. GRO2 owns its durable Ready/Unknown plan; the manifest and source registry own source membership. No bool callback alone can promote a historical V7. The existing V8 marker remains readable under its strict current-admission rule; new reconciled classifications use a new versioned marker and cannot be interpreted by old readers.

The Resolver receives the Journal's `validated_unclassified_raw_cut()` and its `unclassified_raw_report()`. It rechecks the cut immediately before classification, requires the current named WAL to match the registered device/inode and stream, requires manifest membership and exact registry cut, and retrieves a persisted GRO2 Ready plus Unknown route plan. The plan must match report tenant, account, order/revision, venue/session, instrument, side, lots, price and correlation ID. Unknown denotes possible external responsibility; it is not a fresh Gateway send permit. A rejected session or missing, ambiguous, changed or unavailable evidence leaves V7 unclassified.

The Resolver emits a versioned witness containing the exact V7 raw cut, GRO2 Ready record identity/CRC, plan identity and all plan fields used for matching, manifest generation and file identity, and registry exact cut. The witness is a value, not a pointer or callback. Journal revalidates the raw cut and appends a classification marker that binds the complete witness bytes and V7 frame. It fsyncs before exposing an economic Fact Ledger entry. A second Resolver validation after fsync must match the witness before the current process applies the fact. On restart, marker recovery must revalidate the persisted witness against GRO2, manifest and registry before replaying the fact. Missing evidence fails closed and preserves WAL bytes.

## Crash and replay contract

- Before V7 fsync: no durable ACK; upstream may replay.
- Complete V7 without marker: remains unclassified after restart. Reconciliation is an explicit call, never startup promotion.
- Marker write or fsync uncertainty: writer faults. Recovery accepts only a complete, CRC-valid marker bound to the adjacent V7 and revalidated witness; a torn final marker leaves V7 pending.
- Marker durable before Fact Ledger apply: recovery applies the fact once after witness validation.
- Replay of the same raw and witness returns the first result; changed report, plan, source inode, manifest lineage or registry cut fails closed. Later source sequences cannot pass an unclassified V7.

Position, Risk and Settlement may certify completeness only after all registered sources have classified cuts and their existing cross-journal checkpoints verify. A raw cut is never a complete-source cut. The first implementation must exercise actual simulated owner/worker and at least one downstream checkpoint rejection while V7 is pending. No live venue authorization, cross-host fencing or physical disk durability claim follows from this design.
