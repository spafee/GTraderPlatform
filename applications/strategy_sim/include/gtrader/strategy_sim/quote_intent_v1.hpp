#pragma once

#include <gtrader/market_reference/durable_market_reference_v1.hpp>
#include <gtrader/strategy_sim/in_memory_quote_evaluator_v1.hpp>

#include <optional>

namespace gtrader::strategy_sim {

// A trusted reference must remain current for each new decision. Historical
// duplicate quotes reuse the original decision without refreshing the cut.
class QuoteIntentEvaluatorV1 {
  InMemoryQuoteEvaluatorV1 core_;
  std::optional<market_reference::TrustedMarketReferenceCutV1> reference_cut_;

public:
  QuoteIntentEvaluatorV1(StrategyIntentConfigV1 config,
                         contracts::MarketReferenceV1 reference);
  QuoteIntentEvaluatorV1(StrategyIntentConfigV1 config,
                         market_reference::TrustedMarketReferenceCutV1
                             reference_cut);
  [[nodiscard]] bool healthy() const noexcept { return core_.healthy(); }
  [[nodiscard]] QuoteDecisionV1 evaluate(
      const NormalizedTopOfBookV1& book,
      std::uint64_t evaluation_time_ns);
};

} // namespace gtrader::strategy_sim
