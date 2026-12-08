# Issue #4 local GRO2 joint-candidate verification

Candidate HEAD: `489a6e21a548553198d306255760712541a08f4b`.

This private integration candidate combines PR #301's extended GRO2 soak and
process I/O reporting, PR #297's retained-generation recovery/crash proof, and
PR #299's corrected nearest-rank cost reporting. The #297 and #299 changes
were merged into the local candidate with append-only evidence retained. No
remote branch or pull request was created for this candidate.

## Local verification

| Configuration | Commands | Result |
| --- | --- | --- |
| Debug | `cmake -S . -B /tmp/gtrader-issue4-gro2-debug-20261208 -DCMAKE_BUILD_TYPE=Debug -DBUILD_TESTING=ON`; `cmake --build /tmp/gtrader-issue4-gro2-debug-20261208 -j6`; `ctest --test-dir /tmp/gtrader-issue4-gro2-debug-20261208 --output-on-failure -j4` | Configure/build passed; 210/210 tests passed in 159.39 s. |
| Release | `cmake -S . -B /tmp/gtrader-issue4-gro2-release-20261208 -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON`; `cmake --build /tmp/gtrader-issue4-gro2-release-20261208 -j6`; `ctest --test-dir /tmp/gtrader-issue4-gro2-release-20261208 --output-on-failure -j4` | Configure/build passed; 210/210 tests passed in 103.48 s. |

This is a macOS 26.7.3 Apple M2 local platform run. It is not Linux CI,
standalone SDK, installed consumer, or Linux owner syscall-trace evidence.

## Joint boundary

The local candidate does not include PR #298, which remains independent. An
attempt to merge PR #300's current branch plus PR #303 into this tree produced
overlapping conflicts in the workflow, CMake registration, and numerous
interleaved sections of `tests/grc2_route_outbox_v1_test.cpp`; the merge was
aborted without changing the candidate. The host/session recovery path and its
recovered-report regression therefore remain separately validated on their
own branch and CI, not on this combined HEAD.

Current PR #301 head `5d02057e34e615aaf56d1f8faa28b127c71cdfb0` has successful
push and pull-request CI matrices for Ubuntu 24.04 and macOS 15, Debug and
Release (8/8 jobs total). Those hosted results verify #301's exact head, not
this local two-merge candidate. A full Issue #4 joint acceptance still needs
reviewable host/session integration, Linux/macOS platform, standalone and
installed-consumer matrices, Linux owner trace positive/negative controls,
and expanded GRO2 history/load/runtime measurements. The recorded 300-second
soak does not sustain the offered one-pair-per-second cadence and is not a
7x24-hour result; process-accounted I/O counters are not device write
amplification or GRO2-only attribution.
