#include <algorithm>
#include <gtrader/strategy_sim/in_memory_quote_evaluator_v1.hpp>

#include <limits>
#include <new>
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
QuoteDecisionV1 decision_for_signal(const StrategyIntentConfigV1& config,
                                   std::uint64_t sequence,bool signal) noexcept {
  if (!signal)
    return {QuoteDecisionStatusV1::NoSignal,QuoteDecisionReasonV1::None,{}};
  return {QuoteDecisionStatusV1::Candidate,QuoteDecisionReasonV1::None,
      contracts::ExecutionIntentV1{config.intent_id_base+sequence,
          config.source.tenant,config.account,config.book,config.venue,
          config.instrument,config.side,config.threshold_ticks,config.lots,0}};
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
  return decision_for_signal(config,quote.sequence,plugin_signal);
}

InMemoryQuoteEvaluatorV1::InMemoryQuoteEvaluatorV1(
    StrategyIntentConfigV1 config,contracts::MarketReferenceV1 reference)
    :config_(std::move(config)),reference_(std::move(reference)) {
  invalid_reason_=!valid_config(config_)
      ? QuoteDecisionReasonV1::InvalidConfig
      : !matches_reference(config_,reference_)
          ? QuoteDecisionReasonV1::InvalidReference
          : QuoteDecisionReasonV1::None;
  valid_=invalid_reason_==QuoteDecisionReasonV1::None;
}

bool InMemoryQuoteEvaluatorV1::preallocate_history(std::optional<std::size_t> budget,
                                                    std::size_t prefault) noexcept {
  const auto limit=budget ? *budget : config_.max_sequence;
  if (!healthy() || !seen_.empty() || !limit || limit>config_.max_sequence ||
      limit>seen_.max_size()) {
    locked_=true;
    return false;
  }
  try {
    seen_.reserve(static_cast<std::size_t>(limit));
    seen_.resize(std::min(prefault,static_cast<std::size_t>(limit)));
    seen_.clear();
  } catch (const std::bad_alloc&) {
    locked_=true;
    return false;
  }
  history_limit_=static_cast<std::size_t>(limit);
  return true;
}

QuoteDecisionV1 InMemoryQuoteEvaluatorV1::evaluate(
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
  // Evaluation time controls initial freshness only. An exact duplicate
  // has the same built-in decision at any later evaluation time.
  const auto decide=[&] {
    const bool signal=config_.side==contracts::Side::Buy
        ? book.ask_ticks<=config_.threshold_ticks
        : book.bid_ticks>=config_.threshold_ticks;
    return decision_for_signal(config_,book.sequence,signal);
  };
  if (book.sequence<=seen_.size()) {
    const auto& saved=seen_[static_cast<std::size_t>(book.sequence-1)];
    const NormalizedTopOfBookV1 original{
        config_.source,book.sequence,config_.venue,config_.instrument,
        saved.exchange_time_ns,saved.receive_time_ns,
        {reference_.calendar.id,reference_.calendar.revision,saved.yyyymmdd},
        saved.bid_ticks,saved.ask_ticks,saved.bid_lots,saved.ask_lots};
    if (!(book==original))
      return fail(QuoteDecisionReasonV1::Conflict);
    auto decision=decide();
    decision.status=decision.intent
        ? QuoteDecisionStatusV1::ReplayCandidate
        : QuoteDecisionStatusV1::ReplayNoSignal;
    return decision;
  }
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
      (book.exchange_time_ns<seen_.back().exchange_time_ns ||
       book.receive_time_ns<seen_.back().receive_time_ns))
    return fail(QuoteDecisionReasonV1::TimeRegression);
  const auto result=decide();
  // Copying an evaluator can shrink vector capacity. Preserve the fixed
  // memory contract even for such copies instead of growing on demand.
  if (history_limit_ && (seen_.size()>=history_limit_ || seen_.size()==seen_.capacity()))
    return fail(QuoteDecisionReasonV1::RangeExceeded);
  seen_.push_back({book.exchange_time_ns,book.receive_time_ns,book.bid_ticks,book.ask_ticks,
                   book.bid_lots,book.ask_lots,book.trading_day.yyyymmdd});
  return result;
}

} // namespace gtrader::strategy_sim
