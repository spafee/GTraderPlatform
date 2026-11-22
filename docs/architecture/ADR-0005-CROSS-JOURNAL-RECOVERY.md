# ADR-0005: Ingress and OMS recovery boundary

Status: Proposed; offline simulation only.

## Problem

Ingress `GTW1` and OMS `OMJ1` are separate local journals. A confirmed fact can survive while its OMS fill command has not run; conversely, OMS may fsync a fill while the caller loses the result. Neither journal is a distributed transaction, and independent CI for their branches does not establish behavior on a combined tree.

## Direction

Use at-least-once fact delivery and idempotent OMS economic application. Ingress is authoritative for raw sequence and BusinessApplied facts. OMS is authoritative for holds, executed lots and durable command results. The OMS command record includes execution IDs, so reapplying the same confirmed pair after a lost acknowledgment returns `Replay` without consuming a hold twice. Do not advance a separate consumer checkpoint before the OMS command is durable.

The first joint-tree integration test reconstructs one fixed `AdmittedPairV1` mapping on restart. A child exits without destructors after both ingress facts are applied but before OMS application; the next process finds the two facts and unconsumed OMS hold. Another child applies the OMS command and exits before the caller receives its result. Three further restarts replay the same pair and preserve the executed/held quantity invariant. This validates two crash points on the combined PR #8 + #9 tree.

## Open design and acceptance

The current test supplies the admitted mapping again after restart. A production recovery coordinator must durably record or reconstruct the binding between intent, orders, reservations and economic events before exposing a route, then discover pending facts and checkpoint consumption after OMS fsync. Its record needs an explicit version, checksum, stream namespace and mismatch behavior. Crash injection is still needed before/after each commit and checkpoint, with torn/corrupt mapping and repair tests. Do not call this test a complete cross-journal recovery protocol or exactly-once delivery. Actual venue identity/ordering and cross-host fencing remain outside this simulation.
