# Offline Crossing pair and external residual acceptance, 2026-12-04

## Scope

The deterministic `crossing_external_residual_v1` test starts with an 80-lot
buy and a 60-lot sell Crossing candidate. One OMS ledger holds 60 lots for
the internal pair and later 20 for the external residual. Two strict Ingress
sources classify 30 lots on each internal leg only after a durable EMS GIR1
route decision. GTB V3 and OMS checkpoint the pair. A separate registered
source then classifies two 10-lot simulated Gateway reports for the residual;
Risk and OMS reconcile each report under the same original external hold.

The test checks the first 21-lot reservation refusal and changed-payload
retry, quantity conservation at each OMS cut, a cancel-pending request before
the second late fill, exact replay of each external fill, and preservation of
the original refusal after restart. Reopened Risk scans all three sources and
finds no unconsumed external report. Position reconstructs four facts with
buyer +50 and seller -30 lots. A V2 Position checkpoint and Settlement
handoff read those same four classified facts after restart.

Risk's shared source scan excludes internal facts only with a currently
verified GTB V3 checkpoint, GIR1 route, two strict source facts and matching
OMS pair fill. Pending raw facts, an uncheckpointed pair, a replaced route
inode and a corrupted pair checkpoint make the scan unavailable. A pending
raw fact also prevents a complete Position checkpoint.
The configured pair directory is V3-only; inserting a GTB V1 record makes the
scan unavailable until it is removed. The test does not migrate legacy pairs.

## Local verification

From the isolated `issue5-external-residual-20261204` worktree:

```text
cmake -S . -B /tmp/gtrader-issue5-external-debug -DCMAKE_BUILD_TYPE=Debug -DBUILD_TESTING=ON
cmake --build /tmp/gtrader-issue5-external-debug -j 6
ctest --test-dir /tmp/gtrader-issue5-external-debug --output-on-failure -j 1
Result: 158/158 passed, 275.83 s.

cmake -S . -B /tmp/gtrader-issue5-external-release -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON
cmake --build /tmp/gtrader-issue5-external-release -j 6
ctest --test-dir /tmp/gtrader-issue5-external-release --output-on-failure -j 1
Result: 158/158 passed, 130.61 s.
```

The latest joint test additions were rebuilt and passed separately in both
configurations while the full runs were in progress. Exact-head GitHub
Actions CI and independent review remain required before merge.

## Boundary

This is an offline simulation with no real venue order, funds instruction,
production deployment or legal approval. GRO2's separate GRC1 OMS state is
not yet adapted to the Crossing hold. The Position and Settlement APIs can be
called independently of the Risk/pair proof; a joined publication gate with
failure injection across each consumer boundary remains to be implemented.
Independent physical macOS/Linux host validation is deferred by the operator.
