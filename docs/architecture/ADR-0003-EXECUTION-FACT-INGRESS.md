# ADR-0003: Process-local execution fact ingress

Status: **Proposed**. Branch: `feature/execution-fact-ledger-v1`.

## Context

Crossing and OMS reservation prototypes now separate candidate proposals from executable quantity authority. The next vertical is consuming a normalized venue trade report without treating transport delivery as a second economic execution. The project contract already scopes event identity to tenant, producer, partition, and event ID; sequence is monotonic within tenant, producer, and partition.

## Decision

Add a process-local, mutex-serialized `ExecutionFactLedger` for `TradeReportV1`. Append only after validating the report, event identity, venue execution key, and monotonic producer-partition sequence. Preserve the report as supplied and expose lookup by event identity. Exact event retries return `Replay`; altered payload for an existing event identity, reused venue execution IDs, or stale/equal sequence return explicit rejection statuses.

This increment uses one ordered in-memory fact map. It performs O(n) checks for the execution key and stream high-water sequence so insertion is one map mutation and cannot leave auxiliary indexes partially updated. This trades throughput for a small, easy-to-audit simulator. CMake/CTest verifies the contract in Debug and Release.

## Alternatives considered

1. Add a persistent journal and replay/recovery now. Rejected because the repository has no storage abstraction, schema migration policy, or durable-commit contract; inventing one would exceed one verified daily slice.
2. Build position projection at the same time. Rejected because fill economics, correction/cancel semantics, and authoritative position boundaries are not yet defined; a projection now could silently encode accounting policy.
3. Accept raw ingress without business execution-ID checks. Rejected because a repeated venue execution under a new transport event ID could be counted twice.

## Consequences and limits

- The API distinguishes event delivery identity from venue execution identity.
- A follow-up increment rejects sequence gaps after the first accepted sequence in a stream with `SequenceGap`, without storing the event. After the missing event is appended, the caller may retry the same report. The first observed sequence remains an in-memory baseline; this does not establish a durable checkpoint or detect missing earlier records.
- `SequenceGap` is a fail-closed classification, not a complete recovery policy. Transport buffering, retry deadlines, durable quarantine, and source resynchronization still require a durable ingress contract.
- Corrections, cancellations, partial fills, order state, positions, persistence, and live trading remain out of scope.
- The simulator is not production-ready and must not be used to route orders or book production positions.

## References

- `docs/interfaces/EXECUTION_FACTS_V1.md`
- `docs/interfaces/CONTRACTS.md`
- `docs/data-model/DOMAIN_MODEL.md`
- `docs/business/MODULE_BOUNDARIES.md`
