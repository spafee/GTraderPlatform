# Strict Ingress economic admission: first offline slice

## Reproduced failure and change

On base `4dfade83fc3d4417882c5f3a97daa98f1578e061`, `owner_durable_wrong_session_new_sequence_v1` failed after a novel, contiguous wrong-session report: the Resolver did not resolve it, yet reopening Ingress found two Fact Ledger entries instead of one. This was an offline simulated report. No external venue or account state was observed.

The strict worker now asks its background admission callback before an economic WAL write and again after durable commit before Fact Ledger apply. Journal recovery invokes the same callback before rebuilding economic facts. The simulated owner/durable fixture supplies a GRO2 Unknown plan and source registry/manifest check. The wrong-session completion is rejected without a source cut, and a strict recovery cannot publish an unauthorized economic fact.

## Local verification

- macOS AppleClang Debug: complete build and serial CTest 83/83 passed.
- macOS AppleClang Release: complete build and serial CTest 83/83 passed.
- `tests/owner_durable_boundary_trace_parser_test.py`: 11/11 passed.
- Independent read-only review found no Critical or Important issue in this first slice.

## Remaining boundaries

This change does not durably retain a pre-write rejected raw report. Source replay or reconciliation remains required. A report durable but withheld from Fact Ledger is left unresolved and strict startup refuses that source. Legacy callers that open the same WAL without an admission callback can still reconstruct its economic frames, so this is not a universal Ledger authority gate. The callback is supplied by the caller; no live venue identity, cross-host fencing, reservation-token-in-report proof or atomic lock against a concurrent source-authority change was established. The source and report path here is simulated, and Position/Settlement consumers were not independently exercised for this novel report.

Issue #4 remains open for durable unclassified raw retention, recovery/reconciliation, all-consumer migration and full source authority. Issue #73 remains open for complete Event Loop retirement and recovery acceptance.
