# V8 admission recheck at a Journal cut (offline)

## Reproduction and fix

An already recovered strict GTW source could retain a V8 economic fact after
its admission callback began denying that report. `validated_wal_cut()`
rechecked V9 reconciliation authority, but only recovery and selected source
openers rechecked the V8 callback. A direct Position V1 or V2 rebuild from the
open Journal could therefore obtain a cut and project the stale fact.

The new Position regression opens a strict V8 source, verifies both projections,
revokes the callback's authorization, and requires the Journal cut and both
projections to become unavailable. Before the fix it failed at the cut check:
`Assertion failed: (!recovered.validated_wal_cut())`. The Journal now checks
the current admission callback and the V9 witness verifier between two WAL
identity/content checks before publishing a cut. The regression passes after
the change. A source-registry fault-injection test now accepts additional
callback rechecks while still requiring the registry mutation and failed scan.

## Local verification

On base `2795fd9`, the macOS AppleClang Debug and Release full builds passed.
Serial CTest passed 157/157 in each configuration. The Debug suite first ran
156/157: `source_registry_fsync_fault` failed only its exact callback-count
assertion (`admissions=3`, `scanned=0`); after the assertion was tied to the
fault-injection condition and failed scan, the full Debug suite passed 157/157.
The Release suite passed 157/157. Hosted exact-head CI and postmerge main CI
are separate gates.

This check applies to the in-process source and its caller-supplied authority;
it does not make a direct `ledger().snapshot()` result an independently
authorized consumer checkpoint. It does not establish live venue identity,
physical host durability, or cross-host fencing.
