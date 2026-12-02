#pragma once

#include <gtrader/ems/gro2_wal_v1.hpp>
#include <gtrader/ems/gateway_claim_queue_v1.hpp>
#include <gtrader/ems/route_planner_v1.hpp>
#include <gtrader/market_reference/durable_market_reference_v1.hpp>
#include <gtrader/strategy_sim/durable_quote_decision_v1.hpp>
#include <gtrader/trading_sim/commit_gate_v1.hpp>
#include <gtrader/execution_flow/source_manifest.hpp>
#include <gtrader/execution/async_ingress_worker_v1.hpp>

#include <filesystem>
#include <atomic>

namespace gtrader::ems {
enum class Gro2ClaimStatusV1 : std::uint8_t {
  Claimed,Backpressure,Missing,AlreadyUnknown,Unavailable,IoError
};

// Background-only adapter. A durable Ready is still not a Gateway claim.
class DurableGrc1RouteOutboxV1 {
  std::filesystem::path grc1_path_;
  Gro2WalV1 wal_;
  std::atomic<bool>* pause_before_gateway_publish_{};
  std::atomic<bool>* entered_before_gateway_publish_{};
  void pause_before_publish() const noexcept;
public:
  DurableGrc1RouteOutboxV1(std::filesystem::path gro2_path,
      std::filesystem::path grc1_path,
      Gro2WalOpenModeV1 mode=Gro2WalOpenModeV1::CreateIfMissing,
      std::function<int(int)> sync={},
      std::atomic<bool>* pause_before_gateway_publish=nullptr,
      std::atomic<bool>* entered_before_gateway_publish=nullptr)
      :grc1_path_(std::move(grc1_path)),
       wal_(std::move(gro2_path),mode,std::move(sync)),
       pause_before_gateway_publish_(pause_before_gateway_publish),
       entered_before_gateway_publish_(entered_before_gateway_publish) {}
  [[nodiscard]] bool healthy() const noexcept { return wal_.healthy(); }
  [[nodiscard]] Gro2ReadyStatusV1 enqueue_ready(
      std::uint64_t plan_id,
      const trading_sim::VerifiedRiskOmsCutV1& cut,
      const market_reference::TrustedMarketReferenceCutV1& reference,
      const strategy_sim::DurableQuoteDecisionV1& decisions,
      const strategy_sim::DurableCandidateReceiptV1& candidate,
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const execution_flow::OpenedIngressSourcesV1& sources,
      std::uint64_t expected_venue_session_id=0);
  [[nodiscard]] Gro2ClaimStatusV1 claim_fresh(
      std::uint64_t plan_id,
      const trading_sim::VerifiedRiskOmsCutV1& cut,
      const market_reference::TrustedMarketReferenceCutV1& reference,
      const strategy_sim::DurableQuoteDecisionV1& decisions,
      const strategy_sim::DurableCandidateReceiptV1& candidate,
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const execution_flow::OpenedIngressSourcesV1& sources,
      const trading_sim::CommitGateV1& gate,
      GatewayClaimQueueV1& gateway_queue,
      std::uint64_t expected_venue_session_id=0);
  // A replay receipt can claim only an existing exact Ready. It cannot
  // append a new Ready or retry an Unknown state.
  [[nodiscard]] Gro2ClaimStatusV1 claim_recovered(
      std::uint64_t plan_id,
      const trading_sim::ReplayedRiskOmsReceiptV1& receipt,
      const market_reference::TrustedMarketReferenceCutV1& reference,
      const strategy_sim::DurableQuoteDecisionV1& decisions,
      const strategy_sim::DurableCandidateReceiptV1& candidate,
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const execution_flow::OpenedIngressSourcesV1& sources,
      const trading_sim::CommitGateV1& gate,
      GatewayClaimQueueV1& gateway_queue,
      std::uint64_t expected_venue_session_id=0);
  [[nodiscard]] std::optional<bool> unknown(std::uint64_t plan_id) const {
    return wal_.unknown(plan_id);
  }
  // Persisted route scope only. This does not grant Gateway send authority.
  [[nodiscard]] std::optional<RoutePlanV1> session_bound_unknown_plan(
      std::uint64_t plan_id) const;
  // Background-only: additionally require the exact manifest/registry cut
  // persisted in GRO2 and one registered source matching this classified
  // Ingress cut. This remains a projection binding, not send authority.
  [[nodiscard]] std::optional<RoutePlanV1>
  session_bound_unknown_plan_for_source(
      std::uint64_t plan_id,
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const execution::AsyncIngressSourceCutV1& source) const;
  // Background reconciliation only. The V7 raw cut is not a classified cut
  // and this query never grants a fresh Gateway send permit.
  [[nodiscard]] std::optional<RoutePlanV1>
  session_bound_unknown_plan_for_raw(
      const execution::ExecutionIngressJournal& ingress,
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry) const;
  [[nodiscard]] std::optional<execution::IngressReconciliationWitnessV1>
  reconciliation_witness_for_raw(
      const execution::ExecutionIngressJournal& ingress,
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry) const;
  // External authority half of V9 verification. Journal separately checks
  // the named WAL and its full V7 prefix against witness.raw.
  [[nodiscard]] bool verifies_reconciliation_witness(
      const execution::TradeReportV1& report,
      const execution::IngressReconciliationWitnessV1& witness,
      const std::filesystem::path& ingress_path,
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry) const;
  [[nodiscard]] execution::IngressReconciliationVerificationV1
  verify_reconciliation_authority(
      const execution::TradeReportV1& report,
      const execution::IngressReconciliationWitnessV1& witness,
      const std::filesystem::path& ingress_path,
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry) const;
};

} // namespace gtrader::ems
