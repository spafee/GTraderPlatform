#include <gtrader/contracts/external_cancel_v1.hpp>
#include <gtrader/execution/durable_correction_journal_v2.hpp>
#include <gtrader/execution/ingress_journal.hpp>

#include <cassert>
#include <cerrno>
#include <fcntl.h>
#include <filesystem>
#include <string>
#include <unistd.h>

#include "fail_append_allocation.hpp"

int main() {
  using namespace gtrader;
  std::string pattern="/tmp/gtrader-cancel-ingress-XXXXXX";
  assert(::mkdtemp(pattern.data()));
  const auto path=std::filesystem::path(pattern)/"cancel.gtw";
  const execution::IngressStreamV1 stream{1,94,11,46};
  const contracts::ExternalCancelConfirmedV1 confirmed{
      {901,1,11,94,1,301,1001,1},7,5001,8001,41,
      10,1001,1,1101,99,contracts::Side::Buy,2};
  // First mutate the caller's input in the sync hook, then fail each
  // allocation from that hook onwards. A durable frame must either be
  // fully visible or require cold recovery before any replay.
  using Journal=execution::ExecutionIngressJournal;
  using Status=execution::IngressAppendStatus;
  using Ack=execution::AckLevel;
  for (int point=-1; ; ++point) {
    const auto wal=path.parent_path()/("cancel-"+std::to_string(point)+".gtw");
    auto missing=confirmed;
    missing.envelope.producer_sequence=2;
    const auto verify=[&](Journal& journal) {
      const auto facts=journal.cancel_facts_snapshot();
      assert(journal.healthy() && !journal.gap_state());
      assert(facts.size()==1 && facts.front()==missing);
      const auto prefix=journal.validated_complete_prefix_cut();
      assert(prefix && prefix->sequence==2 &&
             journal.validated_classified_prefix_cut(2)==prefix);
      const auto replay=journal.append_cancel_confirmed(missing);
      assert(replay.status==Status::Replay && replay.ack==Ack::BusinessApplied);
    };
    bool done=false;
    {
      bool armed=false;
      auto input=missing;
      Journal journal(wal,stream,[&](int) {
        if (armed) {
          if (point<0) ++input.cancel_ack_id;
          fail_after=point;
        }
        return 0;
      });
      // Include gap-file cleanup after syncing the missing cancellation.
      assert(journal.append_non_economic({1,1,11,94,1,1,1,1}).ack==Ack::BusinessApplied);
      auto later=missing;
      later.envelope.producer_sequence=3;
      ++later.envelope.event_id;
      ++later.cancel_ack_id;
      assert(journal.append_cancel_confirmed(later).status==Status::SequenceGap);
      assert(journal.gap_state());
      armed=true;
      const auto result=journal.append_cancel_confirmed(input);
      done=fail_after>=0;
      fail_after=-1;
      assert(point>=0 || input.cancel_ack_id!=missing.cancel_ack_id);
      if (result.status==Status::IoError) {
        assert(point>=0 && !done && result.ack==Ack::DurableCommitted);
        assert(!journal.healthy() && !journal.validated_complete_prefix_cut());
        assert(journal.append_cancel_confirmed(missing).status==Status::NotHealthy);
      } else {
        assert(result.status==Status::DurableCommitted && result.ack==Ack::BusinessApplied);
        verify(journal);
        if (point<0)
          assert(journal.append_cancel_confirmed(input).status==Status::IdentityConflict);
      }
    }
    Journal reopened(wal,stream,{},execution::IngressOpenMode::RecoverExisting);
    verify(reopened);
    if (done) break;
  }
  using Classification=execution::RawCorrectionClassificationStatusV1;
  for (int point=-1; ; ++point) {
    const auto wal=path.parent_path()/("classify-"+std::to_string(point)+".gtw");
    execution::DurableCorrectionJournalV2 logical(wal.string()+".gtc");
    const execution::TradeReportV1 trade{
        {10,1,11,94,10,800,700,1},500,101,3,10,4001,
        7,99,contracts::Side::Buy,4,12345};
    const execution::ExecutionCorrectionV2 event{
        11,1,7,94,46,11,900,10,{1,7,4001,500},0,1,
        execution::CorrectionKindV2::Reverse,{1,94,11,46,11},{1,94,11,46,10}};
    const auto verify=[&](Journal& journal) {
      assert(journal.healthy() && journal.last_classified_sequence()==11);
      const auto prefix=journal.validated_complete_prefix_cut();
      assert(prefix && prefix->sequence==11 &&
             journal.validated_correction_visibility_cut(event)==prefix);
      assert(journal.classify_raw_correction(event,logical)==Classification::Replay);
    };
    bool done=false;
    {
      bool armed=false;
      auto input=event;
      Journal journal(wal,stream,[&](int) {
        if (armed) {
          if (point<0) ++input.correction_id;
          fail_after=point;
        }
        return 0;
      });
      assert(journal.append(trade).ack==Ack::BusinessApplied);
      assert(journal.commit_raw_correction(event).ack==Ack::DurableCommitted);
      assert(logical.commit(event)==execution::CorrectionStatusV2::DurableCommitted);
      armed=true;
      const auto result=journal.classify_raw_correction(input,logical);
      done=fail_after>=0;
      fail_after=-1;
      assert(point>=0 || input.correction_id!=event.correction_id);
      if (result==Classification::IoError) {
        assert(point>=0 && !done && !journal.healthy());
        assert(!journal.validated_classification_cut(event) &&
               !journal.validated_complete_prefix_cut());
        assert(journal.classify_raw_correction(event,logical)==Classification::NotHealthy);
      } else {
        assert(result==Classification::Classified);
        verify(journal);
        if (point<0)
          assert(journal.classify_raw_correction(input,logical)==Classification::IdentityConflict);
      }
    }
    Journal reopened(wal,stream,{},execution::IngressOpenMode::RecoverExisting);
    verify(reopened);
    if (done) break;
  }
  {
    execution::ExecutionIngressJournal ingress(path,stream);
    assert(ingress.healthy());
    const auto first=ingress.append_cancel_confirmed(confirmed);
    assert(first.ack==execution::AckLevel::BusinessApplied);
    const auto first_cut=ingress.validated_complete_prefix_cut();
    assert(first_cut && first_cut->sequence==1);
    const auto cancel_cut=ingress.validated_classified_prefix_cut(1);
    assert(cancel_cut && cancel_cut->sequence==first_cut->sequence &&
           cancel_cut->byte_size==first_cut->byte_size &&
           cancel_cut->crc32==first_cut->crc32);
    assert(ingress.append_cancel_confirmed(confirmed).status==
           execution::IngressAppendStatus::Replay);
    auto changed=confirmed;
    changed.cancelled_lots=1;
    assert(ingress.append_cancel_confirmed(changed).status==
           execution::IngressAppendStatus::IdentityConflict);
    const auto facts=ingress.cancel_facts_snapshot();
    assert(facts.size()==1 && facts.front()==confirmed);
  }
  {
    execution::ExecutionIngressJournal recovered(
        path,stream,{},execution::IngressOpenMode::RecoverExisting);
    assert(recovered.healthy());
    assert(recovered.cancel_facts_snapshot().size()==1);
    assert(recovered.append_cancel_confirmed(confirmed).status==
           execution::IngressAppendStatus::Replay);
    auto gap=confirmed;
    gap.envelope.event_id=902;
    gap.envelope.producer_sequence=3;
    gap.cancel_ack_id=8002;
    assert(recovered.append_cancel_confirmed(gap).status==
           execution::IngressAppendStatus::SequenceGap);
    auto second=gap;
    second.envelope.producer_sequence=2;
    assert(recovered.append_cancel_confirmed(second).ack==
           execution::AckLevel::BusinessApplied);
    const auto second_cut=recovered.validated_classified_prefix_cut(2);
    assert(second_cut && second_cut->sequence==2);
    auto reused_ack=gap;
    reused_ack.envelope.event_id=903;
    reused_ack.cancel_request_id=42;
    assert(recovered.append_cancel_confirmed(reused_ack).status==
           execution::IngressAppendStatus::ExecutionConflict);
    gap.envelope.event_id=903;
    gap.cancel_ack_id=8003;
    assert(recovered.append_cancel_confirmed(gap).ack==
           execution::AckLevel::BusinessApplied);
    const auto final_cut=recovered.validated_complete_prefix_cut();
    assert(final_cut && final_cut->sequence==3);
  }
  const auto complete_size=std::filesystem::file_size(path);
  const int descriptor=::open(path.c_str(),O_WRONLY|O_APPEND);
  assert(descriptor>=0);
  const char torn[3]={'G','T','W'};
  assert(::write(descriptor,torn,sizeof(torn))==sizeof(torn));
  assert(::close(descriptor)==0);
  {
    execution::ExecutionIngressJournal recovered(
        path,stream,{},execution::IngressOpenMode::RecoverExisting);
    assert(recovered.healthy() &&
           recovered.recovery_status()==
               execution::JournalRecoveryStatus::RecoveredTornTail);
    assert(std::filesystem::file_size(path)==complete_size);
    assert(recovered.cancel_facts_snapshot().size()==3);
  }
  const auto failed_path=std::filesystem::path(pattern)/"failed-cancel.gtw";
  {
    execution::ExecutionIngressJournal failed(failed_path,stream,
        [](int) { errno=EIO; return -1; });
    assert(failed.healthy());
    assert(failed.append_cancel_confirmed(confirmed).status==
           execution::IngressAppendStatus::IoError);
    assert(!failed.healthy());
  }
  {
    execution::ExecutionIngressJournal recovered(
        failed_path,stream,{},execution::IngressOpenMode::RecoverExisting);
    assert(recovered.healthy());
    const auto facts=recovered.cancel_facts_snapshot();
    assert(facts.size()<=1);
    if (facts.empty())
      assert(recovered.append_cancel_confirmed(confirmed).ack==
             execution::AckLevel::BusinessApplied);
    else
      assert(recovered.append_cancel_confirmed(confirmed).status==
             execution::IngressAppendStatus::Replay);
    assert(recovered.cancel_facts_snapshot().size()==1);
  }
  std::filesystem::remove_all(std::filesystem::path(pattern));
}
