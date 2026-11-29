# GRO2 causal frame preparation (2026-11-29)

Scope: simulated/offline Issue #73 work, based on `codex/grc2-causal-cut`.

The fixed 404-byte GRO2 frame now recognizes version 3 Ready and Unknown
records. Version 3 keeps the route and durable evidence field positions, but
identifies a GRC2 causal ACK in fields 13–21 and its journal path in field 41.
It requires the expected Gateway session in field 46. Existing versions 1
and 2 retain their validation and wire size. Unknown versions still fail
closed. `DurableGrc1RouteOutboxV1` continues to create only versions 1/2 and
its session-bound lookup accepts only version 2.

This is a format prerequisite. No adapter yet verifies a GRC2 ACK against an
active Ingress writer or creates a version 3 route claim. A decoded GRO2 V3
record alone grants no send authority.

Verification on macOS AppleClang 21:

- Tests first failed as expected on unsupported V3 encode/append.
- Debug: `cmake -S . -B /tmp/gtrader-grc2-route-debug -DCMAKE_BUILD_TYPE=Debug -DBUILD_TESTING=ON`; full build and `ctest --test-dir /tmp/gtrader-grc2-route-debug --output-on-failure -j2`: 66/66 passed.
- Release: same configuration at `/tmp/gtrader-grc2-route-release` with `-DCMAKE_BUILD_TYPE=Release`; full build and CTest: 66/66 passed.

At the initial format commit, Linux, exact-head CI, independent review, and
post-merge main CI were pending.

## Subsequent integration evidence

The original format-only head `358213592230d59a708117319c746f0ee1769e13`
passed exact-head Ubuntu/macOS Debug/Release CI run 46218111516, all four
Build/Test jobs. Independent read-only review found no Critical or Important
finding and confirmed that the GRC1 Outbox cannot treat V3 as send authority.
After PRs #87 and #86 merged to `main`, this branch merged main through
`ddb823d94e6fa52f8fc291ef69447f53cff766a9`. The combined tree passed
local macOS Debug and Release full CTest, 67/67 each. A new exact-head
four-matrix CI and post-merge main CI are still required for this combined
head.
