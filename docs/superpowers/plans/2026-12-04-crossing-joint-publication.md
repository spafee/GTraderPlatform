# Crossing joined economic publication plan

**Goal:** A Crossing consumer may publish a complete offline Settlement handoff only while the V3 internal pair, external Risk/OMS consumption, Position checkpoint and all classified source cuts agree, including after restart.

**Base:** PR #206 `c3df6cd`; ADR-0022 and Issue #5. No real venue, funds instruction or production rollout. Independent physical-host tests are deferred by the operator.

## Design

Create a small `crossing_recovery` coordinator above Risk, Position and Settlement. It does not own a second quantity ledger or rewrite a source WAL. Its `capture` checks the complete Risk scan and cuts, asks Position V2 to capture, reads Settlement's verified handoff, then rechecks Risk, OMS and source cuts before returning. Its `read` performs the same proof after restart. A Position checkpoint left by a failed post-capture check is not published by this coordinator. Callers of this Crossing flow must use its returned handoff as their completeness signal.

A verified source set is borrowed only for the call. Repeated reads must reject pending raw reports, missing or changed V3 pair proof, unmatched external report, OMS/Risk divergence, a changed source cut, or a stale Position checkpoint. No durable joint WAL is added: every restart reopens the existing authoritative WALs and recomputes the proof.

## Steps

1. Add a failing integrated test calling the new coordinator after the four-fact Crossing recovery. Assert exact Position and Settlement lines and Risk/OMS/source cuts, with no duplicate fact.
2. Implement read-only pre/post proof and `capture`/`read`, using existing Risk discovery, Position V2 and Settlement handoff APIs. Keep modules layered via a new `crossing_recovery` library.
3. Inject raw-pending, internal route revocation, missing external Risk binding and Position checkpoint interruption; show unavailable before repair and exact recovery after restart. Verify first rejected OMS command result is unchanged.
4. Run targeted and full local Debug/Release CTest, exact-head four-matrix CI, independent review, Draft PR, merge only after gates, postmerge CI, and update Issue #5. Keep unsupported GRO2 and independent-host limits explicit.
