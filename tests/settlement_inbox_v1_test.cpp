#include <gtrader/execution_flow/source_manifest.hpp>
#include <gtrader/legacy_archive/durable_settlement_inbox_v1.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <array>
#include <cassert>
#include <cerrno>
#include <filesystem>
#include <fcntl.h>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace {

using gtrader::settlement::DurableSettlementInboxV1;
using gtrader::settlement::SettlementFactHandoffV1;
using gtrader::settlement::SettlementInboxOpenModeV1;
using gtrader::settlement::SettlementInboxStatusV1;
namespace fs=std::filesystem;
using CheckpointIdentity=std::array<std::uint64_t,2>;

void omit_correction_metadata(SettlementFactHandoffV1& handoff) {
  auto& token=const_cast<gtrader::positions::PositionSnapshotTokenV2&>(
      handoff.snapshot_token());
  for (auto& source:token.sources) {
    source.reconciled=false;
    source.correction_id=0;
    source.correction_device=0;
    source.correction_inode=0;
  }
}

void test_uncertain_sync(const fs::path& path,const CheckpointIdentity& identity,
                         const SettlementFactHandoffV1& earlier,
                         const SettlementFactHandoffV1& handoff,
                         unsigned sync_to_fail) {
  {
    unsigned count{};
    bool armed=false;
    DurableSettlementInboxV1 inbox(path,18,identity,
        SettlementInboxOpenModeV1::CreateNew,[&](int) {
      if (armed && ++count==sync_to_fail) return EIO;
      return 0;
    });
    assert(inbox.deliver(earlier).status==SettlementInboxStatusV1::Committed);
    armed=true;
    const auto result=inbox.deliver(handoff);
    assert(count==sync_to_fail && result.status==SettlementInboxStatusV1::Unavailable &&
           !result.checkpoint_cut && !inbox.latest_lines());
  }
  if (sync_to_fail==2) {
    const auto size=fs::file_size(path);
    DurableSettlementInboxV1 failed_reopen(path,18,identity,
        SettlementInboxOpenModeV1::RecoverExisting,[](int) { return EIO; });
    const auto result=failed_reopen.deliver(handoff);
    assert(result.status==SettlementInboxStatusV1::Unavailable &&
           !result.checkpoint_cut && !failed_reopen.latest_lines() &&
           fs::file_size(path)==size);
  }
  DurableSettlementInboxV1 inbox(path,18,identity);
  const auto result=inbox.deliver(handoff);
  const auto expected=sync_to_fail==1 ? SettlementInboxStatusV1::Committed :
                                      SettlementInboxStatusV1::Replay;
  assert(result.status==expected && result.checkpoint_cut==handoff.checkpoint_cut());
  const auto latest=inbox.latest_lines();
  assert(latest && latest->size()==handoff.lines().size());
  assert(inbox.deliver(earlier).status==SettlementInboxStatusV1::Replay);
}

void test_directory_sync(const fs::path& path,const CheckpointIdentity& identity,
                         const SettlementFactHandoffV1& handoff) {
  unsigned directory_calls{};
  for (const bool fail:{true,true,false}) {
    const auto mode=directory_calls ? SettlementInboxOpenModeV1::RecoverExisting :
                                      SettlementInboxOpenModeV1::CreateNew;
    DurableSettlementInboxV1 inbox(path,18,identity,mode,[&](int fd) {
      struct stat entry{};
      assert(::fstat(fd,&entry)==0);
      if (!S_ISDIR(entry.st_mode)) return 0;
      ++directory_calls;
      return fail ? EIO : 0;
    });
    const auto result=inbox.deliver(handoff);
    if (fail) {
      assert(result.status==SettlementInboxStatusV1::Unavailable &&
             !result.checkpoint_cut);
    } else {
      assert(result.status==SettlementInboxStatusV1::Committed &&
             result.checkpoint_cut==handoff.checkpoint_cut());
    }
  }
  assert(directory_calls==3);
}

