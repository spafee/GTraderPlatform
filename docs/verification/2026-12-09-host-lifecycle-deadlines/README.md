# Host Lifecycle Deadlines Verification

## Scope

This record covers the Host Group lifecycle deadline and diagnostics change on
branch `codex/host-lifecycle-deadlines-20261209`, based on commit
`e0580b78d84ab2adf2768b9bff71d34a00a80ff5` before the task changes. The inherited same-HostGroup independent Execution partition load evidence is recorded separately in [the parallel Execution verification](../2026-12-09-gro2-parallel-execution-load/README.md).

## Local macOS verification

| Configuration | Command | Result |
| --- | --- | --- |
| Runtime Debug | `cmake -S runtime -B /tmp/gtrader-host-lifecycle-runtime-debug -DCMAKE_BUILD_TYPE=Debug -DGTRADER_RUNTIME_INSTALL=ON -DGTRADER_RUNTIME_BUILD_TESTS=ON`; build and `ctest --test-dir /tmp/gtrader-host-lifecycle-runtime-debug --output-on-failure -j2` | 26/26 passed, including installed consumer |
| Platform Debug | `cmake -S . -B /tmp/gtrader-host-lifecycle-platform-debug -DCMAKE_BUILD_TYPE=Debug -DBUILD_TESTING=ON`; build and final full `ctest --test-dir /tmp/gtrader-host-lifecycle-platform-debug --output-on-failure -j2` | 213/213 passed |
| Runtime Release | `cmake -S runtime -B /tmp/gtrader-host-lifecycle-runtime-release -DCMAKE_BUILD_TYPE=Release -DGTRADER_RUNTIME_INSTALL=ON -DGTRADER_RUNTIME_BUILD_TESTS=ON`; build and `ctest --test-dir /tmp/gtrader-host-lifecycle-runtime-release --output-on-failure -j2` | 26/26 passed, including installed consumer |
| Platform Release | `cmake -S . -B /tmp/gtrader-host-lifecycle-platform-release -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON`; build and final full `ctest --test-dir /tmp/gtrader-host-lifecycle-platform-release --output-on-failure -j2` | 213/213 passed |

All four local configurations were performed on macOS arm64. The root Debug
suite first ran at `-j4` and three unrelated timing assertions failed under
concurrent load; each passed when rerun alone. A complete Debug rerun at `-j2`
passed 213/213. The complete Release suite passed 213/213 at `-j2`.
After the final added snapshot assertions, the Host Group test passed in both
Runtime Debug and Release (1/1), and the root Host Group, cross-domain and
parallel-load tests passed in both Debug and Release (3/3). The full 213-case
platform suites were run immediately before those test-only assertions; source
implementation was unchanged. `git diff --check` passed before recording this
evidence.

## Semantics and limits

A deadline expiration reports `Pending`; it does not cancel an owner, release
its callback context, close additional admission, or force a join. Startup is
resumable via `request_start()` and `finish_start_until()`. Snapshot reads are
controller-thread-only and use fixed-capacity values. The restart deadline API
wraps the existing asynchronous restart request/progress pair. OS scheduling
can delay return beyond a requested deadline; this is not a hard real-time
promise.

## Cross-platform and integration status

The same-HostGroup two-partition offline Execution load has been verified in the
linked inherited report: 12 measured trials, all with positive owner-window and
command interval overlap. This does not cover slow-worker backlog fairness,
resource high-water behavior, long-duration stability, or durable route workload.

PR #316 is open as Draft against `codex/issue4-5-combined-ci-20261209`; its
macOS 15 and Ubuntu 24.04 Debug/Release CI checks all pass. Those checks are not
for this change's exact head. No commit or PR for this lifecycle change has been
created yet.

## Follow-up review regression

A code review found that a completed owner-configuration failure was folded
into the `Pending` sentinel. This could make a deadline-aware controller retry
forever and make the blocking `start()` wrapper never return. The fix now
propagates the callback status only after owner release, thread exit and join;
the failed owner snapshot reports `Failed` with the terminal status. A new
regression failed before the fix and passes after it. It also asserts that a
prepare-failing owner reports `Failed/StartFailed` while its rolled-back peer
reports `Exited/Pending`.

After this follow-up fix, the complete macOS arm64 matrices passed again:
Runtime Debug/Release 26/26 each and platform Debug/Release 213/213 each. The
installed Runtime consumer passed in both configurations. Exact-head Linux and
macOS CI is still pending the stacked Draft PR.
