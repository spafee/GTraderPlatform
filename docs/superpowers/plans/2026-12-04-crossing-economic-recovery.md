# Crossing economic recovery implementation plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [x]`) syntax for tracking.

**Goal:** Complete Issue #5's offline Crossing-to-external execution and restart acceptance without treating an OMS hold or Crossing candidate as an economic fill.

**Architecture:** Preserve OMS as order/quantity owner and Ingress/Fact Ledger as source/fact owners. Bind each internal pair to an independently durable route decision before its two Ingress facts can complete the pair; bind an external residual to one OMS hold and one durable simulated Gateway route before a report can be applied. Recovery must scan both source authorities and replay exact results before publishing Position, Risk, or Settlement completeness.

**Tech Stack:** C++20, CMake/CTest, existing GTB/GTW/OMJ/GRC1/GRO2 and simulated Gateway contracts.

**Spec:** `docs/architecture/ADR-0022-CROSSING-ROUTE-PROVENANCE.md` and [Issue #5](https://github.com/spafee/GTraderPlatform/issues/5), especially the 2026-12-03 Crossing handoff; also `docs/architecture/ADR-0001-CROSSING-BOUNDARY.md` and `docs/architecture/ADR-0002-OMS-QUANTITY-HOLDS.md`.

## Global Constraints

- Offline simulation only; no real venue order, funds instruction, or production deployment.
- Reuse `contracts::Side`, integer lots/ticks, tenant-scoped OMS command and reservation IDs, and source-scoped Ingress events.
- A candidate or hold is not a fill. Unknown commit outcomes remain unavailable until exact-ID reconciliation.
- Keep V1/V2 pair bindings readable, but do not promote their self-asserted identity into a new route-authority proof.
- Preserve original WALs and append compatible versioned records; never silently rewrite an economic result.
- Run macOS local Debug/Release and exact-head Ubuntu/macOS Debug/Release CI; independent physical-host tests remain deferred by the operator.

## Review Focus

- A valid-looking internal pair with no durable route decision must not create an OMS fill.
- A valid-looking external report for the residual with a wrong session, source, hold, quantity, or route state must remain unclassified.
- A rejected command retried under the same ID after capacity changes must retain its first result.
- A crash between either fact and its OMS/Risk/Settlement consumption must replay one result, with no duplicate fact.
- A pending raw Ingress tail must block every downstream complete checkpoint until classified or explicitly reconciled.

---

### Task 1: Authority and identity design

- [x] Map the exact current pair, Risk, OMS, GRC1/GRO2, Ingress and Settlement authority paths and identify which state can be reused without a second reservation ledger.
- [x] Write a versioned internal route decision and external residual handoff contract in an ADR. Specify tenant/order/revision/intent, pair command, both reservation IDs, source stream/epoch/event, route decision identity, reference/policy versions, and exact durable file cuts.
- [x] Specify what a legacy GTB V1/V2 recovery may replay and why a new strict route cannot infer proof from those records alone.
- [x] Review the ADR against the five failure modes above before editing executable code.

### Task 2: Durable internal route provenance

- [x] Add a failing cross-Journal test: a two-leg pair with correct fields but no independently recorded internal route must not apply an OMS fill.
- [x] Implement append-only, CRC-framed and fsynced route acceptance with identity/path checks and explicit unknown-sync recovery; bind the accepted record to the pair's persistent binding without modifying old formats in place.
- [x] Require the route proof during strict pair reconciliation, including a second check before OMS effect. Keep an explicit legacy replay path for already checkpointed historical pairs.
- [x] Test wrong tenant/source/epoch/event, changed proposal or hold, same-ID changed payload, duplicate, two sources, torn/corrupt frame, path replacement, fsync uncertainty, restart, and stale authority.
- [x] Run targeted tests, then full local Debug/Release, independent review, exact-head CI, Draft PR, merge, and postmerge CI.

### Task 3: One external residual authority without double reservation

- [x] Add a failing test showing that the 20-lot residual in `cross_journal_recovery_test.cpp` cannot be treated as filled by `reserve_external` alone.
- [x] Bind the existing OMS external hold to one GRC1/GRO2 Ready/Unknown simulated route by a durable identity/cut handoff. If the existing GRC1 OMS state would double-count the hold, migrate the route adapter to consume the already held quantity rather than reserve it again.
- [x] Require a source/session/price/quantity/hold-bound Gateway report to pass strict Ingress admission. Record raw unknown reports without economic promotion when route authority is absent.
- [x] Test partial fills, duplicate and changed execution IDs, wrong scope/session, report sequence gaps, rejected old command replay, fresh residual command, cancel pending and late fill, Gateway Unknown, and crash/restart.
- [x] Verify `internal + external + executed <= authorized` at every durable cut and exact replay of first rejected command results.

### Task 4: Joined economic consumers

- [x] Rebuild Risk and OMS from durable journals, scan both internal and external sources, and reconcile the pair and residual without changing historical results.
- [x] Build Position and Settlement from the same classified source cuts. Assert both legs plus external residual conserve lots, no duplicate Fact Ledger entries, and no checkpoint beyond a pending raw tail.
- [x] Inject failures between source fact, OMS command, Risk consumption, Position checkpoint, and Settlement receipt; restart and verify exact replay or explicit unavailable state.
- [x] Run combined and full Debug/Release CTest, exact-head four-matrix CI, independent review, merge, postmerge main CI, and update Issue #5 with evidence and remaining real-venue limits.


### Completion evidence reconciliation (2026-12-09)

- The plan's internal pair proof and joint publication gate are delivered by PR #207; durable session/source-bound GRO1 residual routing is PR #206; single-owner OMS hold, CHH1, GRO2 V7 and Risk-aware external recovery are PR #208. PR #208 preserves the original OMS hold as the sole quantity owner; no second reservation ledger is introduced.
- PR #208 integrated evidence covers two internal legs and two external partial fills, wrong route/source/session/price, raw pending, first-result replay, cancel-pending late fill, restart, current Risk/OMS reconciliation and four-fact Position/Settlement publication. `crossing_external_residual_test.cpp` also rejects premature checkpoints and publication after identity/prefix replacement.
- PR #208 exact head `b2eb8815b30b41aaf7cdabe4103fb4a1e7456f00` passed full local macOS Debug/Release 161/161 each and exact hosted Ubuntu/macOS Debug/Release 4/4: https://github.com/spafee/GTraderPlatform/actions/runs/47286900525. Independent review's post-Unknown authority finding was fixed and re-reviewed.
- PR #208 merged at `179532bb41660c1cbbf2363397dc2447b9e734c5`; post-merge main CI passed all four configurations: https://github.com/spafee/GTraderPlatform/actions/runs/47288229715. Current full macOS Debug/Release CTest passed 213/213 each.
- Updated ADR-0022 and the Issue #5 evidence handoff in https://github.com/spafee/GTraderPlatform/issues/5#issuecomment-7546185230. Broader Issue #5 acceptance, any supplied historical archive acceptance, and real-venue/physical-host validation remain outside this offline slice.