void test_named_replacement(const fs::path& path,const CheckpointIdentity& identity,
                            const SettlementFactHandoffV1& handoff) {
  const auto detached=path.parent_path()/"detached.gsi";
  bool armed=false;
  {
    DurableSettlementInboxV1 inbox(path,18,identity,
        SettlementInboxOpenModeV1::CreateNew,[&](int) {
      if (armed) {
        fs::rename(path,detached);
        assert(fs::copy_file(detached,path));
        armed=false;
      }
      return 0;
    });
    armed=true;
    const auto result=inbox.deliver(handoff);
    assert(!armed && result.status==SettlementInboxStatusV1::Unavailable &&
           !result.checkpoint_cut && !inbox.latest_lines());
  }
  fs::rename(detached,path);
  DurableSettlementInboxV1 inbox(path,18,identity);
  assert(inbox.deliver(handoff).status==SettlementInboxStatusV1::Committed);
}

void test_corrupt_header(const fs::path& broken,const CheckpointIdentity& identity,
                         const SettlementFactHandoffV1& handoff,bool tail) {
  {
    DurableSettlementInboxV1 inbox(broken,18,identity,
        SettlementInboxOpenModeV1::CreateNew);
    assert(inbox.deliver(handoff).status==SettlementInboxStatusV1::Committed);
  }
  const auto size=fs::file_size(broken);
  const int fd=::open(broken.c_str(),O_RDWR|O_CLOEXEC);
  assert(fd>=0);
  if (tail) {
    // Invalid magic in a short suffix is corruption rather than an interrupted
    // writer's prefix.
    const std::uint8_t bad=0xff;
    assert(::pwrite(fd,&bad,1,static_cast<off_t>(size))==1);
  } else {
    // Flip a high length byte while retaining the original header checksum.
    constexpr off_t length_byte=8*8+8+2;
    std::uint8_t length{};
    assert(::pread(fd,&length,1,length_byte)==1);
    length^=0x20;
    assert(::pwrite(fd,&length,1,length_byte)==1);
  }
  assert(::fsync(fd)==0 && ::close(fd)==0);
  DurableSettlementInboxV1 inbox(broken,18,identity);
  const auto result=inbox.deliver(handoff);
  assert(result.status==SettlementInboxStatusV1::Unavailable &&
         !result.checkpoint_cut && !inbox.latest_lines() &&
         fs::file_size(broken)==size+(tail ? 1 : 0));
}

enum class CorrectionScenario { SuccessorReplace, LegacyReplace, SuccessorReverse };

