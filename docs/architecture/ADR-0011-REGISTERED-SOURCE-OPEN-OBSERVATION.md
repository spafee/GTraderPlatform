# ADR-0011: Observable opening of the registered Ingress source set

Status: Proposed offline contract. This does not establish venue partition authority, source rotation, cross-host fencing, or production completeness.

## Requirement

Callers currently receive only `nullopt` when `open_registered_sources()` cannot recover the complete local GTS1 registered set. A missing WAL, replaced inode, another writer, corrupt journal and changed registry pathname all close the route or projection, but operational reporting cannot distinguish them. A plain `healthy()` flag on the registry does not prove its pathname or any registered WAL remains valid.

## Decision

Add a process-local `open_registered_sources_observed()` result. It owns the same opened Journal locks on success and reports `OpenedAllRegistered` only after every registered file has matched its registered device/inode, recovered with the existing expected-identity check, and passed the registry postcheck. On failure it returns no partial source collection, a reason, and the failing registered source index where applicable. `open_registered_sources()` remains a compatibility wrapper around the same implementation, preserving fail-closed behavior for existing projections and route planners.

Reasons distinguish registry unavailable, missing WAL, identity mismatch, writer busy, corrupt/unsupported business journal, and other I/O failure. The reason is diagnostic, not an instruction to repair or skip that source. `OpenedAllRegistered` describes only the GTS1 local set at the observed instant; GTM2 manifest matching, source classification cut and external venue partition inventory remain separate checks. A later path swap can invalidate the observation, so consumers continue checking held descriptor identities before using facts.

## Verification

Test missing WAL, replacement inode, busy writer, corrupt complete frame and registry pathname replacement. In each failure, both the observed result and legacy wrapper must refuse a partial source set. Successful opening retains all locks and gives the same source count/order as GTS1. Run macOS Debug/Release full CTest and exact-head Linux/macOS CI; keep the PR Draft.
