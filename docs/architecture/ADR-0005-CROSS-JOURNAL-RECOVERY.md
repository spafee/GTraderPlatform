# ADR-0005: Ingress and OMS recovery boundary

Status: Proposed; offline simulation only.

## Problem

Ingress `GTW1` and OMS `OMJ1` are separate local journals. A confirmed fact can survive while its OMS fill command has not run; conversely, OMS may fsync a fill while the caller loses the result. Neither journal is a distributed transaction, and independent CI for their branches does not establish behavior on a combined tree.

## Direction

Use at-least-once fact delivery and idempotent OMS economic application. Ingress is authoritative for raw sequence and BusinessApplied facts. OMS is authoritative for holds, executed lots and durable command results. The OMS command record includes execution IDs, so reapplying the same confirmed pair after a lost acknowledgment returns `Replay` without consuming a hold twice. Do not advance a separate consumer checkpoint before the OMS command is durable.

The first joint-tree integration test initially reconstructed one fixed `AdmittedPairV1` mapping on restart. A child exits without destructors after both ingress facts are applied but before OMS application; the next process finds the two facts and unconsumed OMS hold. Another child applies the OMS command and exits before the caller receives its result. Three further restarts replay the same pair and preserve the executed/held quantity invariant. This validates two crash points on the combined PR #8 + #9 tree.

For the single-pair offline slice, `DurablePairRecovery` writes a versioned `GTB1` binding record before simulated routing exposes the pair. Its explicit big-endian fields contain the audit envelope, proposal/intent and OMS order/reservation mapping, two ingress event identities, and one stable OMS command ID; the record has length, CRC-32 and commit marker. A local writer lock, file identity check and `fsync` protect registration. On restart the component reconstructs the binding without the caller passing it again. When both facts are BusinessApplied, it invokes the durable OMS application. Only after OMS returns an applied or idempotent replay result does it append and fsync a `GTB1` consumed marker. A torn consumed marker is truncated and safely retried; a corrupt complete record or mismatched binding fails closed. The marker is a per-pair audit checkpoint; OMJ1 execution IDs provide the idempotent economic application record.

## Open design and acceptance

The coordinator is deliberately one pair per file and requires the caller to register the binding before simulated route exposure. It has no registry for discovering many unconsumed pairs, no venue adapter, no durable event subscription offset across partitions and no operator repair path for a corrupt binding. Crash injection is still needed at every write/ACK boundary, including checkpoint `fsync` failure and multi-pair replay. The test covers a torn consumed tail, complete binding corruption, binding mismatch, two process-exit windows and repeated replay; it does not establish exactly-once delivery or real production recovery. Actual venue identity/ordering and cross-host fencing remain outside this simulation.
