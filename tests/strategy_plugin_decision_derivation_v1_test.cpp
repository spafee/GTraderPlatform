#include <gtrader/strategy_sim/quote_intent_v1.hpp>

#include <cassert>

using namespace gtrader::strategy_sim;
namespace contracts=gtrader::contracts;

int main() {
  constexpr QuoteSourceV1 source{1,20,3,7};
  constexpr StrategyIntentConfigV1 config{source,10,300,7,99,
      contracts::Side::Buy,103,2,994,100,10};
  constexpr NormalizedTopOfBookV1 quote{source,9,7,99,100,101,
      {2,1,20241128},100,104,2,3};
  const QuoteDecisionV1 baseline{QuoteDecisionStatusV1::NoSignal,
      QuoteDecisionReasonV1::None,{}};
  const auto promoted=derive_promoted_quote_decision_v1(config,quote,baseline,true);
  assert(promoted.status==QuoteDecisionStatusV1::Candidate &&
      promoted.intent && promoted.intent->intent_id==1003 &&
      promoted.intent->limit_price_ticks==103 &&
      promoted.intent->open_quantity_lots==2);
  const auto veto=derive_promoted_quote_decision_v1(config,quote,baseline,false);
  assert(veto.status==QuoteDecisionStatusV1::NoSignal && !veto.intent);
  const QuoteDecisionV1 builtin_candidate{QuoteDecisionStatusV1::Candidate,
      QuoteDecisionReasonV1::None,*promoted.intent};
  const auto candidate_veto=derive_promoted_quote_decision_v1(
      config,quote,builtin_candidate,false);
  assert(candidate_veto.status==QuoteDecisionStatusV1::NoSignal &&
      !candidate_veto.intent);
  const QuoteDecisionV1 inconsistent{QuoteDecisionStatusV1::Candidate,
      QuoteDecisionReasonV1::None,{}};
  assert(derive_promoted_quote_decision_v1(config,quote,inconsistent,true).status==
      QuoteDecisionStatusV1::Unavailable);
  const QuoteDecisionV1 invalid{QuoteDecisionStatusV1::Unavailable,
      QuoteDecisionReasonV1::InvalidBook,{}};
  const auto rejected=derive_promoted_quote_decision_v1(config,quote,invalid,true);
  assert(rejected.status==QuoteDecisionStatusV1::Unavailable && !rejected.intent);
  auto wrong=quote;
  ++wrong.source.epoch;
  assert(derive_promoted_quote_decision_v1(config,wrong,baseline,true).status==
      QuoteDecisionStatusV1::Unavailable);
}
