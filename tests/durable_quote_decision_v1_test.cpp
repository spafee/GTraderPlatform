#include <gtrader/strategy_sim/durable_quote_decision_v1.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <fcntl.h>
#include <semaphore>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <type_traits>
#include <unistd.h>

#include "observed_pread.hpp"

namespace {
using namespace gtrader;
using strategy_sim::DurableCandidateReceiptV1;
using strategy_sim::DurableQuoteDecisionV1;
using strategy_sim::RecoveredQuoteHistoryProofV1;
using strategy_sim::TrustedDurableCandidateReceiptV1;
namespace fs=std::filesystem;

static_assert(!std::is_default_constructible_v<TrustedDurableCandidateReceiptV1>);
static_assert(!std::is_constructible_v<TrustedDurableCandidateReceiptV1,
                                       DurableCandidateReceiptV1>);
static_assert(!std::is_default_constructible_v<RecoveredQuoteHistoryProofV1>);
static_assert(!std::is_default_constructible_v<
    strategy_sim::TrustedDurableQuoteRecordReceiptV1>);
static_assert(!std::is_convertible_v<RecoveredQuoteHistoryProofV1,
                                     TrustedDurableCandidateReceiptV1>);

void read_while_writer_appends(
    const fs::path& path,const strategy_sim::StrategyIntentConfigV1& config,
    const market_reference::TrustedMarketReferenceCutV1& cut,
    const strategy_sim::NormalizedTopOfBookV1& first,
    strategy_sim::NormalizedTopOfBookV1 second) {
  using namespace std::chrono_literals;
  second.ask_ticks=first.ask_ticks;
  const auto& reference_path=cut.evidence().path;
  std::optional<TrustedDurableCandidateReceiptV1> initial;
  {
    DurableQuoteDecisionV1 writer(path,config,reference_path,
        strategy_sim::DecisionJournalOpenModeV1::CreateNew,cut);
    assert(writer.evaluate(first,105).intent);
    initial=writer.trusted_candidate_receipt(0);
    assert(initial && DurableQuoteDecisionV1::read_candidate_prefix(
        path,config,reference_path,*initial));
  }
  const auto prefix_size=fs::file_size(path);
  {
    std::binary_semaphore partial_written(0),finish_write(0);
    DurableQuoteDecisionV1 writer(path,config,reference_path,
        strategy_sim::DecisionJournalOpenModeV1::RecoverExisting,cut,{}, {},
        [&](int fd,const void* data,std::size_t size) -> ssize_t {
          const auto first_bytes=size/2;
          const auto count=::write(fd,data,first_bytes);
          if (count!=static_cast<ssize_t>(first_bytes)) return count;
          partial_written.release();
          assert(finish_write.try_acquire_for(5s));
          const auto rest=::write(fd,static_cast<const char*>(data)+first_bytes,
                                  size-first_bytes);
          return rest<0 ? rest : count+rest;
        });
    assert(writer.healthy());
    DurableQuoteDecisionV1 competing(path,config,reference_path,
        strategy_sim::DecisionJournalOpenModeV1::RecoverExisting);
    assert(competing.status()==strategy_sim::DecisionJournalStatusV1::WriterBusy);

    std::thread append([&] { assert(writer.evaluate(second,106).intent); });
    assert(partial_written.try_acquire_for(5s));
    const auto partial_size=fs::file_size(path);
    assert(partial_size>prefix_size);
    const auto observed=DurableQuoteDecisionV1::read_candidate_prefix(
        path,config,reference_path,*initial);
    assert(observed && observed->record_index==1 &&
           observed->intent.intent_id==1001 && fs::file_size(path)==partial_size);
    finish_write.release();
    append.join();
    assert(fs::file_size(path)>partial_size && writer.candidate_receipt(1) &&
           !writer.trusted_candidate_receipt(1));
  }
  DurableQuoteDecisionV1 writer(path,config,reference_path,
      strategy_sim::DecisionJournalOpenModeV1::RecoverExisting,cut);
  auto third=second;
  ++third.sequence;
  ++third.exchange_time_ns;
  ++third.receive_time_ns;
  assert(writer.evaluate(third,107).intent);
  const auto next=writer.trusted_candidate_receipt(2);
  assert(next);
  const auto appended=DurableQuoteDecisionV1::read_candidate_prefix(
      path,config,reference_path,*next);
  assert(appended && appended->record_index==3 &&
         appended->intent.intent_id==1003);
  assert(next->matches_source(path,config,cut.evidence()));
  const auto child=::fork();
  assert(child>=0);
  if (!child) {
    if (next->matches_source(path,config,cut.evidence())) ::_exit(1);
    ::_exit(DurableQuoteDecisionV1::read_candidate_prefix(
        path,config,reference_path,*next) ? 2 : 0);
  }
  int child_status{};
  assert(::waitpid(child,&child_status,0)==child && WIFEXITED(child_status) &&
         WEXITSTATUS(child_status)==0);
  auto wrong_config=config;
  ++wrong_config.lots;
  const auto alias=path.parent_path()/"alias.gqd";
  fs::create_hard_link(path,alias);
  auto wrong_reference=cut.evidence();
  ++wrong_reference.publication_sequence;
  assert(!next->matches_source(alias,config,cut.evidence()) &&
         !next->matches_source(path,wrong_config,cut.evidence()) &&
         !next->matches_source(path,config,wrong_reference));
  assert(!DurableQuoteDecisionV1::read_candidate_prefix(
      alias,config,reference_path,*next));
  assert(!DurableQuoteDecisionV1::read_candidate_prefix(
      path,wrong_config,reference_path,*next));
  assert(!DurableQuoteDecisionV1::read_candidate_prefix(
      path,config,reference_path.string()+".other",*next));

  const auto cut_size=fs::file_size(path);
  const auto earlier_record=static_cast<off_t>(prefix_size/2+19);
  const int fd=::open(path.c_str(),O_RDWR|O_CLOEXEC);
  assert(fd>=0);
  std::uint8_t byte{};
  assert(::pread(fd,&byte,1,earlier_record)==1);
  const auto changed=static_cast<std::uint8_t>(byte^1);
  assert(::pwrite(fd,&changed,1,earlier_record)==1);
  assert(!DurableQuoteDecisionV1::read_candidate_prefix(
      path,config,reference_path,*next));
  assert(::pwrite(fd,&byte,1,earlier_record)==1);
  assert(::ftruncate(fd,static_cast<off_t>(cut_size-1))==0 && ::close(fd)==0);
  assert(!DurableQuoteDecisionV1::read_candidate_prefix(
      path,config,reference_path,*next));
  assert(DurableQuoteDecisionV1::read_candidate_prefix(
      path,config,reference_path,*initial));
  const auto replacement=path.parent_path()/"copied-candidates.gqd";
  assert(fs::copy_file(path,replacement));
  fs::rename(replacement,path);
  assert(!DurableQuoteDecisionV1::read_candidate_prefix(
      path,config,reference_path,*initial));
}

void read_recovered_history_while_writer_appends(
    const fs::path& path,const strategy_sim::StrategyIntentConfigV1& config,
    const market_reference::TrustedMarketReferenceCutV1& cut,
    const strategy_sim::NormalizedTopOfBookV1& first,
    const strategy_sim::NormalizedTopOfBookV1& second) {
  using strategy_sim::DecisionJournalOpenModeV1;
  using strategy_sim::DecisionJournalStatusV1;
  const auto& reference=cut.evidence();
  {
    DurableQuoteDecisionV1 writer(path,config,reference.path,
        DecisionJournalOpenModeV1::CreateNew,cut);
    assert(writer.evaluate(first,105).intent);
    assert(writer.evaluate(second,106).status==
           strategy_sim::QuoteDecisionStatusV1::NoSignal);
    assert(!writer.recovered_history_proof(fs::file_size(path)));
  }
  const auto prefix_size=fs::file_size(path);
  {
    DurableQuoteDecisionV1 injected(path,config,reference.path,
        DecisionJournalOpenModeV1::RecoverExisting,cut,
        [](int fd) { return ::fsync(fd); });
    assert(injected.healthy() && !injected.recovered_history_proof(prefix_size));
  }

  DurableQuoteDecisionV1 writer(path,config,reference.path,
      DecisionJournalOpenModeV1::RecoverExisting,cut);
  assert(writer.healthy() && !writer.recovered_history_proof(prefix_size-1));
  const auto proof=writer.recovered_history_proof(prefix_size);
  assert(proof && proof->prefix_size()==prefix_size);
  assert(!writer.trusted_candidate_receipt(0));
  const auto receipt=writer.candidate_receipt(0);
  assert(receipt);
  DurableQuoteDecisionV1 competing(path,config,reference.path,
      DecisionJournalOpenModeV1::RecoverExisting);
  assert(competing.status()==DecisionJournalStatusV1::WriterBusy);
  const auto read_history=[&] {
    return DurableQuoteDecisionV1::read_recovered_history_prefix(
        path,config,reference,*proof);
  };
  const auto initial=read_history();
  assert(initial && initial->record_count()==2 &&
         !initial->candidate(1) && !initial->candidate(2));
  const auto first_record=initial->decision(0);
  const auto second_record=initial->decision(1);
  assert(first_record && first_record->record_index==1 &&
         first_record->record.decision.status==
             strategy_sim::QuoteDecisionStatusV1::Candidate &&
         second_record && second_record->record_index==2 &&
         second_record->record.decision.status==
             strategy_sim::QuoteDecisionStatusV1::NoSignal &&
         second_record->frame_crc && !initial->decision(2));
  const auto candidate=initial->candidate(0);
  assert(candidate && candidate->record_index==1 &&
         candidate->intent.intent_id==1001 &&
         candidate->frame_crc==receipt->frame_crc &&
         candidate->receipt_fingerprint==
             strategy_sim::candidate_receipt_fingerprint(*receipt) &&
         initial->source().path==path &&
         initial->source().device==receipt->device &&
         initial->source().inode==receipt->inode);

  auto third=second;
  ++third.sequence;
  ++third.exchange_time_ns;
  ++third.receive_time_ns;
  third.ask_ticks=first.ask_ticks;
  assert(writer.evaluate(third,107).intent && writer.trusted_candidate_receipt(2));
  const auto appended_size=fs::file_size(path);
  const auto prior=read_history();
  assert(prior && prior->record_count()==2 && !prior->candidate(2) &&
         !prior->decision(2) &&
         fs::file_size(path)==appended_size && appended_size>prefix_size);
  const auto issued_after_append=writer.recovered_history_proof(prefix_size);
  assert(issued_after_append && issued_after_append->prefix_size()==prefix_size);

  auto wrong_config=config;
  ++wrong_config.lots;
  auto wrong_reference=reference;
  ++wrong_reference.publication_sequence;
  assert(!DurableQuoteDecisionV1::read_recovered_history_prefix(
      path,wrong_config,reference,*proof));
  assert(!DurableQuoteDecisionV1::read_recovered_history_prefix(
      path,config,wrong_reference,*proof));
  const auto alias=path.string()+".alias";
  fs::create_hard_link(path,alias);
  assert(!DurableQuoteDecisionV1::read_recovered_history_prefix(
      alias,config,reference,*proof));
  const auto child=::fork();
  assert(child>=0);
  if (!child) {
    ::_exit(read_history() || writer.recovered_history_proof(prefix_size) ? 1 : 0);
  }
  int child_status{};
  assert(::waitpid(child,&child_status,0)==child && WIFEXITED(child_status) &&
         WEXITSTATUS(child_status)==0);

  const auto saved_reference=reference.path.string()+".history-original";
  fs::rename(reference.path,saved_reference);
  assert(fs::copy_file(saved_reference,reference.path));
  assert(!read_history());
  fs::rename(saved_reference,reference.path);
  assert(read_history());

  const auto replacement=path.string()+".copy";
  assert(fs::copy_file(path,replacement));
  const int fd=::open(path.c_str(),O_RDWR|O_CLOEXEC);
  assert(fd>=0);
  const auto offset=static_cast<off_t>(prefix_size/2);
  std::uint8_t byte{};
  assert(::pread(fd,&byte,1,offset)==1);
  const auto changed=static_cast<std::uint8_t>(byte^1);
  assert(::pwrite(fd,&changed,1,offset)==1 && !read_history());
  assert(!writer.recovered_history_proof(prefix_size));
  assert(::pwrite(fd,&byte,1,offset)==1);
  assert(::ftruncate(fd,static_cast<off_t>(appended_size-1))==0 && read_history());
  assert(::ftruncate(fd,static_cast<off_t>(prefix_size-1))==0 && !read_history());
  assert(!writer.recovered_history_proof(prefix_size));
  assert(::close(fd)==0);
  fs::rename(replacement,path);
  assert(!read_history() && !writer.recovered_history_proof(prefix_size));
}
}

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
  read_while_writer_appends(dir/"concurrent.gqd",config,*cut,first,second);
  read_recovered_history_while_writer_appends(
      dir/"recovered-history.gqd",config,*cut,first,second);
  std::optional<TrustedDurableCandidateReceiptV1> historical_proof;
  std::optional<strategy_sim::TrustedDurableQuoteRecordReceiptV1>
      expired_raw_proof;
  {
    strategy_sim::DurableQuoteDecisionV1 journal(decision_path,config,
        reference_path,strategy_sim::DecisionJournalOpenModeV1::CreateNew,cut);
    assert(journal.healthy());
    const auto candidate=journal.evaluate(first,105);
    assert(candidate.status==strategy_sim::QuoteDecisionStatusV1::Candidate);
    assert(candidate.intent && candidate.intent->intent_id==1001);
    assert(journal.evaluate(second,106).status==
           strategy_sim::QuoteDecisionStatusV1::NoSignal);
    const auto raw_candidate=journal.trusted_quote_record_receipt(0);
    const auto raw_no_signal=journal.trusted_quote_record_receipt(1);
    assert(raw_candidate && raw_no_signal &&
           raw_candidate->prefix_size()<raw_no_signal->prefix_size());
    const auto read_raw=[&](const auto& proof) {
      return DurableQuoteDecisionV1::read_quote_record_prefix(
          decision_path,config,reference_path,proof);
    };
    const auto verified_candidate=read_raw(*raw_candidate);
    const auto verified_no_signal=read_raw(*raw_no_signal);
    assert(verified_candidate && verified_candidate->record_index==1 &&
           verified_candidate->record.decision.status==
               strategy_sim::QuoteDecisionStatusV1::Candidate);
    assert(verified_no_signal && verified_no_signal->record_index==2 &&
           verified_no_signal->record.decision.status==
               strategy_sim::QuoteDecisionStatusV1::NoSignal);
    expired_raw_proof=raw_no_signal;
    auto wrong_config=config;
    ++wrong_config.lots;
    assert(!DurableQuoteDecisionV1::read_quote_record_prefix(
        decision_path,wrong_config,reference_path,*raw_no_signal));
    const auto child=::fork();
    assert(child>=0);
    if (!child)
      ::_exit(read_raw(*raw_no_signal) ? 1 : 0);
    int child_status{};
    assert(::waitpid(child,&child_status,0)==child && WIFEXITED(child_status) &&
           WEXITSTATUS(child_status)==0);
    const auto receipt=journal.candidate_receipt(0);
    assert(receipt && journal.verifies_candidate(*receipt));
    struct stat reference_file{};
    const auto fd=::open(decision_path.c_str(),O_RDWR|O_CLOEXEC);
    assert(fd>=0 && ::stat(reference_path.c_str(),&reference_file)==0);
    ObservedRead retouch{reference_file.st_dev,reference_file.st_ino,fd};
    struct stat decision_file{};
    assert(::fstat(fd,&decision_file)==0 && decision_file.st_size>0);
    ObservedRead final_scan{decision_file.st_dev,decision_file.st_ino};
    retouch.next=&final_scan;
    observed_read=&retouch;
    const auto stale=journal.candidate_receipt(0);
    observed_read=nullptr;
    assert(retouch.fired && !stale);
    assert(final_scan.bytes==static_cast<std::size_t>(decision_file.st_size));
    assert(::close(fd)==0 && journal.verifies_candidate(*receipt));
    historical_proof=journal.trusted_candidate_receipt(0);
    assert(historical_proof && !journal.trusted_candidate_receipt(1));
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
  assert(expired_raw_proof &&
         !DurableQuoteDecisionV1::read_quote_record_prefix(
             decision_path,config,reference_path,*expired_raw_proof));
  {
    strategy_sim::DurableQuoteDecisionV1 journal(decision_path,config,
        reference_path,
        strategy_sim::DecisionJournalOpenModeV1::RecoverExisting);
    assert(journal.healthy() && journal.size()==2);
    assert(!journal.trusted_quote_record_receipt(0) &&
           !journal.trusted_quote_record_receipt(1));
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
  assert(DurableQuoteDecisionV1::read_candidate_prefix(
      decision_path,config,reference_path,*historical_proof));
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
  {
    strategy_sim::DurableQuoteDecisionV1 fake_sync(dir/"fake-sync.gqd",
        config,reference_path,
        strategy_sim::DecisionJournalOpenModeV1::CreateNew,new_cut,
        [](int) { return 0; });
    assert(fake_sync.healthy() && fake_sync.evaluate(first,105).intent &&
           fake_sync.candidate_receipt(0));
    assert(!fake_sync.trusted_candidate_receipt(0));
    strategy_sim::DurableQuoteDecisionV1 fake_parent(dir/"fake-parent.gqd",
        config,reference_path,
        strategy_sim::DecisionJournalOpenModeV1::CreateNew,new_cut,{},
        [](const fs::path&) { return true; });
    assert(fake_parent.healthy() && fake_parent.evaluate(first,105).intent &&
           fake_parent.candidate_receipt(0));
    assert(!fake_parent.trusted_candidate_receipt(0));
  }
  const auto failed_sync_path=dir/"failed-sync.gqd";
  std::optional<TrustedDurableCandidateReceiptV1> fresh_after_recovery;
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
    assert(!failing.trusted_candidate_receipt(0));
  }
  {
    strategy_sim::DurableQuoteDecisionV1 recovered(failed_sync_path,config,
        reference_path,
        strategy_sim::DecisionJournalOpenModeV1::RecoverExisting);
    assert(recovered.healthy() && recovered.size()==1);
    assert(recovered.record(0)->decision.intent->intent_id==1001);
    assert(recovered.candidate_receipt(0) &&
           !recovered.trusted_candidate_receipt(0));
    assert(recovered.attach_current_cut(*new_cut));
    auto later=second;
    later.ask_ticks=first.ask_ticks;
    assert(recovered.evaluate(later,106).intent);
    fresh_after_recovery=recovered.trusted_candidate_receipt(1);
    assert(fresh_after_recovery && DurableQuoteDecisionV1::read_candidate_prefix(
        failed_sync_path,config,reference_path,*fresh_after_recovery));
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
    assert(!failing.trusted_candidate_receipt(0));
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
    assert(!failing.trusted_candidate_receipt(0));
  }
  {
    strategy_sim::DurableQuoteDecisionV1 recovered(failed_parent_path,config,
        reference_path,
        strategy_sim::DecisionJournalOpenModeV1::RecoverExisting);
    assert(recovered.healthy() && recovered.size()==1);
    assert(!recovered.trusted_candidate_receipt(0));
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
  {
    // Read a candidate from the first block. Any mismatch, including a
    // partial final block or the boundary inside a frame, denies the proof.
    auto many=config;
    many.max_sequence=260;
    const auto large=dir/"multi-block.gqd";
    DurableQuoteDecisionV1 journal(large,many,reference_path,
        strategy_sim::DecisionJournalOpenModeV1::CreateNew,new_cut);
    for (std::uint64_t i=0;i<many.max_sequence;++i) {
      auto item=first;
      item.sequence+=i;
      item.exchange_time_ns+=i;
      item.receive_time_ns+=i;
      assert(journal.evaluate(item,105+i).intent);
    }
    const int fd=::open(large.c_str(),O_RDWR);
    const auto size=static_cast<off_t>(fs::file_size(large));
    assert(fd>=0 && size>65536 && journal.candidate_receipt(0));
    for (off_t position:{off_t{0},off_t{65535},off_t{65536},size-1}) {
      unsigned char byte{};
      assert(::pread(fd,&byte,1,position)==1);
      const unsigned char changed=byte^1;
      assert(::pwrite(fd,&changed,1,position)==1 && !journal.candidate_receipt(0));
      assert(::pwrite(fd,&byte,1,position)==1 && journal.candidate_receipt(0));
    }
    assert(::close(fd)==0);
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
  assert(DurableQuoteDecisionV1::read_candidate_prefix(
      failed_sync_path,config,reference_path,*fresh_after_recovery));
  fs::rename(reference_path,changed_reference);
  assert(::mkfifo(reference_path.c_str(),0600)==0);
  std::binary_semaphore checked_fifo(0);
  std::thread fifo_reader([&] {
    assert(!DurableQuoteDecisionV1::read_candidate_prefix(
        failed_sync_path,config,reference_path,*fresh_after_recovery));
    checked_fifo.release();
  });
  assert(checked_fifo.try_acquire_for(std::chrono::seconds(5)));
  fifo_reader.join();
  assert(fs::remove(reference_path));
  fs::rename(changed_reference,reference_path);
  fs::copy_file(reference_path,changed_reference);
  fs::rename(changed_reference,reference_path);
  assert(!DurableQuoteDecisionV1::read_candidate_prefix(
      failed_sync_path,config,reference_path,*fresh_after_recovery));
  {
    strategy_sim::DurableQuoteDecisionV1 invalid(locked_path,config,
        reference_path,
        strategy_sim::DecisionJournalOpenModeV1::RecoverExisting);
    assert(invalid.status()==strategy_sim::DecisionJournalStatusV1::Corrupt);
  }
  fs::remove_all(dir);
}
