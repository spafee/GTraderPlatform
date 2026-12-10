# Host Post-Handoff Economic Reconciliation Design

## Intent

Complete the outstanding offline acceptance case in the Trading Application Host work: after a hosted Execution owner faults before route readiness, restart recovery resumes the durable route and records a simulated Gateway handoff, then the system must prove either a deterministic simulated economic result or a still-unresolved Unknown state. The current test stops after `HandoffObserved`, leaving the source cut at 1, position at 0, and reservation at 4.

The design must keep venue facts authoritative. `HandoffObserved` proves only that the local simulated Gateway accepted the route handoff. It does not prove a venue fill or a no-fill result. A fixture may supply a deterministic simulated TradeReport as explicit test input, but recovery must never derive that report from `Unknown`.

## Goals

- Extend the hosted restart fixture to consume an explicitly supplied simulated TradeReport through the existing message-bus, durable ingress, projection, and Risk/OMS settlement path.
- Prove idempotent replay and one-time effects across restart: source cut advances exactly once, the position reflects the fixture report, and the held reservation is reconciled exactly once. GRO2 Unknown remains durable as a no-resend fence; the explicit TradeReport resolves the economic obligation, not the historical Gateway handoff observation.
- Keep an independent unresolved-Unknown scenario fail-closed: no invented TradeReport, no duplicate Gateway claim, source cut and position unchanged, and reservation held.
- Preserve the production boundary: offline/simulated only, no venue ACK or production-facing assertion.
- Update the PR #257 handoff evidence with precise state and an explicit statement that Unknown is still unresolved until a TradeReport or separately authorized terminal no-fill fact exists.

## Non-goals

- Define or implement live venue order reconciliation, broker polling, cancel/replace, or an authoritative no-fill protocol.
- Infer fills from a Gateway handoff, timeout, process restart, or absence of a TradeReport.
- Change GRC2 replay semantics, route-permit authority, or the public Runtime Host API.
- Mark PR #257 ready, merge it, or claim formal review acceptance.

## Existing behavior

The fault fixture stops at `WaitReady`, with event 301 / sequence 1 unresolved and no Gateway claim. Its restart callback recovers route permit 1, writes GRO2 Ready/Unknown, claims the route, and observes `HandoffObserved`. That callback currently consumes the Gateway response and returns without transferring it to the hosted owner loop. Replaying the original GRC2 event is a business replay and correctly causes no second claim, fill, or position change. The test then asserts source cut 1, position 0, reservation 4, and `unknown(86) == true`.

The owner loop already has a deterministic simulated-fill path for newly processed commands: it turns an explicit `CausalSimulationCommandV1` fixture outcome into a TradeReport, publishes it on the trade bus, commits ingress, applies the fill projection, and reconciles the reservation. The restart fixture must not reuse this behavior implicitly from Unknown; any report used in recovery must be explicit and separately validated against the recovered route and permit.

## Proposed behavior

Treat recovery as a two-outcome fixture contract:

1. **Explicit simulated report supplied.** After recovery re-establishes the permit and observes the existing local handoff, the test provides one deterministic TradeReport whose route identity, source, session, quantity, price, and execution identity match the recovered command. The report enters through the existing trade message and durable ingress path. Assertions cover the exact source sequence, Risk/OMS settlement, position, and reservation. GRO2 Unknown remains set so the handoff cannot be retried; the accepted TradeReport resolves the economic obligation. Replaying the original command and replaying/recovering the report must not duplicate the Gateway claim or economic effect.
2. **No report supplied; Unknown remains.** Recovery does not synthesize a report and does not clear Unknown. Replaying the original command remains a no-op; source cut and position stay at their prior values, reservation remains held, and the route remains marked Unknown. This branch is explicitly unresolved, not a terminal economic recovery.

The implementation may add a narrow recovery handoff input to the hosted fixture/owner adapter, but must not broaden the generic Host API. It should reuse existing route, TradeReport, durable ingress, projection, and settlement contracts. If the current owner API cannot consume a recovered report without fabricating an original command execution, introduce the smallest owner-local continuation seam with a typed, permit-bound report input; do not add a generic “resolve Unknown” API.

## Constraints

- Operate only in offline fixtures and simulated Gateway code.
- Use TDD: first add a failing hosted recovery test for the explicit report outcome and retain the Unknown branch assertions; confirm the failure is due to missing reconciliation before implementation.
- Preserve single-owner rules: the test startup callback must not race or concurrently consume storage/Gateway responses with the owner loop.
- Maintain durable ordering: TradeReport must be accepted through existing ingress validation before Risk/OMS and position projection advance.
- Verify both branches across the established four CI configurations before updating exact-head evidence.
- Keep PR #257 Draft pending formal GitHub review; do not merge main.

## Acceptance evidence

For the explicit simulated report branch, the test must prove one durable TradeReport, expected applied source cut, expected final position and reservation, a settled economic obligation while the durable no-resend Unknown marker remains set, no duplicate claim, and idempotent restart/replay. For the unresolved control before a report is supplied, it must prove no TradeReport, no duplicate claim, unchanged economic position/source cut, reservation remains held, and Unknown remains set. The test output and handoff document must distinguish those outcomes.

## Builder decisions

- Keep the existing Unknown case as a deliberate unresolved control rather than pretending it can be reconciled without a terminal fact.
- Use an explicit deterministic simulated TradeReport as the only terminal economic outcome added in this slice; no-fill requires a separate authoritative protocol and stays out of scope.
- Prefer a typed owner-local continuation seam if needed, while keeping the generic Host API unchanged.
- Do not alter source semantics merely to make the acceptance checkbox appear complete; report unresolved Unknown as unresolved.
