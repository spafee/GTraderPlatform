#include <gtrader/execution/ingress_journal.hpp>
#include <gtrader/execution/durable_correction_journal_v2.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <cstdint>
#include <filesystem>
#include <fcntl.h>
#include <string>
#include <unistd.h>

#include "fail_append_allocation.hpp"
#include "observed_pread.hpp"

int main() {
  namespace fs=std::filesystem;
  using namespace gtrader;
  std::string pattern="/tmp/gtrader-ingress-classified-prefix-XXXXXX";
  assert(::mkdtemp(pattern.data()));
  const fs::path dir(pattern);
  const auto wal=dir/"source.gtw";
  const execution::IngressStreamV1 stream{1,90,7,42};
  // Once the sync hook runs, loss of the optional byte image may slow
  // verification but must not strand an otherwise durable, valid trade.
  for (int point=0;point!=3;++point) {
    const auto path=dir/("commit-"+std::to_string(point)+".gtw");
    const execution::TradeReportV1 trade{
        {10,1,7,90,10,800,700,1},500,101,3,10,4001,
        7,99,contracts::Side::Buy,4,12345};
    {
      bool armed=false;
      execution::ExecutionIngressJournal journal(path,stream,[&](int) {
        armed=true;
        fail_after=point;
        return 0;
      });
      try {
        const auto committed=journal.commit_durable(trade);
        fail_after=-1;
        assert(armed && committed.ack==execution::AckLevel::DurableCommitted);
      } catch (const std::bad_alloc&) {
        fail_after=-1;
        assert(false && "allocation after trade sync");
      }
      assert(journal.healthy() && journal.last_durable_sequence()==10);
      assert(!journal.ledger().size() && !journal.validated_complete_prefix_cut());
      assert(journal.apply_committed().ack==execution::AckLevel::BusinessApplied);
      assert(journal.ledger().size()==1 && journal.validated_complete_prefix_cut());
    }
    execution::ExecutionIngressJournal reopened(
        path,stream,{},execution::IngressOpenMode::RecoverExisting);
    assert(reopened.healthy() && reopened.ledger().size()==1);
    assert(reopened.append(trade).status==execution::IngressAppendStatus::Replay);
  }
  // A durable trade is still pending until both its economic fact and
  // the complete source boundary can be published together.
  for (int point=0; ; ++point) {
    const auto path=dir/("apply-"+std::to_string(point)+".gtw");
    const execution::TradeReportV1 trade{
        {10,1,7,90,10,800,700,1},500,101,3,10,4001,
        7,99,contracts::Side::Buy,4,12345};
    bool failed=false;
    {
      execution::ExecutionIngressJournal journal(path,stream);
      assert(journal.commit_durable(trade).ack==execution::AckLevel::DurableCommitted);
      const auto size=fs::file_size(path);
      fail_after=point;
      try {
        const auto applied=journal.apply_committed();
        fail_after=-1;
        assert(applied.ack==execution::AckLevel::BusinessApplied);
      } catch (const std::bad_alloc&) {
        fail_after=-1;
        failed=true;
        assert(journal.healthy() && !journal.quarantined_report());
        assert(!journal.ledger().size() && !journal.last_classified_sequence());
        assert(journal.last_durable_sequence()==10 && !journal.validated_complete_prefix_cut());
        assert(journal.apply_committed().ack==execution::AckLevel::BusinessApplied);
      }
      assert(journal.ledger().size()==1 && journal.validated_complete_prefix_cut());
      assert(journal.append(trade).status==execution::IngressAppendStatus::Replay);
      assert(fs::file_size(path)==size);
    }
    execution::ExecutionIngressJournal reopened(
        path,stream,{},execution::IngressOpenMode::RecoverExisting);
    assert(reopened.healthy() && reopened.ledger().size()==1);
    assert(reopened.last_classified_sequence()==10 && reopened.validated_complete_prefix_cut());
    if (!failed) {assert(point>0);break;}
  }
  execution::IngressClassifiedPrefixCutV1 first_cut{};
  {
    execution::ExecutionIngressJournal ingress(wal,stream);
    assert(ingress.healthy());
    assert(ingress.append_non_economic({1,1,7,90,1,1,1,1}).ack==
           execution::AckLevel::BusinessApplied);
    const auto first=ingress.validated_complete_prefix_cut();
    assert(first && first->sequence==1 && first->byte_size>0);
    first_cut=*first;
    assert(ingress.validates_complete_prefix_cut(first_cut));

    assert(ingress.append_non_economic({2,1,7,90,2,1,1,1}).ack==
           execution::AckLevel::BusinessApplied);
    assert(ingress.validates_complete_prefix_cut(first_cut));
    auto false_second=first_cut;
    false_second.sequence=2;
    assert(!ingress.validates_complete_prefix_cut(false_second));
    const auto second=ingress.validated_complete_prefix_cut();
    assert(second && second->sequence==2 &&
           second->byte_size>first_cut.byte_size);
    assert(ingress.validates_complete_prefix_cut(*second));
    struct stat source{};
    assert(::stat(wal.c_str(),&source)==0 && source.st_size>0);
    ObservedRead exact{source.st_dev,source.st_ino};
    observed_read=&exact;
    const auto head=ingress.validated_head_for_prefix(*second);
    observed_read=nullptr;
    assert(head && head->sequence==second->sequence && head->byte_size==second->byte_size &&
           head->crc32==second->crc32 && exact.bytes==second->byte_size);
    // A valid earlier boundary still classifies as stale after a fresh scan.
    ObservedRead prior{source.st_dev,source.st_ino};
    observed_read=&prior;
    const auto stale=ingress.validated_head_for_prefix(first_cut);
    observed_read=nullptr;
    assert(stale && stale->sequence==second->sequence && prior.bytes==2*second->byte_size);
    auto invalid=*second;
    invalid.crc32^=1;
    assert(!ingress.validated_head_for_prefix(invalid));
    invalid=*second;
    ++invalid.sequence;
    assert(!ingress.validated_head_for_prefix(invalid));
    assert(!ingress.validated_head_for_prefix(false_second));
    assert(!ingress.validated_head_for_prefix({}));
    ObservedRead tail{source.st_dev,source.st_ino,-1,source.st_size-1};
    observed_read=&tail;
    assert(!ingress.validated_head_for_prefix(*second));
    observed_read=nullptr;
    assert(tail.fired && tail.bytes==second->byte_size-1);
    ObservedRead scan{source.st_dev,source.st_ino};
    observed_read=&scan;
    assert(ingress.validates_complete_prefix_cut(first_cut));
    observed_read=nullptr;
    assert(scan.bytes==second->byte_size);
    // Even a request for the first cut must detect a short read followed
    // by an error on the last byte of the later, unrelated frame.
    ObservedRead failed{source.st_dev,source.st_ino,-1,source.st_size-1};
    observed_read=&failed;
    assert(!ingress.validates_complete_prefix_cut(first_cut));
    observed_read=nullptr;
    assert(failed.fired && failed.bytes==second->byte_size-1);
    auto wrong_crc=first_cut;
    wrong_crc.crc32^=1;
    assert(!ingress.validates_complete_prefix_cut(wrong_crc));
    assert(ingress.validates_complete_prefix_cut(first_cut));
    std::uint64_t scanned_bytes{};
    const auto cuts=ingress.validated_classified_prefix_cuts(&scanned_bytes);
    assert(cuts && cuts->size()==2 && (*cuts)[0].sequence==1 &&
           (*cuts)[0].byte_size==first_cut.byte_size &&
           (*cuts)[0].crc32==first_cut.crc32 &&
           (*cuts)[1].sequence==2 &&
           (*cuts)[1].crc32==second->crc32 &&
           scanned_bytes==second->byte_size);
  }
  {
    execution::ExecutionIngressJournal ingress(
        wal,stream,{},execution::IngressOpenMode::RecoverExisting);
    assert(ingress.healthy());
    assert(ingress.validates_complete_prefix_cut(first_cut));
    std::uint64_t scanned_bytes{};
    const auto cuts=ingress.validated_classified_prefix_cuts(&scanned_bytes);
    assert(cuts && cuts->size()==2 && scanned_bytes==cuts->back().byte_size);
    auto false_second=first_cut;
    false_second.sequence=2;
    assert(!ingress.validates_complete_prefix_cut(false_second));

    const int fd=::open(wal.c_str(),O_RDWR);
    assert(fd>=0);
    std::uint8_t saved{};
    assert(::pread(fd,&saved,1,10)==1);
    const auto changed=static_cast<std::uint8_t>(saved^1);
    assert(::pwrite(fd,&changed,1,10)==1 && ::fsync(fd)==0);
    assert(!ingress.validates_complete_prefix_cut(first_cut));
    assert(!ingress.validated_head_for_prefix(cuts->back()));
    assert(!ingress.validated_classified_prefix_cuts());
    assert(::pwrite(fd,&saved,1,10)==1 && ::fsync(fd)==0);
    assert(::close(fd)==0);
    assert(ingress.validates_complete_prefix_cut(first_cut));
  }
  {
    const auto corrected_wal=dir/"corrected.gtw";
    const auto correction_path=dir/"corrections.gtc";
    execution::IngressClassifiedPrefixCutV1 corrected_cut{};
    execution::IngressClassifiedPrefixCutV1 original_cut{};
    {
      execution::ExecutionIngressJournal ingress(corrected_wal,stream);
      execution::DurableCorrectionJournalV2 corrections(correction_path);
      const execution::TradeReportV1 trade{
          {10,1,7,90,10,800,700,1},500,101,3,10,4001,
          7,99,contracts::Side::Buy,4,12345};
      assert(ingress.append(trade).ack==execution::AckLevel::BusinessApplied);
      const auto original=ingress.validated_complete_prefix_cut();
      assert(original && original->sequence==10);
      original_cut=*original;
      execution::ExecutionCorrectionV2 reverse{
          11,1,7,90,42,11,900,10,{1,7,4001,500},0,1,
          execution::CorrectionKindV2::Reverse};
      reverse.source_key={1,90,7,42,11};
      reverse.target_source_key={1,90,7,42,10};
      assert(ingress.commit_raw_correction(reverse).ack==
             execution::AckLevel::DurableCommitted);
      assert(ingress.append_non_economic({12,1,7,90,12,1,1,1}).ack==
             execution::AckLevel::BusinessApplied);
      assert(!ingress.validated_complete_prefix_cut());
      assert(!ingress.validated_head_for_prefix(original_cut));
      assert(corrections.commit(reverse)==
             execution::CorrectionStatusV2::DurableCommitted);
      assert(ingress.classify_raw_correction(reverse,corrections)==
             execution::RawCorrectionClassificationStatusV1::Classified);
      const auto complete=ingress.validated_complete_prefix_cut();
      assert(complete && complete->sequence==12 &&
             complete->byte_size>original->byte_size);
      corrected_cut=*complete;
      assert(ingress.validated_head_for_prefix(corrected_cut));
      assert(ingress.validates_complete_prefix_cut(*original));
      assert(ingress.validates_complete_prefix_cut(*complete));
      auto false_complete=*original;
      false_complete.sequence=12;
      assert(!ingress.validates_complete_prefix_cut(false_complete));
    }
    execution::ExecutionIngressJournal recovered(
        corrected_wal,stream,{},execution::IngressOpenMode::RecoverExisting);
    assert(recovered.healthy());
    assert(recovered.validates_complete_prefix_cut(original_cut));
    assert(recovered.validates_complete_prefix_cut(corrected_cut));
  }
  {
    const auto longer_wal=dir/"longer.gtw";
    constexpr std::uint64_t kRecoveryCapacity=128;
    {
      execution::ExecutionIngressJournal ingress(longer_wal,stream);
      assert(ingress.healthy());
      for (std::uint64_t sequence=1;sequence<=kRecoveryCapacity;++sequence)
        assert(ingress.append_non_economic(
            {1000+sequence,1,7,90,sequence,0,0,1}).ack==
            execution::AckLevel::BusinessApplied);
    }
    execution::ExecutionIngressJournal recovered(
        longer_wal,stream,{},execution::IngressOpenMode::RecoverExisting);
    assert(recovered.healthy());
    std::uint64_t scanned_bytes{};
    const auto cuts=recovered.validated_classified_prefix_cuts(&scanned_bytes);
    assert(cuts && cuts->size()==kRecoveryCapacity &&
           cuts->front().sequence==1 &&
           cuts->back().sequence==kRecoveryCapacity &&
           scanned_bytes==fs::file_size(longer_wal));
  }
  {
    const auto strict_wal=dir/"revoked-admission.gtw";
    bool admitted=true;
    const auto admission=[&](const execution::TradeReportV1&) {
      return admitted;
    };
    const execution::TradeReportV1 trade{
        {2001,1,7,90,1,800,700,1},500,101,3,10,4001,
        7,99,contracts::Side::Buy,4,12345};
    {
      execution::ExecutionIngressJournal writer(strict_wal,stream,{},
          execution::IngressOpenMode::CreateIfMissing,{},admission);
      assert(writer.healthy() && writer.enable_strict_trade_admission());
      assert(writer.commit_raw_trade(trade).status==
             execution::IngressAppendStatus::RawDurable);
      assert(writer.classify_raw_trade().ack==
             execution::AckLevel::BusinessApplied);
    }
    {
      execution::ExecutionIngressJournal recovered(strict_wal,stream,{},
          execution::IngressOpenMode::RecoverExisting,{},admission);
      assert(recovered.healthy());
      assert(recovered.validated_classified_prefix_cuts());
      admitted=false;
      assert(!recovered.validated_wal_cut());
      assert(!recovered.validated_classified_prefix_cuts());
    }
    int checks=0;
    bool revoke_during_scan=false;
    execution::IngressClassifiedPrefixCutV1 request{};
    int mutate_at=0;
    execution::ExecutionIngressJournal changing(strict_wal,stream,{},
        execution::IngressOpenMode::RecoverExisting,{},
        [&](const execution::TradeReportV1&) {
          if (mutate_at && ++checks==mutate_at) request.crc32^=1;
          return !revoke_during_scan || ++checks<2;
        });
    assert(changing.healthy());
    const auto policy_cut=changing.validated_complete_prefix_cut();
    assert(policy_cut);
    for (int phase:{1,2}) {
      request=*policy_cut;
      checks=0;
      mutate_at=phase;
      assert(!changing.validated_head_for_prefix(request));
      assert(checks==phase && request.crc32!=policy_cut->crc32);
    }
    mutate_at=0;
    revoke_during_scan=true;
    checks=0;
    assert(!changing.validated_head_for_prefix(*policy_cut));
    assert(checks==2);
    checks=0;
    assert(!changing.validated_classified_prefix_cuts());
    assert(checks==2);
  }
  fs::remove_all(dir);
}
