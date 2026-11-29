# Owned Ingress bridge: local verification

Scope: Issue #73, simulated/offline single-source resolution transfer. The
bridge owns copied resolved values between one background resolver and one
business owner. It does not confirm venue delivery or durable application.

## Behavior checked

- Constructor rejects capacity below 2. Producer binding is idempotent on
  the bound thread and rejects another thread.
- Publication rejects unresolved results and values whose resolver thread
  does not match the producer. A full ring returns `Full`; the same value
  succeeds after the owner drains one slot.
- Capacity-2 wraparound preserves sequence 1, 2, 3 and exposes pending
  queued values after producer join. A value already taken belongs to the
  owner and is no longer counted. Wrong-thread owner polling is rejected.
- The owner polls and applies non-economic values inside
  `HotPathIoScopeV1` with zero observed `operator new` calls. Source
  inspection shows the poll only moves a value and updates atomics; this
  guard is not a syscall tracer.
- The existing simulated Ingress/Outbox/projection acceptance transfers
  both economic and non-economic resolved values through the bridge. Its
  wrong-session, Ready-only, foreign-source, owner-thread and replay checks
  remain in place.

## Local commands

| Command | Observed result |
| --- | --- |
| `cmake -S . -B /private/tmp/gtrader-owned-bridge-debug-20261129 -DCMAKE_BUILD_TYPE=Debug` and `cmake --build /private/tmp/gtrader-owned-bridge-debug-20261129 -j4` | Exit 0 |
| `ctest --test-dir /private/tmp/gtrader-owned-bridge-debug-20261129 --output-on-failure -j4` | 60/60 passed |
| `cmake -S . -B /private/tmp/gtrader-owned-bridge-release-20261129 -DCMAKE_BUILD_TYPE=Release` and `cmake --build /private/tmp/gtrader-owned-bridge-release-20261129 -j4` | Exit 0 |
| `ctest --test-dir /private/tmp/gtrader-owned-bridge-release-20261129 --output-on-failure -j4` | 60/60 passed |
| `ctest --test-dir /private/tmp/gtrader-owned-bridge-debug-20261129 -R owned_ingress_bridge_v1 --repeat until-fail:20 --output-on-failure` | 20 consecutive passes |
| `ctest --test-dir /private/tmp/gtrader-owned-bridge-release-20261129 -R owned_ingress_bridge_v1 --repeat until-fail:20 --output-on-failure` | 20 consecutive passes |
| `git diff --check` | Exit 0 |

The initial focused build was red because the planned bridge source did not
exist. After implementation, the focused Debug bridge and integrated
projection tests passed 2/2. No independent power-loss or real venue test is
claimed. PR exact-head Ubuntu/macOS Debug/Release CI and post-merge main CI
must be recorded separately.

Independent read-only code review found no Critical or Important issue. It
noted that a longer repeated fill/drain test would extend wraparound
coverage; the current capacity-two test crosses one wrap and checks order.

## Integration with GRC2 main (2026-11-29)

The bridge branch merged `main` at `94690058848b44bcdf7006fcaf0c19bcd1de0729`
after PRs #85 and #87. The two text conflicts were resolved by retaining
both source registrations in `CMakeLists.txt` and both forward declarations
in `ingress_projection_bridge_v1.hpp`; no business behavior was removed.
The combined tree built with AppleClang 21 and passed full macOS Debug and
Release CTest, 67/67 each, using `-j2` builds and tests at
`/tmp/gtrader-bridge-integration-{debug,release}`. The original PR head
`09b47737c67059ae5e07149e5ae5753bc94a157b` passed exact-head
Ubuntu/macOS Debug/Release CI run 46216351312 (attempt 2), but the new
combined head needs its own four-matrix CI before merge.
