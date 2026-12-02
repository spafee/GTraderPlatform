# Raw-first Ingress classification: offline verification

## Authority and failure boundary

The actual simulated owner/durable path now writes a full normalized trade report as GTW V7 before asking the background admission callback. V7 is durable raw input, not a Fact Ledger entry or classified source cut. If authority is available, a GTW V8 marker binds that raw frame; only then can the Ledger apply the fact. A wrong-session novel sequence remains V7 only, fails the source closed and is inspectable after restart. No queued later source sequence is allowed to pass it.

Recovery of bare V7 never creates an economic fact, including when a callback later becomes favorable. A complete V8 requires a strict callback that currently authorizes the report; a missing or changed callback leaves Journal unhealthy and exposes no complete cut. Legacy V1/V2 files remain readable, but a non-strict opener cannot recover V7/V8 as an economic report. An incomplete final marker is truncated to V7; complete corruption fails closed.

## Verification performed

- Red-first contract: before the implementation, the Journal test failed to compile because `commit_raw_trade`, `classify_raw_trade` and the raw audit state did not exist.
- Journal tests cover raw/marked restart, duplicate and changed payload, sequence block, strict/legacy recovery, raw and marker sync uncertainty, truncated and orphan marker, complete frame corruption, post-marker authority change, pending V7 historical-cut revocation, and a V3 correction that must keep the complete-prefix cut unavailable after V8.
- Simulated owner/durable wrong-session case verifies no Resolver acceptance, no cut, retained raw report and no exposed Fact Ledger after restart.
- Independent read-only review found and verified fixes for two Important defects: historical cuts remained available while V7 was pending, and V8 recovery could skip an unclassified correction. Final re-review found no remaining Critical or Important finding.
- macOS AppleClang Debug and Release complete builds and serial CTest each passed 83/83 after the final source revision; the trace parser passed 11/11.

## Limits

The durable payload is normalized `TradeReportV1`, not venue wire bytes. V8 records a classification decision and exact V7 identity, but not an immutable GRO2/source witness; strict current-evidence recovery can block earlier valid facts when authority is unavailable. There is no offline reconciliation/promotion for a bare V7 yet. Risk and Settlement were not independently driven through a pending V7 in this slice; their complete-source gates must remain unavailable, and older raw-correction observer APIs return unavailable on V7/V8 until integrated. The tests do not prove live venue identity, physical storage durability, or cross-host fencing. Issue #4 remains open.
