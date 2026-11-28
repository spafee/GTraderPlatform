#include <gtrader/strategy_sim/durable_quote_decision_v1.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <filesystem>
#include <fstream>
#include <fcntl.h>
#include <string>
#include <unistd.h>

int main() {
  using namespace gtrader;
  namespace fs=std::filesystem;
  const auto dir=fs::temp_directory_path()/
      ("gtrader-decision-journal-"+std::to_string(::getpid()));
  fs::remove_all(dir);
  fs::create_directories(dir);
  const auto reference_path=dir/"reference.grf";
  const auto decision_path=dir/"decisions.gqd";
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
  second.receive_time_ns=103; second.ask_ticks=106;
  {
    strategy_sim::DurableQuoteDecisionV1 journal(decision_path,config,
        reference_path,strategy_sim::DecisionJournalOpenModeV1::CreateNew,cut);
    assert(journal.healthy());
    const auto candidate=journal.evaluate(first,105);
    assert(candidate.status==strategy_sim::QuoteDecisionStatusV1::Candidate);
    assert(candidate.intent && candidate.intent->intent_id==1001);
    assert(journal.evaluate(second,106).status==
           strategy_sim::QuoteDecisionStatusV1::NoSignal);
    const auto receipt=journal.candidate_receipt(0);
    assert(receipt && journal.verifies_candidate(*receipt));
    assert(!journal.candidate_receipt(1));
    assert(receipt->intent.intent_id==1001);
    const auto fingerprint=
        strategy_sim::candidate_receipt_fingerprint(*receipt);
    assert(fingerprint!=0);
    auto changed=*receipt;
    ++changed.inode;
    assert(strategy_sim::candidate_receipt_fingerprint(changed)!=fingerprint);
    changed=*receipt;
    ++changed.intent.limit_price_ticks;
    assert(strategy_sim::candidate_receipt_fingerprint(changed)!=fingerprint);
    assert(journal.evaluate(first,999).status==
           strategy_sim::QuoteDecisionStatusV1::ReplayCandidate);
    assert(journal.size()==2);
  }
  {
    strategy_sim::DurableQuoteDecisionV1 journal(decision_path,config,
        reference_path,
        strategy_sim::DecisionJournalOpenModeV1::RecoverExisting);
    assert(journal.healthy() && journal.size()==2);
    assert(journal.record(0)->quote==first);
    assert(journal.record(0)->evaluation_time_ns==105);
    assert(journal.record(0)->decision.intent->intent_id==1001);
    const auto receipt=journal.candidate_receipt(0);
    assert(receipt && journal.verifies_candidate(*receipt));
    auto wrong=*receipt;
    ++wrong.record_index;
    assert(!journal.verifies_candidate(wrong));
    wrong=*receipt;
    ++wrong.reference_cut.reference.instrument.revision;
    assert(!journal.verifies_candidate(wrong));
    assert(journal.attach_current_cut(*cut));
    assert(journal.evaluate(first,999).status==
           strategy_sim::QuoteDecisionStatusV1::ReplayCandidate);
    assert(journal.size()==2);
  }
  {
    auto changed=config;
    changed.lots=5;
    strategy_sim::DurableQuoteDecisionV1 wrong(decision_path,changed,
        reference_path,
        strategy_sim::DecisionJournalOpenModeV1::RecoverExisting);
    assert(wrong.status()==strategy_sim::DecisionJournalStatusV1::Corrupt);
  }
  auto revised=reference;
  revised.instrument.revision=2;
  assert(catalog.publish(2,revised)==
         market_reference::ReferencePublishStatusV1::Published);
  const auto new_cut=catalog.current();
  assert(new_cut);
  {
    strategy_sim::DurableQuoteDecisionV1 historical(decision_path,config,
        reference_path,
        strategy_sim::DecisionJournalOpenModeV1::RecoverExisting);
    assert(historical.healthy() && historical.record(0));
    assert(!historical.attach_current_cut(*new_cut));
    assert(historical.evaluate(first,999).status==
           strategy_sim::QuoteDecisionStatusV1::ReplayCandidate);
    assert(historical.evaluate(second,107).status==
           strategy_sim::QuoteDecisionStatusV1::ReplayNoSignal);
    auto third=second;
    third.sequence=3;
    assert(historical.evaluate(third,108).reason==
           strategy_sim::QuoteDecisionReasonV1::StaleReference);
  }
  {
    strategy_sim::DurableQuoteDecisionV1 fresh(dir/"new-generation.gqd",
        config,reference_path,
        strategy_sim::DecisionJournalOpenModeV1::CreateNew,new_cut);
    assert(fresh.healthy() && fresh.evaluate(first,105).intent);
  }
  const auto failed_sync_path=dir/"failed-sync.gqd";
  {
    int calls=0;
    strategy_sim::DurableQuoteDecisionV1 failing(failed_sync_path,config,
        reference_path,strategy_sim::DecisionJournalOpenModeV1::CreateNew,
        new_cut,[&](int fd){ return ++calls==2 ? -1 : ::fsync(fd); });
    assert(failing.healthy());
    const auto decision=failing.evaluate(first,105);
    assert(decision.reason==
           strategy_sim::QuoteDecisionReasonV1::JournalUnavailable);
    assert(!failing.healthy());
  }
  {
    strategy_sim::DurableQuoteDecisionV1 recovered(failed_sync_path,config,
        reference_path,
        strategy_sim::DecisionJournalOpenModeV1::RecoverExisting);
    assert(recovered.healthy() && recovered.size()==1);
    assert(recovered.record(0)->decision.intent->intent_id==1001);
  }
  const auto short_path=dir/"short.gqd";
  {
    int calls=0;
    strategy_sim::DurableQuoteDecisionV1 failing(short_path,config,
        reference_path,strategy_sim::DecisionJournalOpenModeV1::CreateNew,
        new_cut,{}, {},[&](int fd,const void* data,std::size_t size){
          if (++calls==2) return ::write(fd,data,1);
          return ::write(fd,data,size);
        });
    assert(failing.healthy());
    assert(failing.evaluate(first,105).reason==
           strategy_sim::QuoteDecisionReasonV1::JournalUnavailable);
  }
  {
    strategy_sim::DurableQuoteDecisionV1 torn(short_path,config,
        reference_path,
        strategy_sim::DecisionJournalOpenModeV1::RecoverExisting);
    assert(torn.status()==strategy_sim::DecisionJournalStatusV1::Corrupt);
  }
  const auto failed_parent_path=dir/"failed-parent.gqd";
  {
    int calls=0;
    strategy_sim::DurableQuoteDecisionV1 failing(failed_parent_path,config,
        reference_path,strategy_sim::DecisionJournalOpenModeV1::CreateNew,
        new_cut,{},[&](const fs::path&){ return ++calls!=2; });
    assert(failing.healthy());
    assert(failing.evaluate(first,105).reason==
           strategy_sim::QuoteDecisionReasonV1::JournalUnavailable);
  }
  {
    strategy_sim::DurableQuoteDecisionV1 recovered(failed_parent_path,config,
        reference_path,
        strategy_sim::DecisionJournalOpenModeV1::RecoverExisting);
    assert(recovered.healthy() && recovered.size()==1);
  }
  const auto locked_path=dir/"locked.gqd";
  {
    strategy_sim::DurableQuoteDecisionV1 locked(locked_path,config,
        reference_path,strategy_sim::DecisionJournalOpenModeV1::CreateNew,
        new_cut);
    assert(locked.evaluate(first,105).intent);
    auto conflict=first;
    conflict.ask_ticks=103;
    assert(locked.evaluate(conflict,105).reason==
           strategy_sim::QuoteDecisionReasonV1::Conflict);
    assert(locked.evaluate(second,106).reason==
           strategy_sim::QuoteDecisionReasonV1::Locked);
    assert(locked.size()==2);
  }
  {
    strategy_sim::DurableQuoteDecisionV1 locked(locked_path,config,
        reference_path,
        strategy_sim::DecisionJournalOpenModeV1::RecoverExisting,new_cut);
    assert(locked.healthy() && locked.size()==2);
    assert(locked.evaluate(second,106).reason==
           strategy_sim::QuoteDecisionReasonV1::Locked);
  }
  const auto gap_path=dir/"gap.gqd";
  {
    strategy_sim::DurableQuoteDecisionV1 gap(gap_path,config,
        reference_path,strategy_sim::DecisionJournalOpenModeV1::CreateNew,
        new_cut);
    auto third=second;
    third.sequence=3;
    assert(gap.evaluate(third,107).reason==
           strategy_sim::QuoteDecisionReasonV1::Gap);
  }
  {
    strategy_sim::DurableQuoteDecisionV1 gap(gap_path,config,
        reference_path,
        strategy_sim::DecisionJournalOpenModeV1::RecoverExisting,new_cut);
    assert(gap.healthy() && gap.record(0)->decision.reason==
           strategy_sim::QuoteDecisionReasonV1::Gap);
    assert(gap.evaluate(first,105).reason==
           strategy_sim::QuoteDecisionReasonV1::Locked);
  }
  const auto replacement=dir/"replacement.gqd";
  fs::copy_file(decision_path,replacement);
  fs::rename(replacement,decision_path);
  {
    strategy_sim::DurableQuoteDecisionV1 replaced(decision_path,config,
        reference_path,
        strategy_sim::DecisionJournalOpenModeV1::RecoverExisting);
    assert(replaced.status()==strategy_sim::DecisionJournalStatusV1::Corrupt);
  }
  const auto tamper_path=dir/"tamper.gqd";
  {
    strategy_sim::DurableQuoteDecisionV1 journal(tamper_path,config,
        reference_path,strategy_sim::DecisionJournalOpenModeV1::CreateNew,
        new_cut);
    assert(journal.evaluate(first,105).intent);
    strategy_sim::DurableQuoteDecisionV1 competing(tamper_path,config,
        reference_path,
        strategy_sim::DecisionJournalOpenModeV1::RecoverExisting);
    assert(competing.status()==
           strategy_sim::DecisionJournalStatusV1::WriterBusy);
    {
      std::fstream file(tamper_path,
                        std::ios::in|std::ios::out|std::ios::binary);
      char original{};
      file.seekg(400);
      file.get(original);
      assert(file);
      file.seekp(400);
      file.put(static_cast<char>(original^1));
    }
    assert(!journal.record(0));
    assert(!journal.candidate_receipt(0));
    assert(journal.evaluate(first,105).reason==
           strategy_sim::QuoteDecisionReasonV1::JournalUnavailable);
    assert(journal.status()==strategy_sim::DecisionJournalStatusV1::Corrupt);
  }
  const auto torn_header=dir/"torn-header.gqd";
  {
    std::ofstream file(torn_header,std::ios::binary);
    file.put('G');
  }
  {
    strategy_sim::DurableQuoteDecisionV1 torn(torn_header,config,
        reference_path,
        strategy_sim::DecisionJournalOpenModeV1::RecoverExisting);
    assert(torn.status()==strategy_sim::DecisionJournalStatusV1::Corrupt);
  }
  const auto changed_reference=dir/"changed-reference.grf";
  fs::copy_file(reference_path,changed_reference);
  fs::rename(changed_reference,reference_path);
  {
    strategy_sim::DurableQuoteDecisionV1 invalid(locked_path,config,
        reference_path,
        strategy_sim::DecisionJournalOpenModeV1::RecoverExisting);
    assert(invalid.status()==strategy_sim::DecisionJournalStatusV1::Corrupt);
  }
  fs::remove_all(dir);
}
