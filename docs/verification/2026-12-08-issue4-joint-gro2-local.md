# Issue #4 local GRO2 joint-candidate verification

> Follow-up read metrics, repeated fixed-history sweep, and Debug/Release CTest
> evidence are in
> [the instrumented GRO2 sweep](2026-12-08-gro2-prefix-cost-instrumented-sweep.md).

This integration candidate combines PR #301's extended GRO2 soak and process
I/O reporting, PR #297's retained-generation recovery/crash proof, PR #299's
corrected nearest-rank cost reporting, and PR #300/#303's recovered-trade
session binding and owner-hosted reconciliation path. The #297 and #299 changes
were merged with append-only evidence retained. Host/session behavior was
ported while retaining #301's soak cases; this candidate is being published as
a Draft PR for exact-head CI.

## Local verification

| Configuration | Commands | Result |
| --- | --- | --- |
| Debug | `cmake -S . -B /tmp/gtrader-issue4-gro2-debug-20261208 -DCMAKE_BUILD_TYPE=Debug -DBUILD_TESTING=ON`; `cmake --build /tmp/gtrader-issue4-gro2-debug-20261208 -j6`; `ctest --test-dir /tmp/gtrader-issue4-gro2-debug-20261208 --output-on-failure -j4` | Configure/build passed; 211/211 tests passed in 143.56 s. |
| Release | `cmake -S . -B /tmp/gtrader-issue4-gro2-release-20261208 -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON`; `cmake --build /tmp/gtrader-issue4-gro2-release-20261208 -j6`; `ctest --test-dir /tmp/gtrader-issue4-gro2-release-20261208 --output-on-failure -j4` | Configure/build passed; 211/211 tests passed in 80.69 s. |

This is a macOS 26.7.3 Apple M2 local platform run. It is not Linux CI,
or Linux owner syscall-trace evidence. Standalone Runtime Debug and Release
each configured, built, installed, and passed 26/26 tests. Installed-runtime
consumer Debug and Release each built the five CI targets and passed all 18
selected tests, including the recovered-trade host fault case.

## Joint boundary

The local candidate does not include PR #298, which remains independent. The
owner-hosted recovered-report test reconstructs a route, refuses a wrong
session and wrong route, accepts the report under the original venue session,
and verifies one-time economic application and durable replay. A separate
strategy-host fault/restart test verifies journal replay after a failed sync.

Current PR #301 head `5d02057e34e615aaf56d1f8faa28b127c71cdfb0` has successful
push and pull-request CI matrices for Ubuntu 24.04 and macOS 15, Debug and
Release (8/8 jobs total). Those hosted results verify #301's exact head, not
this local candidate. Full Issue #4 acceptance still needs Linux/macOS
platform, standalone and installed-consumer matrices, Linux owner trace
positive/negative controls, and expanded GRO2 history/load/runtime
measurements. The recorded 300-second
soak does not sustain the offered one-pair-per-second cadence and is not a
7x24-hour result; process-accounted I/O counters are not device write
amplification or GRO2-only attribution.
