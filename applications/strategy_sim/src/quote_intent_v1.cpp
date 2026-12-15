#include <gtrader/strategy_sim/quote_intent_v1.hpp>

#include <utility>

namespace gtrader::strategy_sim {

QuoteIntentEvaluatorV1::QuoteIntentEvaluatorV1(
    StrategyIntentConfigV1 config,contracts::MarketReferenceV1 reference)
    :core_(std::move(config),std::move(reference)) {}

QuoteIntentEvaluatorV1::QuoteIntentEvaluatorV1(
    StrategyIntentConfigV1 config,
    market_reference::TrustedMarketReferenceCutV1 reference_cut)
    :core_(std::move(config),reference_cut.evidence().reference),
     reference_cut_(std::move(reference_cut)) {
  if (core_.healthy() &&
      !market_reference::DurableMarketReferenceV1::verify_current(*reference_cut_)) {
    core_.valid_=false;
    core_.invalid_reason_=QuoteDecisionReasonV1::StaleReference;
  }
}

QuoteDecisionV1 QuoteIntentEvaluatorV1::evaluate(
    const NormalizedTopOfBookV1& book,
    std::uint64_t evaluation_time_ns) {
  // Preserve the original validation order. Range and replay checks take
  // precedence over reference freshness, which in turn precedes gap checks.
  if (reference_cut_ && core_.healthy() && book.sequence>core_.seen_count() &&
      book.sequence<=core_.config_.max_sequence &&
      !market_reference::DurableMarketReferenceV1::verify_current(*reference_cut_)) {
    core_.locked_=true;
    return {QuoteDecisionStatusV1::Unavailable,QuoteDecisionReasonV1::StaleReference,{}};
  }
  return core_.evaluate(book,evaluation_time_ns);
}

} // namespace gtrader::strategy_sim
