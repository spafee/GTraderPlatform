# ADR-0005: Ingress and OMS recovery boundary

Status: Proposed; offline simulation only.

## Problem

Ingress `GTW1` and OMS `OMJ1` are separate local journals. A confirmed fact can survive while its OMS fill command has not run; conversely, OMS may fsync a fill while the caller loses the result. Neither journal is a distributed transaction, and independent CI for their branches does not establish behavior on a combined tree.

## Direction

Use at-least-once fact delivery and idempotent OMS economic application. Ingress is authoritative for raw sequence and BusinessApplied facts. OMS is authoritative for holds, executed lots and durable command results. The OMS command record includes execution IDs, so reapplying the same confirmed pair after a lost acknowledgment returns `Replay` without consuming a hold twice. Do not advance a separate consumer checkpoint before the OMS command is durable.

The first joint-tree integration test initially reconstructed one fixed `AdmittedPairV1` mapping on restart. A child exits without destructors after both ingress facts are applied but before OMS application; the next process finds the two facts and unconsumed OMS hold. Another child applies the OMS command and exits before the caller receives its result. Three further restarts replay the same pair and preserve the executed/held quantity invariant. This validates two crash points on the combined PR #8 + #9 tree.

For the local offline slice, `DurablePairRecovery` writes one versioned `GTB1` binding record per pair before simulated routing exposes that pair. Its explicit big-endian fields contain the audit envelope, proposal/intent and OMS order/reservation mapping, two ingress event identities, and one stable OMS command ID; the record has length, CRC-32 and commit marker. A local writer lock, file identity check, file `fsync` and post-create parent-directory `fsync` protect registration. On restart the component reconstructs the binding without the caller passing it again. When both facts are BusinessApplied, it invokes the durable OMS application. Only after OMS returns an applied or idempotent replay result does it append and fsync a `GTB1` consumed marker. A torn consumed marker is truncated and safely retried; a corrupt complete record or mismatched binding fails closed. The marker is a per-pair audit checkpoint; OMJ1 execution IDs provide the idempotent economic application record.

For more than one local pair, the caller uses the deterministic `pair-<tenant>-<command>.gtb` path and `reconcile_pair_directory` enumerates matching files before applying any. It processes each uncheckpointed binding independently, reports incomplete facts and corrupt entries per file, and leaves healthy entries available when another pair is corrupt. A failed directory enumeration applies none. The test proves one recovered Replay, one not-yet-committed pair and one corrupt file in a directory. Another test interposes `fsync` at the actual consumed-marker write, observes fail-closed `CheckpointIoError`, then models both survival and loss of the unacknowledged marker; OMJ1 replay keeps economic quantity unchanged in either case.

## Open design and acceptance

The coordinator still requires the caller to register each binding before simulated route exposure. Directory enumeration discovers only correctly named local binding files; it is not a durable event subscription offset or an atomic registry transaction, and deletion/rename of a file outside the naming scheme is not detected. Only one Ingress journal is supplied to each scan, so cross-partition pending delivery needs an explicit stream registry and routing policy. There is no venue adapter or operator repair path for a corrupt binding. Crash injection is still needed at the remaining write/ACK boundaries, with broader disorder, correction and multi-pair race tests. The tests do not establish exactly-once delivery or real production recovery. Actual venue identity/ordering and cross-host fencing remain outside this simulation.
