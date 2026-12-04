#pragma once

#include <gtrader/strategy_sim/durable_common_plugin_decision_v1.hpp>

namespace gtrader::strategy_sim {

// Candidate values for a GRO2 V6 Ready. The storage owner must reread this
// exact pair at Ready, Claim and the economic effect boundary.
struct CommonPluginRouteEvidenceV1 {
  DurableCandidateReceiptV1 decision;
  std::uint64_t common_plugin_fingerprint{};
};

[[nodiscard]] std::optional<CommonPluginRouteEvidenceV1>
read_common_plugin_route_evidence_v1(
    const std::filesystem::path& common_path,
    const CommonPluginDecisionHeaderV1& header,
    const StrategyIntentConfigV1& config,
    const std::filesystem::path& reference_path,
    std::span<const std::filesystem::path> approval_paths,
    const std::filesystem::path& module_path,
    const std::filesystem::path& helper_path,
    const TrustedCommonPluginDecisionReceiptV1& common,
    const TrustedDurableQuoteRecordReceiptV1& raw);

} // namespace gtrader::strategy_sim
