#pragma once

#include <gtrader/ems/gro2_wal_v1.hpp>
#include <gtrader/ems/route_planner_v1.hpp>
#include <gtrader/market_reference/durable_market_reference_v1.hpp>
#include <gtrader/strategy_sim/durable_quote_decision_v1.hpp>
#include <gtrader/trading_sim/commit_gate_v1.hpp>
#include <gtrader/execution_flow/source_manifest.hpp>

#include <filesystem>

namespace gtrader::ems {

// Background-only adapter. A durable Ready is still not a Gateway claim.
class DurableGrc1RouteOutboxV1 {
  std::filesystem::path grc1_path_;
  Gro2WalV1 wal_;
public:
  DurableGrc1RouteOutboxV1(std::filesystem::path gro2_path,
      std::filesystem::path grc1_path,
      Gro2WalOpenModeV1 mode=Gro2WalOpenModeV1::CreateIfMissing)
      :grc1_path_(std::move(grc1_path)),wal_(std::move(gro2_path),mode) {}
  [[nodiscard]] bool healthy() const noexcept { return wal_.healthy(); }
  [[nodiscard]] Gro2ReadyStatusV1 enqueue_ready(
      std::uint64_t plan_id,
      const trading_sim::VerifiedRiskOmsCutV1& cut,
      const market_reference::TrustedMarketReferenceCutV1& reference,
      const strategy_sim::DurableQuoteDecisionV1& decisions,
      const strategy_sim::DurableCandidateReceiptV1& candidate,
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const execution_flow::OpenedIngressSourcesV1& sources);
  [[nodiscard]] std::optional<bool> unknown(std::uint64_t plan_id) const {
    return wal_.unknown(plan_id);
  }
};

} // namespace gtrader::ems
