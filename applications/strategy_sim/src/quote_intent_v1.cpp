#include <gtrader/strategy_sim/quote_intent_v1.hpp>

#include <limits>
#include <utility>

namespace gtrader::strategy_sim {
namespace {
bool valid_config(const StrategyIntentConfigV1& c) {
  return c.source.tenant && c.source.feed && c.source.partition &&
      c.source.epoch && c.account && c.book && c.venue && c.instrument &&
      (c.side==contracts::Side::Buy || c.side==contracts::Side::Sell) &&
      c.threshold_ticks>0 && c.lots && c.max_sequence && c.max_age_ns &&
      c.intent_id_base>0 &&
      c.max_sequence<=std::numeric_limits<std::uint64_t>::max()-
          c.intent_id_base;
}
bool matches_reference(const StrategyIntentConfigV1& c,
                       const contracts::MarketReferenceV1& r) {
  return r.valid() && r.book.tenant_id==c.source.tenant &&
      r.book.account_id==c.account && r.book.book_id==c.book &&
      r.instrument.venue_id==c.venue &&
      r.instrument.instrument_id==c.instrument;
}
QuoteDecisionV1 unavailable(QuoteDecisionReasonV1 reason) {
  return {QuoteDecisionStatusV1::Unavailable,reason,{}};
}
} // namespace

QuoteDecisionV1 derive_promoted_quote_decision_v1(
    const StrategyIntentConfigV1& config,const NormalizedTopOfBookV1& quote,
    const QuoteDecisionV1& recorded_builtin,bool plugin_signal) noexcept {
  const bool valid_baseline=recorded_builtin.reason==QuoteDecisionReasonV1::None &&
      ((recorded_builtin.status==QuoteDecisionStatusV1::Candidate &&
        recorded_builtin.intent.has_value()) ||
       (recorded_builtin.status==QuoteDecisionStatusV1::NoSignal &&
        !recorded_builtin.intent));
  if (!valid_config(config) || !valid_baseline ||
      !(quote.source==config.source) || quote.venue!=config.venue ||
      quote.instrument!=config.instrument || !quote.sequence ||
      quote.sequence>config.max_sequence)
    return {QuoteDecisionStatusV1::Unavailable,
        QuoteDecisionReasonV1::JournalUnavailable,{}};
  if (!plugin_signal)
    return {QuoteDecisionStatusV1::NoSignal,QuoteDecisionReasonV1::None,{}};
  return {QuoteDecisionStatusV1::Candidate,QuoteDecisionReasonV1::None,
      contracts::ExecutionIntentV1{config.intent_id_base+quote.sequence,
          config.source.tenant,config.account,config.book,config.venue,
          config.instrument,config.side,config.threshold_ticks,config.lots,0}};
}

QuoteIntentEvaluatorV1::QuoteIntentEvaluatorV1(
    StrategyIntentConfigV1 config,contracts::MarketReferenceV1 reference)
    :config_(std::move(config)),reference_(std::move(reference)) {
  invalid_reason_=!valid_config(config_)
      ? QuoteDecisionReasonV1::InvalidConfig
      : !matches_reference(config_,reference_)
          ? QuoteDecisionReasonV1::InvalidReference
          : QuoteDecisionReasonV1::None;
  valid_=invalid_reason_==QuoteDecisionReasonV1::None;
}

QuoteIntentEvaluatorV1::QuoteIntentEvaluatorV1(
    StrategyIntentConfigV1 config,
    market_reference::TrustedMarketReferenceCutV1 reference_cut)
    :QuoteIntentEvaluatorV1(std::move(config),
                            reference_cut.evidence().reference) {
  reference_cut_=std::move(reference_cut);
  if (valid_ && !market_reference::DurableMarketReferenceV1::verify_current(
                    *reference_cut_)) {
    valid_=false;
    invalid_reason_=QuoteDecisionReasonV1::StaleReference;
  }
}

QuoteDecisionV1 QuoteIntentEvaluatorV1::evaluate(
    const NormalizedTopOfBookV1& book,
    std::uint64_t evaluation_time_ns) {
  if (!valid_) return unavailable(invalid_reason_);
  if (locked_) return unavailable(QuoteDecisionReasonV1::Locked);
  const auto fail=[&](QuoteDecisionReasonV1 reason) {
    locked_=true;
    return unavailable(reason);
  };
  if (!book.sequence || book.sequence>config_.max_sequence)
    return fail(QuoteDecisionReasonV1::RangeExceeded);
  if (book.sequence<=seen_.size()) {
    const auto& saved=seen_[static_cast<std::size_t>(book.sequence-1)];
    if (!(book==saved.book))
      return fail(QuoteDecisionReasonV1::Conflict);
    auto decision=saved.decision;
    decision.status=decision.intent
        ? QuoteDecisionStatusV1::ReplayCandidate
        : QuoteDecisionStatusV1::ReplayNoSignal;
    return decision;
  }
  if (reference_cut_ &&
      !market_reference::DurableMarketReferenceV1::verify_current(
          *reference_cut_))
    return fail(QuoteDecisionReasonV1::StaleReference);
  if (book.sequence!=seen_.size()+1)
    return fail(QuoteDecisionReasonV1::Gap);
  if (!(book.source==config_.source) || book.venue!=config_.venue ||
      book.instrument!=config_.instrument)
    return fail(QuoteDecisionReasonV1::SourceMismatch);
  if (!book.trading_day.valid() ||
      book.trading_day.calendar_id!=reference_.calendar.id ||
      book.trading_day.calendar_revision!=reference_.calendar.revision)
    return fail(QuoteDecisionReasonV1::InvalidTradingDay);
  if (book.bid_ticks<=0 || book.ask_ticks<=book.bid_ticks ||
      !book.bid_lots || !book.ask_lots || !book.exchange_time_ns ||
      !book.receive_time_ns || !evaluation_time_ns ||
      book.exchange_time_ns>book.receive_time_ns ||
      book.receive_time_ns>evaluation_time_ns)
    return fail(QuoteDecisionReasonV1::InvalidBook);
  if (evaluation_time_ns-book.receive_time_ns>config_.max_age_ns)
    return fail(QuoteDecisionReasonV1::Stale);
  if (!seen_.empty() &&
      (book.exchange_time_ns<seen_.back().book.exchange_time_ns ||
       book.receive_time_ns<seen_.back().book.receive_time_ns))
    return fail(QuoteDecisionReasonV1::TimeRegression);
  const bool signal=config_.side==contracts::Side::Buy
      ? book.ask_ticks<=config_.threshold_ticks
      : book.bid_ticks>=config_.threshold_ticks;
  QuoteDecisionV1 result{signal ? QuoteDecisionStatusV1::Candidate
                                : QuoteDecisionStatusV1::NoSignal,
                         QuoteDecisionReasonV1::None,{}};
  if (signal) result.intent=contracts::ExecutionIntentV1{
      config_.intent_id_base+book.sequence,config_.source.tenant,
      config_.account,config_.book,config_.venue,config_.instrument,
      config_.side,config_.threshold_ticks,config_.lots,0};
  seen_.push_back({book,evaluation_time_ns,result});
  return result;
}

} // namespace gtrader::strategy_sim
