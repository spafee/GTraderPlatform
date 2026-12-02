# Historical V7 reconciliation witness (offline)

This slice makes a trailing durable V7 report eligible for an explicit,
source-bound economic classification. It does not send an order or authorize a
new Gateway claim. Only the background GRC1/GRO2 route path with exactly one
registered Ingress source is supported.

## Authority and recovery

`DurableGrc1RouteOutboxV1::reconciliation_witness_for_raw` checks the named
Ingress WAL cut, source stream and inode, manifest generation and file,
registry exact cut, GRO2 V2 Ready plus Unknown, session and limit-price-bound
route plan, and every field of the persisted report. It captures the full
CRC-protected GRO2 Ready frame plus canonical report fields in versioned
authority bytes. The Journal treats these bytes as opaque. Its V9 marker
contains the exact V7 raw cut and authority bytes under a WAL frame CRC.

`reconcile_unclassified_raw` is explicit and only accepts a recovered,
unclassified V7. It reopens the same named WAL under an exclusive nonblocking
writer lock, checks the full V7 prefix and frame, calls the external authority
verifier, appends and syncs V9, and checks both sides again. A durable marker
does not make the old unhealthy Journal usable: a new Journal must replay the
entire prefix with both the legacy V8 admission callback and the V9 witness
verifier. Missing or changed authority leaves the Ledger empty and recovery
unhealthy. A torn final V9 is truncated back to the pending V7 boundary;
a CRC-invalid complete marker is treated as corruption.

The V9 marker is a versioned length-delimited frame with a fixed raw-cut
section and at most 4096 authority bytes. A zero CRC32 value is legitimate.
The marker is distinct from V8; an old reader rejects V9 as unsupported.
No current-process fact is published on uncertain marker sync. Recovery may
apply a complete marker only after revalidating the raw prefix and external
authority.

## Evidence boundaries

The owner simulation proves that a pending V7 exposes no complete source cut;
after V9 and verified recovery, the previous and reconciled facts both replay
and the complete cut becomes available. An unavailable GRO2 path prevents V9
fact replay. Journal tests cover absent or denying verifier, torn/corrupt V9,
and a marker-sync uncertainty followed by validated replay.
The Journal test also replaces the WAL pathname from inside the recovery
verifier; recovery rechecks the named file before publishing a fact and fails
closed. A wrong raw cut or altered authority bytes cannot append V9.
The background verifier rejects changed GRO2, manifest, and registry bytes.
The raw-correction scanner requires the legacy admission callback for V8 and
the witness verifier for V9, in addition to structural pairing and raw-cut
checks. Risk denies admission while V7 is pending, when authority is absent or
revoked, and admits after verified V9 recovery. A restarted Risk instance
also requires the verifier to reopen the registered source. A mixed V8/V9
source additionally requires its separate strict legacy V8 admission callback;
missing either authority keeps Risk unavailable. Existing Position
and Risk checkpoints fail verification with a
pending V7, and Settlement cannot read that stale Position checkpoint.
The scanner also replays economic identities and source sequence/event order;
a V9 marker that completes a duplicate execution remains unavailable to Risk,
matching full Journal recovery's business-conflict result.

## Local verification

On the reviewed source tree, macOS Debug and Release full builds completed,
and each full CTest matrix passed 88/88 tests. The duplicate-execution Risk
case first failed against the scanner, then passed after fact replay was added.
These are offline checks;
the exact-head four-platform CI and postmerge main CI are tracked separately.

This remains a single-host, offline simulation. The shared source-cut gate is
checked, and the three downstream consumers reject a pending V7. Live venue
behavior, cross-host fencing, physical power-loss durability, and full
post-reconciliation consumer state integration remain outside this slice.
Issue #4 stays open for those acceptance items.
