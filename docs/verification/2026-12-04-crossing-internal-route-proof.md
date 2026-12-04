# Crossing internal route proof, offline slice

This slice adds a versioned GTB V3 binding for a Crossing pair. The EMS
owner records a separate GIR1 route decision before either expected Ingress
fact is exposed. GTB V3 carries the route file device, inode, byte length
and prefix CRC, plus the registered source prefix cut and membership count.
Recovery requires the exact route proof, strict V10/V8 admission on both
Ingress sources, and a report causation ID matching the route decision. It
rechecks the GTB/GIR paths and facts before the OMS pair fill. GTB V1/V2 remain
readable under their original recovery contracts.

The `simulated_execution_flow_v1` test now covers: no route proof, late route
issuance refusal, successful two-source partial pair fill, GTB/GIR restart
replay, changed decision ID, copied/replaced route file, changed source
registry cut, torn final GIR frame, complete CRC corruption, and a written
GIR frame whose first fsync reports an uncertain result, a pending raw report,
ordinary Ingress `append`, a wrong report causation ID, and a route-aware
registered directory scan after all writers close. Append-only registration
of a later source preserves replay of the original prefix. A forked child
cannot reuse its parent's route writer. Each denied path
checks that the OMS WAL was not changed.

Local macOS validation on this branch:

| Configuration | Command | Result |
| --- | --- | --- |
| Debug | `cmake -S . -B /tmp/gtrader-issue5-route-debug -DCMAKE_BUILD_TYPE=Debug -DBUILD_TESTING=ON`; `cmake --build /tmp/gtrader-issue5-route-debug -j 8`; `ctest --test-dir /tmp/gtrader-issue5-route-debug --output-on-failure -j 1` | 157/157 passed before the fork ownership guard; changed target rerun afterward, 1/1 passed |
| Release | `cmake -S . -B /tmp/gtrader-issue5-route-release -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON`; `cmake --build /tmp/gtrader-issue5-route-release -j 8`; `ctest --test-dir /tmp/gtrader-issue5-route-release --output-on-failure -j 1` | 157/157 passed before the fork ownership guard; changed target rerun afterward, 1/1 passed |

This is an internal-route provenance slice of Issue #5. It does not yet
join Risk source scanning or make the external residual a Gateway/Ingress
economic fill. The test's Ingress admission callback only checks causation;
complete route/report matching occurs immediately before OMS consumption.
Position and Settlement joined recovery, exact-head CI,
independent review and post-merge CI are separate acceptance steps. The
simulation does not establish real venue finality or production safety.
