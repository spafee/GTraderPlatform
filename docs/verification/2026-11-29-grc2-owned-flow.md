# GRC2 owned Ingress flow acceptance (2026-11-29)

Scope: Issue #73 simulated/offline test integration. The GRC2 causal flow
test now transfers both economic classified receipts from a background
resolver thread to the business owner through `OwnedIngressBridgeV1` with
capacity two. The producer binds its thread and publishes the resolved value;
the owner takes it before `AppliedIngressProjectionV1::apply`. The test checks
the bridge is empty after each take, then preserves the admit-A/fill-A/admit-B,
later fill, process-kill and replay assertions.

This tests the bridge in the causal scenario. The caller still constructs and
coordinates the bridge and resolver threads; no general runtime wiring,
nonempty-source Outbox claim, multiple-source cut, or real venue behavior is
claimed. Issue #73 remains open.

On the starting `main` merge `ddb823d94e6fa52f8fc291ef69447f53cff766a9`
(PRs #85, #87, #86), macOS AppleClang 21 Debug and Release full builds and
CTest each passed 67/67. `grc2_causal_flow_v1` passed 10 consecutive runs
in each configuration. The later main containing GRO2 V3 and this PR's exact
HEAD CI require separate validation before integration.

After PR #88 merged, this branch incorporated `main` at
`66649d4dd3328be33c1d756a7b7fbe99b7b12802`. The combined tree's full
macOS Debug and Release CTest each passed 67/67. Exact-head Ubuntu/macOS
Debug/Release CI and post-merge main CI remain pending.
