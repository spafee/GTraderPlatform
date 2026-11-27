#include <gtrader/strategy_sim/quote_intent_v1.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <limits>

int main() {
  using namespace gtrader;
  const strategy_sim::QuoteSourceV1 source{1,20,3,7};
  const strategy_sim::StrategyIntentConfigV1 config{
      source,10,300,7,99,contracts::Side::Buy,105,4,1000,3,10};
  strategy_sim::QuoteIntentEvaluatorV1 evaluator(config);
  assert(evaluator.healthy());
  const strategy_sim::NormalizedTopOfBookV1 first{
      source,1,7,99,100,101,100,104,2,3};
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

  strategy_sim::QuoteIntentEvaluatorV1 recovered(config);
  assert(recovered.evaluate(first,105).intent->intent_id==1001);
  assert(recovered.evaluate(second,106).status==
         strategy_sim::QuoteDecisionStatusV1::NoSignal);
  assert(recovered.evaluate(third,107).intent->intent_id==1003);
  assert(recovered.evaluate(third,108).status==
         strategy_sim::QuoteDecisionStatusV1::ReplayCandidate);
  assert(recovered.healthy());
  strategy_sim::QuoteIntentEvaluatorV1 stale(config);
  assert(stale.evaluate(first,200).status==
         strategy_sim::QuoteDecisionStatusV1::Unavailable);
  assert(stale.evaluate(first,105).status==
         strategy_sim::QuoteDecisionStatusV1::Unavailable);
  auto crossed=first;
  crossed.bid_ticks=104;
  strategy_sim::QuoteIntentEvaluatorV1 malformed(config);
  assert(malformed.evaluate(crossed,105).reason==
         strategy_sim::QuoteDecisionReasonV1::InvalidBook);
  assert(!malformed.healthy());
  strategy_sim::QuoteIntentEvaluatorV1 range(config);
  assert(range.evaluate(fourth,107).reason==
         strategy_sim::QuoteDecisionReasonV1::RangeExceeded);
  strategy_sim::QuoteIntentEvaluatorV1 regressing(config);
  assert(regressing.evaluate(first,105).intent);
  auto backwards=second;
  backwards.exchange_time_ns=99;
  assert(regressing.evaluate(backwards,106).reason==
         strategy_sim::QuoteDecisionReasonV1::TimeRegression);
  auto conflicting=first;
  conflicting.ask_ticks=103;
  strategy_sim::QuoteIntentEvaluatorV1 conflict(config);
  assert(conflict.evaluate(first,105).intent);
  assert(conflict.evaluate(conflicting,105).reason==
         strategy_sim::QuoteDecisionReasonV1::Conflict);
  auto sell_config=config;
  sell_config.side=contracts::Side::Sell;
  sell_config.threshold_ticks=100;
  strategy_sim::QuoteIntentEvaluatorV1 seller(sell_config);
  const auto sell=seller.evaluate(first,105);
  assert(sell.intent && sell.intent->side==contracts::Side::Sell &&
         sell.intent->limit_price_ticks==100);
  auto overflow=config;
  overflow.intent_id_base=std::numeric_limits<std::uint64_t>::max()-2;
  strategy_sim::QuoteIntentEvaluatorV1 invalid(overflow);
  assert(!invalid.healthy() &&
         invalid.evaluate(first,105).reason==
             strategy_sim::QuoteDecisionReasonV1::InvalidConfig);
}
