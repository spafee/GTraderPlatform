# 2026-11-13 补充执行：回归基线与跨模块集成路线

**Status:** Verified local legacy build / proposed integration / branch review required.

## 本次实际验证
- Source: previously delivered `gtep-runtime-poc-v0.6-20261109.zip`, extracted in isolated local workspace (not copied into GitHub).
- Command: `cmake -S <extracted-root> -B <build> -DCMAKE_BUILD_TYPE=Release && cmake --build <build> -j4 && ctest --test-dir <build> --output-on-failure`.
- Actual result: **8/8 CTest passed** on 2026-11-13. It covers runtime, plugin, recovery, durable outbox, execution lifecycle, execution ingress and fact corrections.
- Important: this verified legacy archive is **not** yet the GTraderPlatform repository build. Historical results are NOT evidence of integrated CI, production RPO=0, high availability, exchange connectivity, or latency.

## Architecture conclusion from the Crossing vertical slice

Internal Crossing is an independent *business capability* and code module, while EMS is its orchestrator:
1. Strategy sends a trade intent, OMS establishes authoritative remaining quantity.
2. Risk grants a scoped admission and reserves exposure; Compliance determines whether the specific account/market/product transfer is allowed.
3. EMS may route a portion to Crossing. The existing C++20 `propose()` returns a **non-executable candidate only**.
4. To execute: a future order-owned reservation mechanism must atomically protect buy/sell quantities against external routing, cancellation, replace and duplicate proposal.
5. Only after a legally valid matching/confirmation process can immutable execution facts be emitted. A proposal is not a fill.
6. EMS routes eligible residual quantity to a venue only after order authority settles any in-flight internal reservation.

## Critical invariant & pending contract

For each authoritative order revision, at all times:
`executed_qty + external_reserved_qty + internal_reserved_qty + cancelled_qty <= original_order_qty`.

The invariant is a **design target**, not yet implemented; in a full OMS lifecycle amendment/replacement must use revision-specific balances instead of naïvely treating all revisions as a single static total.

Minimal forthcoming contracts:
- `ReserveInternalCandidate {idempotency_key, buy_order_id/revision, sell_order_id/revision, proposed_lots, pricing_snapshot_id, risk_authorization_id, compliance_policy_version}`
- `InternalReservationCommitted / InternalReservationRejected`
- `InternalMatchConfirmed / InternalMatchAborted / InternalReservationExpired`
- `RouteResidualExternally` must verify authoritative OMS remaining and active reservation counts.

**Do not** treat a non-zero risk token as a validated authorization, and do not infer regulatory permission from an allowlist alone. Policy and price proofs must be verified by trusted components.

## Data model change proposed

Keep separate global identities for `ExecutionIntent`, `Order`, `OrderRevision`, `ChildOrder`, `CrossingProposal`, `Reservation`, and `ExecutionFact`. Quantity represents instrument-specific integer lots with explicit scaling metadata; price ticks require a referenced instrument tick rule. Version and idempotency scope always include tenant, logical owner, partition, and version. A proposal ID never becomes an execution ID by coercion.

Existing `ExecutionIntentV1` and `EventEnvelopeV1` remain unchanged; this note specifies a future contract only, and does not change an installed ABI or wire Schema.

## Next concrete coding priorities

1. Merge/review first Crossing prototype only after GitHub Actions Debug + Release complete; do not use the prototype for live trading.
2. Import historical v0.6 code in a dedicated legacy namespace/target, respecting the existing `gtrader::` contracts; rerun all 8 historical CTest tests in repository CI.
3. Build `OrderReservationLedger` simulator (single writer, explicit idempotency, revision fencing); test cancel-versus-cross and external-route-versus-cross races.
4. Connect normalized raw ingress to execution facts with durable consumer offsets, replay, duplicate recovery and invalid-event quarantine.
5. Add an end-to-end simulation from trade intent through EMS/Crossing OR external route into execution facts and position projection.
