#pragma once

#include <gtrader/execution_projection/causal_settlement_evidence_v1.hpp>
#include <gtrader/execution_projection/grc2_route_permit_v1.hpp>
#include <gtrader/ems/durable_grc1_route_outbox_v1.hpp>
#include <gtrader/ems/gro2_wal_v1.hpp>
#include <gtrader/execution/async_ingress_worker_v1.hpp>
#include <gtrader/market_reference/durable_market_reference_v1.hpp>
#include <gtrader/strategy_sim/durable_quote_decision_v1.hpp>
#include <gtrader/trading_sim/grc2_transition_anchor_v1.hpp>

#include <atomic>
#include <filesystem>
#include <functional>

namespace gtrader::execution_projection {

// Background-thread adapter for one classified Ingress source and one frozen
// strategy decision journal. Its Ready/Unknown records are simulated routes.
class Grc2RouteOutboxV1 {
  std::filesystem::path grc2_path_;
  execution::ExecutionIngressJournal& ingress_;
  trading_sim::Grc2TransitionAnchorV1& anchor_;
  const market_reference::TrustedMarketReferenceCutV1& reference_;
  const strategy_sim::DurableQuoteDecisionV1& decisions_;
  const execution_flow::DurableSourceManifestV1& manifest_;
  const execution_flow::DurableIngressSourceRegistry& registry_;
  ems::Gro2WalV1 wal_;
  std::atomic<bool>* pause_before_gateway_publish_{};
  std::atomic<bool>* entered_before_gateway_publish_{};
  [[nodiscard]] std::optional<ems::Gro2RecordV1> validated_record(
      std::uint64_t plan_id,const Grc2RoutePermitV1& permit,
      std::size_t candidate_index,
      std::uint64_t expected_session) const;
  [[nodiscard]] std::optional<ems::RoutePlanV1> session_bound_unknown_plan(
      std::uint64_t plan_id,const execution::AsyncIngressSourceCutV1& source,
      std::uint64_t report_sequence,
      std::optional<Grc2SettlementRouteEvidenceV1>* evidence=nullptr) const;
public:
  Grc2RouteOutboxV1(std::filesystem::path gro2_path,
      std::filesystem::path grc2_path,
      execution::ExecutionIngressJournal& ingress,
      trading_sim::Grc2TransitionAnchorV1& anchor,
      const market_reference::TrustedMarketReferenceCutV1& reference,
      const strategy_sim::DurableQuoteDecisionV1& decisions,
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      ems::Gro2WalOpenModeV1 mode=ems::Gro2WalOpenModeV1::RecoverExisting,
      std::function<int(int)> sync={},
      std::atomic<bool>* pause_before_gateway_publish=nullptr,
      std::atomic<bool>* entered_before_gateway_publish=nullptr);
  [[nodiscard]] bool healthy() const noexcept { return wal_.healthy(); }
  [[nodiscard]] ems::Gro2ReadyStatusV1 enqueue_ready(
      std::uint64_t plan_id,const Grc2RoutePermitV1& permit,
      std::size_t candidate_index,std::uint64_t expected_session);
  [[nodiscard]] ems::Gro2ClaimStatusV1 claim_fresh(
      std::uint64_t plan_id,const Grc2RoutePermitV1& permit,
      std::size_t candidate_index,std::uint64_t expected_session,
      ems::GatewayClaimQueueV1& gateway_queue);
  [[nodiscard]] std::optional<ems::Gro2RecordV1> ready(
      std::uint64_t plan_id) const { return wal_.ready(plan_id); }
  [[nodiscard]] std::optional<bool> unknown(
      std::uint64_t plan_id) const { return wal_.unknown(plan_id); }
  // Persisted route binding for background Ingress resolution only. It
  // never authorizes a fresh Gateway claim.
  [[nodiscard]] std::optional<ems::RoutePlanV1>
  session_bound_unknown_plan_for_source(
      std::uint64_t plan_id,
      const execution::AsyncIngressSourceCutV1& source) const;
  // Captures V3 authority for a previously classified fill on this worker.
  [[nodiscard]] std::optional<Grc2SettlementRouteEvidenceV1>
  settlement_evidence_for_source(std::uint64_t plan_id,
      const execution::AsyncIngressSourceCutV1& source) const;
  // Check route evidence against the current classified cut before the
  // candidate itself has a cut or any economic state.
  [[nodiscard]] std::optional<ems::RoutePlanV1>
  session_bound_unknown_plan_for_candidate(
      const runtime::EventEnvelopeV1& candidate) const;
};

} // namespace gtrader::execution_projection
