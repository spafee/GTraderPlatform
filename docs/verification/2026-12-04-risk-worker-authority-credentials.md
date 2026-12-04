# Risk worker authority credential evidence

## Scope

This is the Issue #4 fill-path milestone only. The implementation adds an owner-thread source authority generation to `AppliedIngressProjectionV1`, carries that generation with each resolved completion through `OwnedIngressBridgeV1`, and places source revocation notices in the same bounded SPSC stream. Queue order defines whether a fill precedes revocation. A fill with an older generation is rejected before Risk/OMS or applied-cut mutation. If a revocation cannot enter a full queue, the producer fails closed; the owner drains already-published messages and then observes `ProducerFaulted`.

The owner loop consumes revocation and fill messages serially. Workers capture the generation before resolving durable evidence and publish using that captured generation. A generation changed before publication closes the stale publisher; a generation changed after publication is handled by queue order and owner validation.

## Regression coverage

- Accepted fill before revocation applies once; the ordered revocation advances authority generation; a later queued old-generation fill is rejected without a cut or position change.
- A full queue rejects the revocation edge, moves the producer to failed, preserves already-published events for draining, and reports `ProducerFaulted` afterward.
- Existing owner durable boundary test captures the generation before each resolver scan and passes it through publication.
- Linux CI adds `bridge_revocation_apply` syscall trace coverage, including an injected `/dev/null` open to check that the detector catches storage calls.

## Boundaries

- Offline/simulation only; no venue access or durable economic ACK is introduced.
- Credentials and queued messages are volatile. Restart reconstruction remains based on durable ingress, route, Risk/OMS and GRC2 records.
- This milestone does not enable cancel or correction credentials. It does not complete Issue #4.
- Independent physical macOS/Linux host checks remain deferred by user request; CI runners are still required.

## Verification state

The full Debug and Release CMake builds and CTest suites passed (161/161 each). Focused bridge and owner durable boundary tests passed, and `tests/spsc_hot_path_trace_parser_test.py` passed locally (5/5). The local macOS host has no `strace`; the new owner-thread syscall trace must be confirmed on the exact Linux CI head. Exact-head CI is pending.
