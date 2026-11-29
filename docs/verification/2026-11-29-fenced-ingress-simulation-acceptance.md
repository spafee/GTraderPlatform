# Offline fenced Ingress simulation acceptance — 2026-11-29

## Scope and exact tree

Validated branch `codex/fenced-ingress-simulation` at
`15533b4a1fd64241399d68fc07a63caa7007fb31` before this evidence-only
commit. The tree includes main merge `5ed9190f2d58ecb44568e5a384d45fce1f69a667`
from PR #98. This is a local two-file simulation; the adapter is a separate
`gtrader_fenced_ingress_sim` target and no production target links back to it.

## Local checks

| Check | Result |
| --- | --- |
| Fresh macOS AppleClang Debug configure/build and full CTest | 72/72 passed, `/tmp/gtrader-fenced-final-debug` |
| Fresh macOS AppleClang Release configure/build and full CTest | 72/72 passed, `/tmp/gtrader-fenced-final-release` |
| New fenced adapter fault/restart test repeated | 20/20 passed in Debug |
| Existing simulator and Journal tests | Included in both full suites |

Commands: `cmake -S . -B /tmp/gtrader-fenced-final-debug -DCMAKE_BUILD_TYPE=Debug -DBUILD_TESTING=ON`, then `cmake --build /tmp/gtrader-fenced-final-debug -j 8` and `ctest --test-dir /tmp/gtrader-fenced-final-debug --output-on-failure`; repeat with `Release` and `-release`; then `ctest --test-dir /tmp/gtrader-fenced-final-debug -R '^fenced_ingress_simulation_v1$' --repeat until-fail:20 --output-on-failure`.

## Deterministic observations

| Window or check | Simulator term/effects | WAL and ACK evidence |
| --- | --- | --- |
| Normal first report, then exact replay | Term 1; one effect | Fixed WAL path/device/inode and validated byte cut; first `Applied`, then `Replay`, no extra WAL bytes or Ledger fact before business apply |
| Changed economic field under same operation ID | One effect | `Conflict` before another Ingress commit; cut unchanged |
| New term, old token | Term 2; one effect | Old token `Fenced`; new owner exact `Replay` |
| Wrong scope, stream/epoch, path, inode, bound first sequence, or skipped first sequence | No effect | Exact binding comparison occurs under simulator lock; no Ingress append and no `.gap` sidecar |
| Final or parent-directory symlink, or hard-link WAL alias | No effect | Source binding rejected before adapter grant |
| Ingress sync failure | Term 1; no effect | Transport-level uncertainty only; no durable-success result |
| Simulator effect sync uncertainty after durable Ingress | Term 1; complete effect may survive | No success ACK; restart verifies exact WAL and reconciles once under term 2 |
| Callback-to-effect WAL rename | Term 1; no effect | No success ACK; restoring the same inode and restarting reconciles the exact WAL under term 2 |
| Existing simulator effect then WAL replacement or same-inode truncation | One effect | Current WAL proof unavailable; exact replay fails closed |
| Torn simulator tail versus complete corrupt frame | Torn tail truncated to last complete frame; corrupt frame rejects recovery | No skipped complete corruption and no speculative ACK |
| New term 2 durable while old Journal writer still held | Term 2; no effect | Old token `Fenced` before callback; successor Journal reports `WriterBusy`; after old descriptor closes, term 2 commits |
| Callback and new grant race | Effect precedes term 2 grant in serialized file-lock order | Old callback's report is durable before effect publication; later old-token commit is `Fenced` |

`ExecutionIngressJournal` may apply a recovered pending report to Ledger on
restart. Tests assert one exact economic fact after that recovery; adapter
`commit()` itself does not call `apply_committed()` or claim `BusinessApplied`.
Adapter operations in one process share a mutex; direct Journal calls still
require the Journal's documented external serialization.

## Boundary

Two local files are not one atomic transaction. A WAL-only report or an
uncertain simulator effect requires explicit exact-file recovery. A
noncooperating pathname change after the final check remains outside this
simulation's atomic guarantee. No cross-host fencing, real Gateway, venue
ACK, order, live leader election, production WAL retention or zero-RPO claim
is established. Issue #4 remains open for those acceptance boundaries.
