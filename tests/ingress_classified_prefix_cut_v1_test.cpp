#include <gtrader/execution/ingress_journal.hpp>
#include <gtrader/execution/durable_correction_journal_v2.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>
#include <cassert>
#include <cstdlib>
#include <cstdint>
#include <filesystem>
#include <fcntl.h>
#include <string>
#include <unistd.h>

#include "fail_append_allocation.hpp"
#include "observed_pread.hpp"

template<std::size_t N>
static void marker(const char (&message)[N]) {
  assert(::write(STDERR_FILENO,message,N-1)==static_cast<ssize_t>(N-1));
}

int main() {
  namespace fs=std::filesystem;
  using namespace gtrader;
  std::string pattern="/tmp/gtrader-ingress-classified-prefix-XXXXXX";
  assert(::mkdtemp(pattern.data()));
  const fs::path dir(pattern);
  const auto wal=dir/"source.gtw";
  const execution::IngressStreamV1 stream{1,90,7,42};
  const auto reversal=[](std::uint64_t id) {
    execution::ExecutionCorrectionV2 event{
        id,1,7,90,42,id,900+id,10,{1,7,4001,500+id},0,1,
        execution::CorrectionKindV2::Reverse};
    event.source_key={1,90,7,42,id};
    event.target_source_key={1,90,7,42,10};
    return event;
  };
  // A caller can reuse its object in the sync hook. The raw event, its
  // evidence and the retry identity must still describe the bytes written.
  for (int point=-1;point!=4;++point) {
    const auto path=dir/("raw-"+std::to_string(point)+".gtw");
    const auto original=reversal(11);
    auto input=original;
    const auto verify=[&](execution::ExecutionIngressJournal& journal) {
      assert(journal.healthy() && journal.last_classified_sequence()==0);
      assert(journal.raw_corrections().size()==1 &&
             journal.raw_corrections().front().tie()==original.tie());
      assert(journal.validated_raw_correction_cut(original) &&
             !journal.validated_raw_correction_cut(input));
      assert(journal.commit_raw_correction(original).status==
             execution::IngressAppendStatus::Replay);
      assert(journal.commit_raw_correction(input).status==
             execution::IngressAppendStatus::IdentityConflict);
    };
    {
      execution::ExecutionIngressJournal journal(path,stream,[&](int) {
        input.source_event_id=input.source_key.event_id=111;
        fail_after=point;
        return 0;
      });
      try {
        const auto committed=journal.commit_raw_correction(input);
        fail_after=-1;
        assert(committed.ack==execution::AckLevel::DurableCommitted);
      } catch (const std::bad_alloc&) {
        fail_after=-1;
        assert(false && "allocation after correction sync");
      }
      verify(journal);
    }
    execution::ExecutionIngressJournal cold(
        path,stream,{},execution::IngressOpenMode::RecoverExisting);
    verify(cold);
  }
  // Non-unit start, out-of-order markers, and a durable but unapplied
  // trade at the tail. Neither a hole nor a pending trade can be skipped.
  {
    const auto path=dir/"out-of-order.gtw";
    execution::DurableCorrectionJournalV2 logical(dir/"out-of-order.gtc");
    const auto first=reversal(11), middle=reversal(13), last=reversal(15);
    using Class=execution::RawCorrectionClassificationStatusV1;
    using Ack=execution::AckLevel;
    execution::IngressClassifiedPrefixCutV1 complete{};
    {
      execution::ExecutionIngressJournal journal(path,stream);
      for (const auto& event:{first,middle,last}) {
        assert(journal.commit_raw_correction(event).ack==Ack::DurableCommitted);
        assert(logical.commit(event)==execution::CorrectionStatusV2::DurableCommitted);
        const auto seq=event.producer_sequence+1;
        assert(journal.append_non_economic({seq,1,7,90,seq,1,1,1}).ack==
               Ack::BusinessApplied);
      }
      assert(journal.classify_raw_correction(last,logical)==Class::Classified);
      assert(journal.last_classified_sequence()==0);
      const auto tail=journal.observed_classification_tail();
      assert(tail && tail->size()==6);
      for (std::size_t i=0;i<tail->size();++i)
        assert((*tail)[i].first==11+i && (*tail)[i].second==(i%2==0));
      assert(journal.classify_raw_correction(first,logical)==Class::Classified);
      assert(journal.last_classified_sequence()==12);
      assert(!journal.validated_classified_prefix_cut(12));
    }
    {
      execution::ExecutionIngressJournal journal(
          path,stream,{},execution::IngressOpenMode::RecoverExisting);
      assert(journal.healthy() && journal.last_classified_sequence()==12);
      const execution::TradeReportV1 trade{
          {17,1,7,90,17,800,700,1},500,101,3,10,4001,
          7,99,contracts::Side::Buy,4,12345};
      assert(journal.commit_durable(trade).ack==Ack::DurableCommitted);
      assert(journal.classify_raw_correction(middle,logical)==Class::Classified);
      assert(journal.last_classified_sequence()==16 &&
             !journal.validated_complete_prefix_cut());
      assert(journal.apply_committed().ack==Ack::BusinessApplied);
      const auto cut=journal.validated_complete_prefix_cut();
      assert(cut && cut->sequence==17);
      complete=*cut;
    }
    execution::ExecutionIngressJournal cold(
        path,stream,{},execution::IngressOpenMode::RecoverExisting);
    assert(cold.healthy() && cold.validated_complete_prefix_cut()==complete);
    // The group ends at 17, but the stream itself starts at 11.
    assert(!cold.validated_first_complete_prefix_covering(10));
    assert(cold.validated_first_complete_prefix_covering(11)==complete);
    assert(cold.validated_first_complete_prefix_covering(17)==complete);
    assert(!cold.validated_first_complete_prefix_covering(18));
    const auto cuts=cold.validated_classified_prefix_cuts();
    assert(cuts && cuts->size()==1 && cuts->front()==complete);
  }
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
      const auto cut=journal.validated_complete_prefix_cut();
      assert(journal.validated_classified_prefix_cut(10)==cut);
      const auto all=journal.validated_classified_prefix_cuts();
      assert(all && all->size()==1 && all->front()==cut);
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
    // A protected caller must not inspect even one byte of the WAL, acquire
    // the writer fence or make a new file. These calls must not poison it.
    const auto identity=ingress.file_identity();
    assert(identity);
    const auto unopened=dir/"must-not-create.gtw";
    const auto candidate=dir/"must-not-repair.gtw";
    const execution::TradeReportV1 trade{
        {3,1,7,90,3,800,700,1},500,101,3,10,4001,
        7,99,contracts::Side::Buy,4,12345};
    const bool trace=std::getenv("GTRADER_TRACE_HOT_PATH");
    const bool inject=trace && std::getenv("GTRADER_TRACE_HOT_PATH_INJECT_IO");
    ObservedRead refused{source.st_dev,source.st_ino};
    observed_read=&refused;
    if (trace) marker("GTRADER_HOT_BEGIN:ingress_denied\n");
    {
      runtime::HotPathIoScopeV1 hot;
      if (inject) {
        const auto fd=::open("/dev/null",O_RDONLY|O_CLOEXEC);
        assert(fd>=0 && ::close(fd)==0);
      }
      std::uint64_t scanned=99;
      assert(!ingress.validated_classified_prefix_cut(1) && !refused.bytes);
      assert(!ingress.validated_classified_prefix_cuts(&scanned) && !scanned);
      assert(!ingress.validated_complete_prefix_cut() &&
             !ingress.validated_first_complete_prefix_covering(1) &&
             !ingress.validated_head_for_prefix(first_cut) &&
             !ingress.validates_complete_prefix_cut(first_cut) &&
             !ingress.validated_wal_cut() && !ingress.observed_wal_matches_disk() &&
             !ingress.validates_recovery_admission() &&
             !ingress.file_identity() && !ingress.path_identity_matches() &&
             !ingress.durable_report_matches(trade) &&
             !ingress.observed_classification_tail() &&
             !execution::ExecutionIngressJournal::observed_raw_corrections(wal,stream,*identity));
      execution::ExecutionIngressJournal blocked(unopened,stream);
      assert(!blocked.healthy() && !ingress.enable_strict_trade_admission());
      const auto denied=[](execution::IngressAppendResult result) {
        assert(result.status==execution::IngressAppendStatus::AdmissionUnavailable &&
               result.ack==execution::AckLevel::TransportAccepted &&
               result.business_status==execution::AppendStatus::Invalid);
      };
      denied(ingress.append(trade));
      denied(ingress.append_non_economic(trade.envelope));
      denied(ingress.append_cancel_confirmed({}));
      denied(ingress.commit_raw_correction({}));
      denied(ingress.commit_raw_trade(trade));
      denied(ingress.quarantine_trade(trade));
      denied(ingress.classify_raw_trade());
      denied(ingress.reconcile_unclassified_raw({}));
      denied(ingress.commit_durable(trade));
      denied(ingress.apply_committed());
      assert(ingress.next_backfill_request(1)==execution::BackfillStatus::IoError);
      assert(ingress.prepare_repair_candidate(trade,candidate)==execution::RepairStatus::IoError);
    }
    if (trace) marker("GTRADER_HOT_END:ingress_denied\n");
    observed_read=nullptr;
    assert(!refused.calls && !fs::exists(unopened) && !fs::exists(candidate) &&
           ingress.healthy() && ingress.last_durable_sequence()==2 &&
           ingress.validated_complete_prefix_cut()==second);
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
    assert(stale && stale->sequence==second->sequence && prior.bytes==second->byte_size);
    ObservedRead single{source.st_dev,source.st_ino};
    observed_read=&single;
    assert(ingress.validated_classified_prefix_cut(first_cut.sequence)==first_cut);
    observed_read=nullptr;
    assert(single.bytes==second->byte_size);
    auto bad_prior=first_cut;
    bad_prior.crc32^=1;
    assert(!ingress.validated_head_for_prefix(bad_prior));
    for (int lookup=0;lookup!=3;++lookup) {
      ObservedRead fail_tail{source.st_dev,source.st_ino,-1,source.st_size-1};
      observed_read=&fail_tail;
      if (!lookup) assert(!ingress.validated_classified_prefix_cut(1));
      if (lookup==1) assert(!ingress.validated_head_for_prefix(first_cut));
      if (lookup==2) assert(!ingress.validated_first_complete_prefix_covering(1));
      observed_read=nullptr;
      assert(fail_tail.fired && fail_tail.bytes==second->byte_size-1);
    }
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
    {
      execution::DurableCorrectionJournalV2 logical(correction_path);
      const auto& event=recovered.raw_corrections().front();
      runtime::HotPathIoScopeV1 hot;
      assert(!recovered.validated_raw_correction_cut(event) &&
             !recovered.validated_classification_cut(event) &&
             !recovered.validated_correction_visibility_cut(event));
      assert(recovered.classify_raw_correction(event,logical)==
             execution::RawCorrectionClassificationStatusV1::EvidenceUnavailable);
    }
    assert(recovered.validates_complete_prefix_cut(original_cut));
    assert(recovered.validates_complete_prefix_cut(corrected_cut));
    assert(recovered.validated_classified_prefix_cut(10)==original_cut);
    assert(!recovered.validated_classified_prefix_cut(11));
    assert(recovered.validated_first_complete_prefix_covering(11)==corrected_cut);
    const auto batch=recovered.validated_classified_prefix_cuts();
    assert(batch && batch->size()==2 && batch->front()==original_cut &&
           batch->back()==corrected_cut);
  }
  {
    const auto longer_wal=dir/"longer.gtw";
    constexpr std::uint64_t kRecoveryCapacity=521;
    {
      execution::ExecutionIngressJournal ingress(longer_wal,stream);
      assert(ingress.healthy());
      for (std::uint64_t sequence=1;sequence<=kRecoveryCapacity;++sequence)
        assert(ingress.append_non_economic(
            {1000+sequence,1,7,90,sequence,0,0,1}).ack==
            execution::AckLevel::BusinessApplied);
    }
    // Replay must discard a torn suffix before resuming the checksum.
    // Also drop a nonempty reference image on the first growing append.
    for (bool discard_image:{false,true}) {
      const auto path=dir/(discard_image ? "fallback.gtw" : "continued.gtw");
      assert(fs::copy_file(longer_wal,path));
      const int fd=::open(path.c_str(),O_WRONLY|O_APPEND);
      assert(fd>=0 && ::write(fd,"GTW",3)==3 && ::close(fd)==0);
      bool armed=false;
      execution::ExecutionIngressJournal writer(path,stream,[&](int) {
        if (discard_image && !armed) {
          armed=true;
          fail_after=0;
        }
        return 0;
      },execution::IngressOpenMode::RecoverExisting);
      assert(writer.healthy() && writer.recovery_status()==
             execution::JournalRecoveryStatus::RecoveredTornTail);
      assert(fs::file_size(path)==fs::file_size(longer_wal));
      for (auto sequence=kRecoveryCapacity+1;sequence<=kRecoveryCapacity+3;++sequence) {
        assert(writer.append_non_economic({2000+sequence,1,7,90,sequence,0,0,1}).ack==
               execution::AckLevel::BusinessApplied);
        assert(armed==discard_image && fail_after==-1);
        const auto all=writer.validated_classified_prefix_cuts();
        assert(all && all->size()==sequence && all->back()==writer.validated_complete_prefix_cut());
      }
    }
    // A retained CRC must never replace any post-sync disk observation.
    // Exercise each of the three reads of both the prefix and the new frame.
    for (unsigned trial=0;trial<=6;++trial) {
      const auto path=dir/("continued-"+std::to_string(trial)+".gtw");
      assert(fs::copy_file(longer_wal,path));
      struct stat info{};
      assert(::stat(path.c_str(),&info)==0);
      const auto prior=info.st_size;
      ObservedRead probe{info.st_dev,info.st_ino};
      if (trial<6) {
        probe.fail_at=trial<3 ? prior-1 : prior+159;
        probe.skip_hits=trial%3;
      }
      {
        execution::ExecutionIngressJournal writer(path,stream,[&](int) {
          observed_read=&probe;
          return 0;
        },execution::IngressOpenMode::RecoverExisting);
        const execution::TradeReportV1 trade{
            {2000,1,7,90,kRecoveryCapacity+1,800,700,1},500,101,3,10,4001,
            7,99,contracts::Side::Buy,4,12345};
        const auto status=writer.commit_durable(trade);
        observed_read=nullptr;
        if (trial<6) {
          assert(probe.fired && !writer.healthy() &&
                 status.status==execution::IngressAppendStatus::IoError &&
                 status.ack==execution::AckLevel::TransportAccepted);
        } else {
          assert(probe.bytes==3*fs::file_size(path) && !probe.fired);
          assert(status.ack==execution::AckLevel::DurableCommitted);
          assert(writer.apply_committed().ack==execution::AckLevel::BusinessApplied);
          const auto all=writer.validated_classified_prefix_cuts();
          assert(all && all->size()==kRecoveryCapacity+1 &&
                 all->back()==writer.validated_complete_prefix_cut());
        }
      }
      // The error was in verification, after the durable write. Reopen must
      // find the fill once, and continue the CRC from that recovered tail.
      execution::ExecutionIngressJournal next(
          path,stream,{},execution::IngressOpenMode::RecoverExisting);
      assert(next.healthy() && next.ledger().size()==1);
      assert(next.append_non_economic({2001,1,7,90,kRecoveryCapacity+2,0,0,1}).ack==
             execution::AckLevel::BusinessApplied);
      const auto all=next.validated_classified_prefix_cuts();
      assert(all && all->size()==kRecoveryCapacity+2 &&
             all->back()==next.validated_complete_prefix_cut());
    }
    execution::ExecutionIngressJournal recovered(
        longer_wal,stream,{},execution::IngressOpenMode::RecoverExisting);
    assert(recovered.healthy());
    std::uint64_t scanned_bytes{};
    struct stat info{};
    assert(::stat(longer_wal.c_str(),&info)==0 && info.st_size>65536);
    ObservedRead batch{info.st_dev,info.st_ino};
    observed_read=&batch;
    const auto cuts=recovered.validated_classified_prefix_cuts(&scanned_bytes);
    observed_read=nullptr;
    assert(batch.bytes==scanned_bytes && batch.calls==(batch.bytes+65535)/65536);
    assert(cuts && cuts->size()==kRecoveryCapacity &&
           cuts->front().sequence==1 &&
           cuts->back().sequence==kRecoveryCapacity &&
           scanned_bytes==fs::file_size(longer_wal));
    // Compare the independently scanned CRC at every boundary, including
    // the record split between two read buffers, to the replay index.
    for (const auto& cut:*cuts)
      assert(recovered.validated_classified_prefix_cut(cut.sequence)==cut);
    // Even an early cut requires the retained WAL image to match. Damage
    // either side of a block boundary and stop at the first differing block.
    const int fd=::open(longer_wal.c_str(),O_RDWR);
    assert(fd>=0);
    for (const auto offset:{off_t{65535},off_t{65536}}) {
      std::uint8_t saved{};
      assert(::pread(fd,&saved,1,offset)==1);
      const auto changed=static_cast<std::uint8_t>(saved^1);
      assert(::pwrite(fd,&changed,1,offset)==1 && ::fsync(fd)==0);
      ObservedRead probe{info.st_dev,info.st_ino};
      observed_read=&probe;
      assert(!recovered.validated_classified_prefix_cut(cuts->front().sequence));
      observed_read=nullptr;
      assert(probe.bytes==(offset==65535 ? 65536U : cuts->back().byte_size));
      assert(::pwrite(fd,&saved,1,offset)==1 && ::fsync(fd)==0);
      assert(recovered.validated_classified_prefix_cut(cuts->front().sequence)==cuts->front());
    }
    assert(::close(fd)==0);
    for (const auto offset:{off_t{0},off_t{65535},off_t{65536},info.st_size-1}) {
      ObservedRead failure{info.st_dev,info.st_ino,-1,offset};
      observed_read=&failure;
      assert(!recovered.validated_classified_prefix_cuts(&scanned_bytes));
      observed_read=nullptr;
      assert(failure.fired && scanned_bytes==std::uint64_t(offset));
    }
    assert(recovered.validated_classified_prefix_cuts()==cuts);
  }
  {
    // A policy marker extends the head without consuming a producer
    // sequence. Both lengths remain valid after a subsequent append.
    const auto path=dir/"extended-head.gtw";
    execution::IngressClassifiedPrefixCutV1 before{},after{};
    {
      execution::ExecutionIngressJournal writer(path,stream,{},
          execution::IngressOpenMode::CreateIfMissing,{},
          [](const execution::TradeReportV1&) { return true; });
      assert(writer.append_non_economic({1,1,7,90,1,1,1,1}).ack==
             execution::AckLevel::BusinessApplied);
      const auto prior=writer.validated_complete_prefix_cut();
      assert(prior && writer.enable_strict_trade_admission());
      const auto policy=writer.validated_complete_prefix_cut();
      assert(policy && policy->sequence==prior->sequence && policy->byte_size>prior->byte_size);
      before=*prior;
      after=*policy;
      assert(writer.append_non_economic({2,1,7,90,2,1,1,1}).ack==
             execution::AckLevel::BusinessApplied);
    }
    execution::ExecutionIngressJournal reader(path,stream,{},
        execution::IngressOpenMode::RecoverExisting);
    assert(reader.healthy() && reader.validates_complete_prefix_cut(before) &&
           reader.validates_complete_prefix_cut(after));
    const auto cuts=reader.validated_classified_prefix_cuts();
    assert(cuts && cuts->size()==2 && cuts->front()==before &&
           reader.validated_classified_prefix_cut(1)==before &&
           reader.validated_head_for_prefix(after)==cuts->back());
    after.crc32=before.crc32;
    assert(!reader.validates_complete_prefix_cut(after));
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
    struct stat info{};
    assert(::stat(strict_wal.c_str(),&info)==0 && info.st_size>0);
    ObservedRead late{info.st_dev,info.st_ino,-1,info.st_size-1};
    bool arm_late=false;
    execution::ExecutionIngressJournal changing(strict_wal,stream,{},
        execution::IngressOpenMode::RecoverExisting,{},
        [&](const execution::TradeReportV1&) {
          if (arm_late && ++checks==2) observed_read=&late;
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
    checks=0;
    arm_late=true;
    std::uint64_t bytes{};
    const auto after_callback=changing.validated_classified_prefix_cuts(&bytes);
    observed_read=nullptr;
    assert(!after_callback && late.fired && checks==2 &&
           bytes==2*static_cast<std::uint64_t>(info.st_size)-1);
    arm_late=false;
    assert(changing.validated_classified_prefix_cuts(&bytes) &&
           bytes==2*static_cast<std::uint64_t>(info.st_size));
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
