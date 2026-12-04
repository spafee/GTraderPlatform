# Confirmed flow current-source cut gate (offline)

## Reproduction

`apply_confirmed_pair` and `apply_confirmed_external` read economic facts
directly from an already open Ingress Journal. Their `healthy()` check
reflected successful recovery, not the current strict V8 admission decision.
After an admission callback was revoked, both paths could still append an OMS
fill from the stale fact. Two real-Journal regression cases first failed with
the returned flow status other than `NotCommitted`; the OMS WAL was expected
to remain unchanged.

## Change

Each confirmed-flow entry now obtains a validated Journal WAL cut before
reading facts and requires the same cut again immediately before the OMS
effect or read-only pair-record check. For a cross-source pair, both cuts must
remain valid. The Journal's V8 admission and V9 reconciliation checks, WAL
path identity and content validation are inherited from the cut contract.
An unavailable or changed cut returns `NotCommitted`, leaving recovery or
explicit reconciliation to resolve the source.

This is a single-process offline gate. The two callbacks and an OMS journal
write are not an atomic transaction with external authority. No real venue,
physical host, or cross-host effect was exercised. Issue #4 remains open for
the broader source/consumer and external-effect acceptance.

## Verification and review

On base `378d2a8`, the new external and pair tests each failed before the
change at their `NotCommitted` assertion and passed after it. macOS AppleClang
Debug and Release full builds passed; serial CTest passed 157/157 in each
configuration. Independent read-only review found no correctness blocker.
It noted that repeated cut checks scan the WAL and call authority validators;
the current application callers are offline pair recovery paths, and latency
at large source history has not been measured. The tests cover revocation
before entry; cross-source and mid-call authority changes remain separate
acceptance cases. Exact-head hosted CI and postmerge main CI are tracked
separately.
