#include <gtrader/strategy_sim/quote_intent_v1.hpp>
#include <gtrader/market_reference/durable_market_reference_v1.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <limits>
#include <filesystem>
#include <fstream>
#include <type_traits>
#include <unistd.h>

int main() {
  using namespace gtrader;
  const strategy_sim::QuoteSourceV1 source{1,20,3,7};
  const strategy_sim::StrategyIntentConfigV1 config{
      source,10,300,7,99,contracts::Side::Buy,105,4,1000,3,10};
  const contracts::MarketReferenceV1 reference{
      {1,1,"USD",2},{2,1,"America/New_York"},
      {1,10,300,1},{7,99,1,1,2,{1,2},{1,0},{100,0}}};
  strategy_sim::QuoteIntentEvaluatorV1 evaluator(config,reference);
  assert(evaluator.healthy());
  const strategy_sim::NormalizedTopOfBookV1 first{
      source,1,7,99,100,101,{2,1,20241128},100,104,2,3};
  const auto candidate=evaluator.evaluate(first,105);
  assert(candidate.status==strategy_sim::QuoteDecisionStatusV1::Candidate);
  assert(candidate.intent && candidate.intent->intent_id==1001 &&
         candidate.intent->limit_price_ticks==105 &&
         candidate.intent->open_quantity_lots==4 &&
         candidate.intent->risk_admission_token==0);
  const auto duplicate=evaluator.evaluate(first,105);
  assert(duplicate.status==strategy_sim::QuoteDecisionStatusV1::ReplayCandidate &&
         duplicate.intent && duplicate.intent->intent_id==1001);
  auto second=first;
  second.sequence=2; second.exchange_time_ns=102;
  second.receive_time_ns=103; second.ask_ticks=106;
  assert(evaluator.evaluate(second,106).status==
         strategy_sim::QuoteDecisionStatusV1::NoSignal);
  assert(evaluator.evaluate(second,106).status==
         strategy_sim::QuoteDecisionStatusV1::ReplayNoSignal);
  auto fourth=second;
  fourth.sequence=4;
  assert(evaluator.evaluate(fourth,107).status==
         strategy_sim::QuoteDecisionStatusV1::Unavailable);
  auto third=second;
  third.sequence=3; third.exchange_time_ns=104;
  third.receive_time_ns=105; third.ask_ticks=105;
  assert(evaluator.evaluate(third,107).status==
         strategy_sim::QuoteDecisionStatusV1::Unavailable);

  strategy_sim::QuoteIntentEvaluatorV1 recovered(config,reference);
  assert(recovered.evaluate(first,105).intent->intent_id==1001);
  assert(recovered.evaluate(second,106).status==
         strategy_sim::QuoteDecisionStatusV1::NoSignal);
  assert(recovered.evaluate(third,107).intent->intent_id==1003);
  assert(recovered.evaluate(third,108).status==
         strategy_sim::QuoteDecisionStatusV1::ReplayCandidate);
  assert(recovered.healthy());
  strategy_sim::QuoteIntentEvaluatorV1 stale(config,reference);
  assert(stale.evaluate(first,200).status==
         strategy_sim::QuoteDecisionStatusV1::Unavailable);
  assert(stale.evaluate(first,105).status==
         strategy_sim::QuoteDecisionStatusV1::Unavailable);
  auto crossed=first;
  crossed.bid_ticks=104;
  strategy_sim::QuoteIntentEvaluatorV1 malformed(config,reference);
  assert(malformed.evaluate(crossed,105).reason==
         strategy_sim::QuoteDecisionReasonV1::InvalidBook);
  assert(!malformed.healthy());
  strategy_sim::QuoteIntentEvaluatorV1 range(config,reference);
  assert(range.evaluate(fourth,107).reason==
         strategy_sim::QuoteDecisionReasonV1::RangeExceeded);
  strategy_sim::QuoteIntentEvaluatorV1 regressing(config,reference);
  assert(regressing.evaluate(first,105).intent);
  auto backwards=second;
  backwards.exchange_time_ns=99;
  assert(regressing.evaluate(backwards,106).reason==
         strategy_sim::QuoteDecisionReasonV1::TimeRegression);
  auto conflicting=first;
  conflicting.ask_ticks=103;
  strategy_sim::QuoteIntentEvaluatorV1 conflict(config,reference);
  assert(conflict.evaluate(first,105).intent);
  assert(conflict.evaluate(conflicting,105).reason==
         strategy_sim::QuoteDecisionReasonV1::Conflict);
  auto sell_config=config;
  sell_config.side=contracts::Side::Sell;
  sell_config.threshold_ticks=100;
  strategy_sim::QuoteIntentEvaluatorV1 seller(sell_config,reference);
  const auto sell=seller.evaluate(first,105);
  assert(sell.intent && sell.intent->side==contracts::Side::Sell &&
         sell.intent->limit_price_ticks==100);
  auto overflow=config;
  overflow.intent_id_base=std::numeric_limits<std::uint64_t>::max()-2;
  strategy_sim::QuoteIntentEvaluatorV1 invalid(overflow,reference);
  assert(!invalid.healthy() &&
         invalid.evaluate(first,105).reason==
             strategy_sim::QuoteDecisionReasonV1::InvalidConfig);
  auto wrong_reference=reference;
  wrong_reference.book.book_id=301;
  strategy_sim::QuoteIntentEvaluatorV1 wrong_scope(config,wrong_reference);
  assert(!wrong_scope.healthy() &&
         wrong_scope.evaluate(first,105).reason==
             strategy_sim::QuoteDecisionReasonV1::InvalidReference);
  auto no_day=first;
  no_day.trading_day.yyyymmdd=19000229;
  strategy_sim::QuoteIntentEvaluatorV1 bad_day(config,reference);
  assert(bad_day.evaluate(no_day,105).reason==
         strategy_sim::QuoteDecisionReasonV1::InvalidTradingDay);
  assert(!bad_day.healthy());
  auto wrong_day=first;
  wrong_day.trading_day.calendar_revision=2;
  strategy_sim::QuoteIntentEvaluatorV1 mismatched_day(config,reference);
  assert(mismatched_day.evaluate(wrong_day,105).reason==
         strategy_sim::QuoteDecisionReasonV1::InvalidTradingDay);
  strategy_sim::QuoteIntentEvaluatorV1 day_conflict(config,reference);
  assert(day_conflict.evaluate(first,105).intent);
  assert(day_conflict.evaluate(wrong_day,105).reason==
         strategy_sim::QuoteDecisionReasonV1::Conflict);

  namespace fs=std::filesystem;
  const auto dir=fs::temp_directory_path()/
      ("gtrader-strategy-reference-cut-"+std::to_string(::getpid()));
  fs::remove_all(dir);
  fs::create_directories(dir);
  const auto path=dir/"market.grf1";
  market_reference::DurableMarketReferenceV1 journal(path);
  assert(journal.healthy());
  assert(journal.publish(1,reference)==
         market_reference::ReferencePublishStatusV1::Published);
  const auto first_cut=*journal.current();
  strategy_sim::QuoteIntentEvaluatorV1 pinned(config,first_cut);
  assert(pinned.evaluate(first,105).intent);
  auto updated_reference=reference;
  updated_reference.instrument.revision=2;
  assert(journal.publish(2,updated_reference)==
         market_reference::ReferencePublishStatusV1::Published);
  const auto stale_decision=pinned.evaluate(second,106);
  assert(stale_decision.status==strategy_sim::QuoteDecisionStatusV1::Unavailable &&
         stale_decision.reason==strategy_sim::QuoteDecisionReasonV1::StaleReference &&
         !stale_decision.intent);
  const auto inspection_only=
      market_reference::DurableMarketReferenceV1::recover_current(path);
  assert(inspection_only);
  static_assert(!std::is_constructible_v<
      strategy_sim::QuoteIntentEvaluatorV1,
      strategy_sim::StrategyIntentConfigV1,
      market_reference::MarketReferenceCutV1>);
  strategy_sim::QuoteIntentEvaluatorV1 updated(config,*journal.current());
  assert(updated.evaluate(first,105).intent);
  assert(updated.evaluate(second,106).status==
         strategy_sim::QuoteDecisionStatusV1::NoSignal);
  assert(market_reference::DurableMarketReferenceV1::verify_historical(
      first_cut));
  strategy_sim::QuoteIntentEvaluatorV1 replaced(config,*journal.current());
  const auto replacement=dir/"replacement.grf1";
  fs::copy_file(path,replacement);
  fs::rename(replacement,path);
  const auto replaced_decision=replaced.evaluate(first,105);
  assert(replaced_decision.reason==
             strategy_sim::QuoteDecisionReasonV1::StaleReference &&
         !replaced_decision.intent);
  const auto corrupt_path=dir/"corrupt.grf1";
  market_reference::DurableMarketReferenceV1 corrupt_journal(corrupt_path);
  assert(corrupt_journal.publish(1,reference)==
         market_reference::ReferencePublishStatusV1::Published);
  strategy_sim::QuoteIntentEvaluatorV1 corrupted(config,
      *corrupt_journal.current());
  {
    std::fstream file(corrupt_path,
                      std::ios::in|std::ios::out|std::ios::binary);
    file.seekp(24);
    file.put('X');
  }
  const auto corrupt_decision=corrupted.evaluate(first,105);
  assert(corrupt_decision.reason==
             strategy_sim::QuoteDecisionReasonV1::StaleReference &&
         !corrupt_decision.intent);
  fs::remove_all(dir);
}
