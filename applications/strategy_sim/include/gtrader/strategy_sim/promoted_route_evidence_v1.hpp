#pragma once

#include <gtrader/strategy_sim/durable_plugin_decision_v1.hpp>
#include <gtrader/strategy_sim/durable_quote_decision_v1.hpp>

namespace gtrader::strategy_sim {

// Derived values for offline plugin validation. They are not route authority;
// the storage owner must reread both prefixes and current policy at every
// Ready, Claim, and economic admission boundary.
struct PromotedRouteEvidenceV1 {
  DurableCandidateReceiptV1 decision;
  std::uint64_t promotion_fingerprint{};
};

[[nodiscard]] std::optional<PromotedRouteEvidenceV1>
read_promoted_route_evidence_v1(
    const std::filesystem::path& promotion_path,
    const PluginDecisionBindingV1& binding,
    const StrategyIntentConfigV1& config,
    const std::filesystem::path& reference_path,
    const TrustedPromotedDecisionReceiptV1& promoted,
    const TrustedDurableQuoteRecordReceiptV1& raw);

// Historical V5 correlation. Callers must obtain newly reread recovery views
// for the exact economic cut; this result cannot authorize a fresh claim.
[[nodiscard]] std::optional<PromotedRouteEvidenceV1>
read_recovered_route_evidence_v1(
    const RecoveredQuoteHistoryViewV1& raw,
    const RecoveredPluginDecisionHistoryViewV1& promoted,
    const StrategyIntentConfigV1& config,std::uint64_t qd_index);

} // namespace gtrader::strategy_sim
