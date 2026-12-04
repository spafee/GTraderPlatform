# Crossing GRO2 single-owner offline verification

**Issue:** #5
**Scope:** original Crossing OMS hold through GRO2 V7 Ready/Unknown, strict external Ingress admission, Risk/OMS reconciliation and joint publication.

## Authority and failure observations

- OMJ V9 persists one first-result route choice with the original external hold. CRO1 is a secondary witness; neither a second GRO1 nor GRO2 plan may create another quantity owner for that hold.
- CHH1 binds the original OMJ/GRK and route evidence to exact filesystem identities and historical prefixes. GRO2 V7 Ready references CHH1, and Unknown is durable before the simulated Gateway queue publishes its plan.
- The post-Unknown verifier checks the historical cuts, current OMJ choice and original hold quantity progress. The joint economic gate also checks the current Risk route binding and all source and consumer cuts.
- The integrated GRO2 fixture exercises Ready replay, wrong stream and plan, unavailable Unknown before claim, queue publication, wrong session and price, replaced OMJ/GRK/registry/manifest/GTB/GIR/internal WAL/CHH1/external WAL identities, raw pending rejection, two external partial fills, cancel-pending late fill, final Risk/OMS consistency, joint Position/Settlement publication, and GRO2/CRO1 reopening.
- Existing GRO1 fixture exercises the same original-hold ownership and four-fact gate. Generic GRO2 frame/WAL tests retain V1–V6 compatibility and sync/uncertain-tail cases.

## Local evidence

- Final local Debug: `cmake --build /tmp/gtrader-issue5-gro2-debug -j8` then `ctest --test-dir /tmp/gtrader-issue5-gro2-debug -j8 --output-on-failure`; build succeeded, 161/161 tests passed. Logs: `/tmp/gtrader-issue5-gro2-exact-debug-build.log`, `/tmp/gtrader-issue5-gro2-exact-debug-ctest.log`.
- Final local Release: `cmake --build /tmp/gtrader-issue5-gro2-release -j8` then `ctest --test-dir /tmp/gtrader-issue5-gro2-release -j8 --output-on-failure`; build succeeded, 161/161 tests passed. Logs: `/tmp/gtrader-issue5-gro2-exact-release-build.log`, `/tmp/gtrader-issue5-gro2-exact-release-ctest.log`.
- Independent read-only code review found an OMJ/Risk post-Unknown authority gap; the quantity-progress and Risk-aware gate corrections were re-reviewed with no remaining important finding.
- Draft PR, exact-head four-matrix GitHub CI and postmerge main CI remain pending at this record's creation.

Independent physical macOS/Linux host checks remain deferred at the operator's request. This record establishes no venue ACK, live trading behavior, production deployment, cross-host fencing or legal approval.
