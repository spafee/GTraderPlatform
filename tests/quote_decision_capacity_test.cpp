#include <gtrader/strategy_sim/durable_quote_decision_v1.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <filesystem>
#include <string>
#include <unistd.h>

int main() {
  using namespace gtrader;
  namespace fs=std::filesystem;
  const auto dir=fs::temp_directory_path()/
      ("gtrader-decision-capacity-"+std::to_string(::getpid()));
  fs::remove_all(dir);
  fs::create_directories(dir);
  const auto reference_path=dir/"reference.grf";
  const strategy_sim::QuoteSourceV1 source{1,20,3,7};
  const strategy_sim::StrategyIntentConfigV1 config{
      source,10,300,7,99,contracts::Side::Buy,105,4,1000,10,10};
  const contracts::MarketReferenceV1 reference{
      {1,1,"USD",2},{2,1,"America/New_York"},
      {1,10,300,1},{7,99,1,1,2,{1,2},{1,0},{100,0}}};
  market_reference::DurableMarketReferenceV1 catalog(reference_path);
  assert(catalog.publish(1,reference)==
         market_reference::ReferencePublishStatusV1::Published);
  const auto cut=catalog.current();
  assert(cut);
  const strategy_sim::NormalizedTopOfBookV1 first{
      source,1,7,99,100,101,{2,1,20241128},100,104,2,3};
  auto second=first;
  second.sequence=2; second.exchange_time_ns=102;
  second.receive_time_ns=103;
  const auto decision_path=dir/"decisions.gqd";
  strategy_sim::DurableQuoteDecisionV1 journal(decision_path,config,
      reference_path,strategy_sim::DecisionJournalOpenModeV1::CreateNew,cut);
  assert(journal.healthy());
  assert(journal.evaluate(first,105).intent);
  const auto prefix_bytes=fs::file_size(decision_path);
  assert(prefix_bytes && !journal.trusted_candidate_receipt(0,prefix_bytes-1));
  assert(journal.trusted_candidate_receipt(0,prefix_bytes));
  const auto proof=journal.trusted_candidate_receipt(0);
  assert(proof);
  assert(journal.evaluate(second,106).reason==
         strategy_sim::QuoteDecisionReasonV1::JournalUnavailable);
  assert(journal.status()==strategy_sim::DecisionJournalStatusV1::Capacity);
  const auto verified=strategy_sim::DurableQuoteDecisionV1::read_candidate_prefix(
      decision_path,config,reference_path,*proof);
  assert(verified && verified->record_index==1 && verified->intent.intent_id==1001);
  fs::remove_all(dir);
}