void test_delivery_round_trip(const fs::path& dir,CorrectionScenario scenario) {
  using namespace gtrader;
  const bool legacy_tail=scenario==CorrectionScenario::LegacyReplace;
  const bool reverse=scenario==CorrectionScenario::SuccessorReverse;
  assert(fs::create_directory(dir));
  const execution::IngressStreamV1 original_stream{1,90,7,42};
  const execution::IngressStreamV1 successor_stream{1,90,7,43};
  const auto correction_stream=legacy_tail ? original_stream : successor_stream;
  {
    execution::ExecutionIngressJournal original(dir/"original.gtw",original_stream);
    execution::ExecutionIngressJournal successor(dir/"successor.gtw",
        successor_stream);
    execution_flow::DurableIngressSourceRegistry registry(dir/"sources.gts");
    assert(registry.register_source(original) && registry.register_source(successor));
    const auto manifest=execution_flow::DurableSourceManifestV1::publish(
        dir/"sources.gtm",1,registry,{original_stream,successor_stream});
    assert(manifest);
    oms::DurableReservationLedger oms(dir/"orders.omj");
    assert(oms.add({1,901,1,10,7,99,4,contracts::Side::Buy})==oms::Status::Ok);
    assert(oms.reserve_external(91,1,901,1,801,4)==oms::Status::Ok);
    const execution::TradeReportV1 fill{
        {700,1,7,90,1,800,700,1},500,901,1,10,4001,7,99,
        contracts::Side::Buy,4,90};
    assert(original.append(fill).ack==execution::AckLevel::BusinessApplied);
    assert(oms.apply_external_fill_v2(92,1,7,4001,801,500,4)==oms::Status::Ok);
    positions::DurablePositionCheckpointV2 position(dir/"position.gpc2",77);
    const std::vector<const execution::ExecutionIngressJournal*> sources{
        &original,&successor};
    assert(position.capture(1,*manifest,registry,oms,{},sources,{}));
    const auto initial=settlement::SettlementFactHandoffV1::read(
        *manifest,registry,oms,position,{},sources,{});
    assert(initial && initial->lines().size()==1);
    const std::array<std::uint64_t,2> checkpoint_identity{
        initial->checkpoint_cut()[0],initial->checkpoint_cut()[1]};
    const auto inbox_path=dir/"received.gsi";
    {
      DurableSettlementInboxV1 inbox(inbox_path,18,checkpoint_identity,
          SettlementInboxOpenModeV1::CreateNew);
      const auto first=inbox.deliver(*initial);
      assert(first.status==settlement::SettlementInboxStatusV1::Committed &&
             first.checkpoint_cut==initial->checkpoint_cut());
      const auto accepted_size=fs::file_size(inbox_path);
      const auto duplicate=inbox.deliver(*initial);
      assert(duplicate.status==settlement::SettlementInboxStatusV1::Replay &&
             duplicate.checkpoint_cut==first.checkpoint_cut &&
             fs::file_size(inbox_path)==accepted_size);
      auto inconsistent=*initial;
      auto& forged=const_cast<settlement::SettlementExecutionLineV1&>(
          inconsistent.lines().front());
      ++forged.original.envelope.correlation_id;
      const auto rejected=inbox.deliver(inconsistent);
      assert(rejected.status==SettlementInboxStatusV1::Conflict &&
             !rejected.checkpoint_cut && fs::file_size(inbox_path)==accepted_size);
    }

    execution::ExecutionCorrectionV2 replace{
        701,1,7,90,correction_stream.epoch,legacy_tail ? 2U : 1U,
        900,700,{1,7,4001,500},0,1,
        reverse ? execution::CorrectionKindV2::Reverse :
                  execution::CorrectionKindV2::Replace};
    replace.source_key={1,90,7,correction_stream.epoch,701};
    replace.target_source_key={1,90,7,42,700};
    if (!reverse) replace.replacement=contracts::ReplacementTradeV2{
        10,99,contracts::Side::Buy,901,1,4,101};
    auto& correction_source=legacy_tail ? original : successor;
    assert(correction_source.commit_raw_correction(replace).ack==
           execution::AckLevel::DurableCommitted);
    const auto correction_path=dir/"correction.gtc";
    const auto recovery_path=dir/"recovery.gtr";
    execution::CorrectionFileIdentityV2 correction_identity{};
    {
      execution::DurableCorrectionJournalV2 writer(correction_path);
      assert(writer.commit(replace)==execution::CorrectionStatusV2::DurableCommitted);
      assert(writer.file_identity());
      correction_identity=*writer.file_identity();
    }
    execution::DurableCorrectionJournalV2 correction(correction_path,
        execution::CorrectionJournalOpenModeV2::RecoverExisting,
        correction_identity);
    const auto binding=execution_flow::bind_correction_file(
        {replace.target,replace.target_source_key,replace.source_key,900,93},
        correction);
    assert(binding);
    execution_flow::DurableCorrectionRecoveryV2 recovery(recovery_path,*binding);
    assert(recovery.reconcile(original,correction_source,correction,oms)==
           execution_flow::CorrectionFlowStatusV2::Applied);
    if (legacy_tail) {
      assert(correction_source.last_classified_sequence()==1 &&
             correction_source.last_durable_sequence()==2);
    } else {
      assert(correction_source.classify_raw_correction(replace,correction)==
             execution::RawCorrectionClassificationStatusV1::Classified);
    }
    const std::vector<positions::CorrectionSourceLocationV2> locations{
        {correction_stream,correction_path,recovery_path}};
    const std::vector<positions::OpenedCorrectionSourceV2> opened{
        {correction_stream,&correction,&recovery}};
    assert(position.capture(1,*manifest,registry,oms,locations,sources,opened));
    const auto corrected=settlement::SettlementFactHandoffV1::read(
        *manifest,registry,oms,position,locations,sources,opened);
    assert(corrected && corrected->checkpoint_cut()[2]>
                        initial->checkpoint_cut()[2]);
    {
      settlement::DurableSettlementInboxV1 inbox(inbox_path,18,checkpoint_identity);
      assert(inbox.deliver(*initial).status==settlement::SettlementInboxStatusV1::Replay);
      auto altered=*corrected;
      auto& altered_line=const_cast<settlement::SettlementExecutionLineV1&>(
          altered.lines().front());
      ++altered_line.original.envelope.causation_id;
      const auto prior_size=fs::file_size(inbox_path);
      assert(inbox.deliver(altered).status==SettlementInboxStatusV1::Conflict &&
             fs::file_size(inbox_path)==prior_size);
      if (scenario==CorrectionScenario::SuccessorReplace) {
        auto missing_original=*corrected;
        omit_correction_metadata(missing_original);
        auto& token=const_cast<positions::PositionSnapshotTokenV2&>(
            missing_original.snapshot_token());
        for (auto& source:token.sources) source.fact_count=0;
        auto& lines=const_cast<std::vector<settlement::SettlementExecutionLineV1>&>(
            missing_original.lines());
        lines.clear();
        assert(inbox.deliver(missing_original).status==SettlementInboxStatusV1::Conflict &&
               fs::file_size(inbox_path)==prior_size);
      }
      const auto accepted=inbox.deliver(*corrected);
      assert(accepted.status==settlement::SettlementInboxStatusV1::Committed &&
             accepted.checkpoint_cut==corrected->checkpoint_cut());
      assert(inbox.deliver(*initial).status==settlement::SettlementInboxStatusV1::Replay);
    }
    {
      settlement::DurableSettlementInboxV1 inbox(inbox_path,18,checkpoint_identity);
      const auto latest=inbox.latest_lines();
      assert(latest && latest->size()==1);
      const auto& line=latest->front();
      assert(line.original.execution_id==500 && line.original.price_ticks==90 &&
             line.correction && line.correction->correction_id==900);
      if (reverse) {
        assert(line.effective_lots==0 && !line.effective_price_ticks);
      } else {
        assert(line.effective_lots==4 && line.effective_price_ticks==101);
      }
      assert(inbox.deliver(*corrected).status==settlement::SettlementInboxStatusV1::Replay);
    }
    if (scenario!=CorrectionScenario::SuccessorReplace) return;
    {
      assert(oms.add({1,902,1,10,7,99,4,contracts::Side::Buy})==oms::Status::Ok);
      assert(position.capture(1,*manifest,registry,oms,locations,sources,opened));
      auto newer=settlement::SettlementFactHandoffV1::read(
          *manifest,registry,oms,position,locations,sources,opened);
      assert(newer && newer->checkpoint_cut()[2]>corrected->checkpoint_cut()[2]);
      auto missing_correction=*newer;
      omit_correction_metadata(missing_correction);
      auto& line=const_cast<settlement::SettlementExecutionLineV1&>(
          missing_correction.lines().front());
      line.correction.reset();
      line.effective_price_ticks=line.original.price_ticks;
      DurableSettlementInboxV1 inbox(inbox_path,18,checkpoint_identity);
      const auto prior_size=fs::file_size(inbox_path);
      assert(inbox.deliver(missing_correction).status==SettlementInboxStatusV1::Conflict &&
             fs::file_size(inbox_path)==prior_size);
      const auto latest=inbox.latest_lines();
      assert(latest && latest->front().correction &&
             latest->front().effective_price_ticks==101);
    }

    {
      DurableSettlementInboxV1 wrong_consumer(inbox_path,19,checkpoint_identity);
      assert(wrong_consumer.deliver(*initial).status==SettlementInboxStatusV1::Unavailable);
      DurableSettlementInboxV1 recovered(inbox_path,18,checkpoint_identity);
      assert(recovered.deliver(*initial).status==SettlementInboxStatusV1::Replay);
      DurableSettlementInboxV1 locked(inbox_path,18,checkpoint_identity);
      assert(locked.deliver(*initial).status==SettlementInboxStatusV1::Unavailable);
    }
    {
      DurableSettlementInboxV1 newest(dir/"newest.gsi",18,checkpoint_identity,
          SettlementInboxOpenModeV1::CreateNew);
      assert(newest.deliver(*corrected).status==SettlementInboxStatusV1::Committed);
      const auto size=fs::file_size(dir/"newest.gsi");
      assert(newest.deliver(*initial).status==SettlementInboxStatusV1::Conflict &&
             fs::file_size(dir/"newest.gsi")==size);
    }
    const auto copied=dir/"copied.gsi";
    assert(fs::copy_file(inbox_path,copied));
    {
      DurableSettlementInboxV1 foreign_inode(copied,18,checkpoint_identity);
      assert(foreign_inode.deliver(*initial).status==SettlementInboxStatusV1::Unavailable);
    }
    const auto missing_history=dir/"lost.gsi";
    {
      DurableSettlementInboxV1 wrote(missing_history,18,checkpoint_identity,
          SettlementInboxOpenModeV1::CreateNew);
      assert(wrote.deliver(*initial).status==SettlementInboxStatusV1::Committed);
    }
    fs::resize_file(missing_history,0);
    {
      DurableSettlementInboxV1 lost(missing_history,18,checkpoint_identity);
      assert(lost.deliver(*initial).status==SettlementInboxStatusV1::Unavailable &&
             fs::file_size(missing_history)==0);
    }
    {
      const auto missing=dir/"missing.gsi";
      DurableSettlementInboxV1 absent(missing,18,checkpoint_identity);
      assert(absent.deliver(*initial).status==SettlementInboxStatusV1::Unavailable &&
             !fs::exists(missing));
    }
    test_uncertain_sync(dir/"prepared.gsi",checkpoint_identity,*initial,*corrected,1);
    test_uncertain_sync(dir/"marked.gsi",checkpoint_identity,*initial,*corrected,2);
    test_directory_sync(dir/"directory.gsi",checkpoint_identity,*initial);
    test_named_replacement(dir/"replacement.gsi",checkpoint_identity,*initial);
    test_corrupt_header(dir/"bad-length.gsi",checkpoint_identity,*initial,false);
    test_corrupt_header(dir/"bad-tail.gsi",checkpoint_identity,*initial,true);
    {
      const auto throwing_path=dir/"throwing-hook.gsi";
      DurableSettlementInboxV1 interrupted(throwing_path,18,checkpoint_identity,
          SettlementInboxOpenModeV1::CreateNew,[](int) -> int {
            throw std::runtime_error("Injected sync callback failure");
          });
      assert(interrupted.deliver(*initial).status==SettlementInboxStatusV1::Unavailable);
      DurableSettlementInboxV1 recovered(throwing_path,18,checkpoint_identity);
      assert(recovered.deliver(*initial).status==SettlementInboxStatusV1::Committed);
    }
    {
      const auto callback_path=dir/"callback.gsi";
      auto delivery=*initial;
      bool armed=false;
      {
        DurableSettlementInboxV1 inbox(callback_path,18,checkpoint_identity,
            SettlementInboxOpenModeV1::CreateNew,[&](int) {
              if (armed) {
                delivery=*corrected;
                armed=false;
              }
              return 0;
            });
        armed=true;
        const auto result=inbox.deliver(delivery);
        assert(result.status==SettlementInboxStatusV1::Committed &&
               result.checkpoint_cut==initial->checkpoint_cut() && !armed);
        const auto latest=inbox.latest_lines();
        assert(latest && latest->size()==1 && !latest->front().correction);
      }
      DurableSettlementInboxV1 reopened(callback_path,18,checkpoint_identity);
      const auto latest=reopened.latest_lines();
      assert(latest && latest->size()==1 && !latest->front().correction);
    }
  }
}

} // namespace

int main() {
  std::string pattern="/tmp/gtrader-settlement-inbox-XXXXXX";
  assert(::mkdtemp(pattern.data()));
  const fs::path dir(pattern);
  test_delivery_round_trip(dir/"current",CorrectionScenario::SuccessorReplace);
  test_delivery_round_trip(dir/"legacy",CorrectionScenario::LegacyReplace);
  test_delivery_round_trip(dir/"reverse",CorrectionScenario::SuccessorReverse);
  fs::remove_all(dir);
}
