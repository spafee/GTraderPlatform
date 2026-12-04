# Risk worker authority credential evidence

## Scope

This is the Issue #4 wrong-session fill recovery milestone only. The implementation adds an owner-thread source authority generation to `AppliedIngressProjectionV1`, carries that generation through both the standalone `OwnedIngressBridgeV1` and the actual `AsyncPartitionStorageOwnerV1` → `OwnerCausalExecutionLoopV1` GRC2 path, and orders source revocation with the resolved fill. A fill with an old generation is rejected before Risk/OMS or applied-cut mutation. If a revocation cannot enter a full bridge queue, a reserved terminal notice makes the owner revoke after draining the already-published prefix and before observing `ProducerFaulted`.

The owner loop consumes revocation and fill messages serially. Workers capture the generation before resolving durable evidence and publish using that captured generation. A generation changed before publication closes the stale publisher; a generation changed after publication is handled by queue order and owner validation.

## Regression coverage

- Accepted fill before revocation applies once; the ordered revocation advances authority generation; a later queued old-generation fill is rejected without a cut or position change.
- A full queue rejects the revocation edge, moves the producer to failed, preserves already-published events for draining, and reports `ProducerFaulted` afterward.
- A deterministic real GRC2 owner-loop test pauses after resolving an economic fill, revokes the current source, then resumes the worker; the stale completion faults without executing the fill or releasing the reservation.
- GRC1 Unknown recovery reopens the registered source with no-follow semantics and rechecks device/inode, path identity, prefix length, CRC, file size and nanosecond mtime/ctime stability. Regressions reject same-size in-place prefix corruption and truncation of the same inode inside the economic cut.
- Linux CI adds `bridge_revocation_apply` syscall trace coverage, including an injected `/dev/null` open to check that the detector catches storage calls.

## Boundaries

- Offline/simulation only; no venue access or durable economic ACK is introduced.
- Credentials and queued messages are volatile. Restart reconstruction remains based on durable ingress, route, Risk/OMS and GRC2 records.
- This milestone does not enable cancel or correction credentials. It does not complete Issue #4.
- Independent physical macOS/Linux host checks remain deferred by user request; CI runners are still required.

## Verification state

The full Debug and Release CMake builds and serial CTest suites passed (162/162 each). Release parallel CTest initially had two timing-sensitive failures; both passed on immediate serial rerun and in the full serial suite. `tests/spsc_hot_path_trace_parser_test.py` passed locally (5/5). The local macOS host has no `strace`; the new owner-thread syscall trace must be confirmed on the exact Linux CI head. Exact-head CI is pending.
