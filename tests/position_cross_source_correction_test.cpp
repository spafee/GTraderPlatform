#include <gtrader/execution_flow/source_manifest.hpp>
#include <gtrader/positions/position_delta_projection.hpp>
#include <gtrader/positions/position_delta_projection_v2.hpp>
#include <gtrader/positions/durable_position_checkpoint_v2.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <array>
#include <cerrno>
#include <filesystem>
#include <functional>
#include <fcntl.h>
#include <memory>
#include <string>
#include <unistd.h>
#include <vector>

void test_position_rechecks_v8_admission_after_recovery() {
  using namespace gtrader;
  using namespace execution;
  std::string pattern="/tmp/gtrader-position-v8-admission-XXXXXX";
  assert(::mkdtemp(pattern.data()));
  const std::filesystem::path dir(pattern);
  const IngressStreamV1 stream{1,90,7,42};
  const TradeReportV1 trade{{800,1,7,90,1,80,81,1},501,902,1,10,4002,7,99,
      contracts::Side::Buy,2,110};
  bool authorized=true;
  const auto admit=[&](const TradeReportV1& candidate) {
    return authorized && candidate.execution_id==trade.execution_id;
  };
  {
    ExecutionIngressJournal writer(dir/"source.gtw",stream,{},
        IngressOpenMode::CreateIfMissing,{},admit);
    assert(writer.enable_strict_trade_admission());
    assert(writer.commit_raw_trade(trade).status==IngressAppendStatus::RawDurable);
    assert(writer.classify_raw_trade().ack==AckLevel::BusinessApplied);
  }
  ExecutionIngressJournal recovered(dir/"source.gtw",stream,{},
      IngressOpenMode::RecoverExisting,{},admit);
  assert(recovered.healthy() && recovered.ledger().size()==1);
  execution_flow::DurableIngressSourceRegistry registry(dir/"sources.gts");
  assert(registry.register_source(recovered));
  const auto manifest=execution_flow::DurableSourceManifestV1::publish(
      dir/"sources.gtm",1,registry,{stream});
  assert(manifest);
  oms::DurableReservationLedger oms(dir/"orders.omj");
  const auto project_v2=[&] {
    return positions::PositionDeltaProjectionV2::rebuild_opened(
        *manifest,registry,oms,{}, {&recovered});
  };
  assert(positions::PositionDeltaProjectionV1::rebuild(recovered).has_value());
  assert(project_v2().has_value());
  authorized=false;
  assert(!recovered.validated_wal_cut());
  assert(!recovered.validated_complete_prefix_cut());
  assert(!positions::PositionDeltaProjectionV1::rebuild(recovered));
  assert(!project_v2());
  std::filesystem::remove_all(dir);
}

void test_position_rejects_source_changes_during_final_verification() {
  using namespace gtrader;
  using namespace execution;
  std::string pattern="/tmp/gtrader-position-source-cut-XXXXXX";
  assert(::mkdtemp(pattern.data()));
  const std::filesystem::path dir(pattern);
  const IngressStreamV1 original_stream{1,90,7,42};
  const IngressStreamV1 reconciled_stream{1,91,7,43};
  const TradeReportV1 trade{{800,1,7,91,1,80,81,1},501,902,1,10,4002,7,99,
      contracts::Side::Buy,2,110};
  const auto path=dir/"reconciled.gtw";
  ExecutionIngressJournal original(dir/"original.gtw",original_stream);
  execution_flow::DurableIngressSourceRegistry registry(dir/"registry.gts");
  assert(registry.register_source(original));
  assert(original.append_non_economic({700,1,7,90,1,70,71,1}).ack==
         AckLevel::BusinessApplied);
  {
    ExecutionIngressJournal raw(path,reconciled_stream,{},
        IngressOpenMode::CreateIfMissing,{},
        [](const TradeReportV1&) { return false; });
    assert(registry.register_source(raw));
    assert(raw.commit_raw_trade(trade).status==IngressAppendStatus::RawDurable);
  }
  const auto manifest=execution_flow::DurableSourceManifestV1::publish(
      dir/"manifest.gtm",1,registry,{original_stream,reconciled_stream});
  assert(manifest);
  oms::DurableReservationLedger oms(dir/"orders.omj");
  unsigned calls=0;
  unsigned invoke_at=0;
  std::function<void()> change;
  const auto verifier=[&](const TradeReportV1& candidate,
                          const IngressReconciliationWitnessV1& witness) {
    if (++calls==invoke_at && change) change();
    using Verification=IngressReconciliationVerificationV1;
    if (candidate.execution_id!=trade.execution_id ||
        witness.authority_bytes!=std::vector<std::uint8_t>{1})
      return Verification(false);
    return Verification::for_external_reservation(801);
  };
  {
    ExecutionIngressJournal pending(path,reconciled_stream,{},
        IngressOpenMode::RecoverExisting,{},{},verifier);
    const auto cut=pending.validated_unclassified_raw_cut();
    assert(cut && pending.reconcile_unclassified_raw({1,*cut,{1}}).status==
           IngressAppendStatus::ReconciliationCommitted);
  }
  ExecutionIngressJournal reconciled(path,reconciled_stream,{},
      IngressOpenMode::RecoverExisting,{},{},verifier);
  const auto project=[&] {
    return positions::PositionDeltaProjectionV2::rebuild_opened(
        *manifest,registry,oms,{}, {&original,&reconciled});
  };
  calls=0;
  const auto before=project();
  assert(before && before->snapshot_token() && calls>=2);
  invoke_at=calls;
  calls=0;
  change=[&] {
    assert(original.append_non_economic({701,1,7,90,2,71,72,1}).ack==
           AckLevel::BusinessApplied);
  };
  assert(!project() && original.last_durable_sequence()==2);
  calls=0;
  change=[&] {
    assert(oms.add({1,903,1,10,7,99,4,contracts::Side::Buy})==oms::Status::Ok);
  };
  assert(!project() && oms.snapshot(1,903));
  change={};
  const auto after=project();
  assert(after && after->snapshot_token() &&
         after->snapshot_token()->sources.front().durable_sequence==2 &&
         after->delta_lots(1,10,99)==2);

  const auto project_v1=[&] {
    return positions::PositionDeltaProjectionV1::rebuild(
        {std::cref(original),std::cref(reconciled)});
  };
  calls=0;
  const auto before_v1=project_v1();
  assert(before_v1 && before_v1->delta_lots(1,10,99)==2 && calls>0);
  invoke_at=calls;
  calls=0;
  change=[&] {
    const TradeReportV1 late{{702,1,7,90,3,72,73,1},502,903,1,10,4001,7,99,
        contracts::Side::Buy,3,115};
    assert(original.append(late).ack==AckLevel::BusinessApplied);
  };
  const auto stale_v1=project_v1();
  assert(original.last_classified_sequence()==3 && !stale_v1);
  change={};
  const auto after_v1=project_v1();
  assert(after_v1 && after_v1->delta_lots(1,10,99)==5 &&
         after_v1->source_cursors().front().last_classified_sequence==3);

  const TradeReportV1 pending_fill{{703,1,7,90,4,73,74,1},503,904,1,10,
      4001,7,99,contracts::Side::Buy,4,120};
  assert(original.commit_durable(pending_fill).ack==AckLevel::DurableCommitted);
  const auto durable_cut=original.validated_wal_cut();
  assert(durable_cut);
  calls=0;
  const auto partial_v1=project_v1();
  assert(partial_v1 && partial_v1->delta_lots(1,10,99)==5 && calls>0);
  invoke_at=calls;
  calls=0;
  change=[&] {
    assert(original.apply_committed().ack==AckLevel::BusinessApplied);
  };
  const auto unclassified_v1=project_v1();
  assert(original.last_classified_sequence()==4 && !unclassified_v1 &&
         original.validated_wal_cut()==durable_cut);
  change={};
  const auto classified_v1=project_v1();
  assert(classified_v1 && classified_v1->delta_lots(1,10,99)==9 &&
         classified_v1->source_cursors().front().last_classified_sequence==4);

  ExecutionCorrectionV2 gap{704,1,7,90,42,5,901,703,{1,7,4001,503},
      0,1,CorrectionKindV2::Reverse};
  gap.source_key={1,90,7,42,704};
  gap.target_source_key={1,90,7,42,703};
  assert(original.commit_raw_correction(gap).ack==AckLevel::DurableCommitted);
  const TradeReportV1 later_fill{{705,1,7,90,6,75,76,1},504,905,1,10,
      4001,7,99,contracts::Side::Buy,5,125};
  assert(original.commit_durable(later_fill).ack==AckLevel::DurableCommitted);
  const auto gap_cut=original.validated_wal_cut();
  assert(gap_cut);
  calls=0;
  const auto before_gap_change=project_v1();
  assert(before_gap_change && before_gap_change->delta_lots(1,10,99)==9 &&
         calls>0);
  invoke_at=calls;
  calls=0;
  change=[&] {
    assert(original.apply_committed().ack==AckLevel::BusinessApplied);
  };
  const auto stale_after_gap=project_v1();
  assert(original.last_classified_sequence()==4 &&
         original.validated_wal_cut()==gap_cut && !stale_after_gap);
  change={};
  const auto after_gap_change=project_v1();
  assert(after_gap_change && after_gap_change->delta_lots(1,10,99)==14 &&
         after_gap_change->source_cursors().front().last_classified_sequence==4);

  const auto gtc_path=dir/"correction.gtc";
  const auto gtr_path=dir/"recovery.gtr";
  auto corrections=std::make_unique<DurableCorrectionJournalV2>(gtc_path);
  const auto project_one=[&] {
    return positions::PositionDeltaProjectionV2::rebuild(
        reconciled,*corrections,oms);
  };
  calls=0;
  assert(project_one());
  invoke_at=calls;
  calls=0;
  change=[&] {
    assert(oms.add({1,904,1,10,7,99,4,contracts::Side::Buy})==oms::Status::Ok);
  };
  assert(!project_one() && oms.snapshot(1,904));
  change={};
  const auto updated=project_one();
  assert(updated && updated->delta_lots(1,10,99)==2);

  assert(oms.add({1,902,1,10,7,99,2,contracts::Side::Buy})==oms::Status::Ok);
  assert(oms.reserve_external(91,1,902,1,801,2)==oms::Status::Ok);
  assert(oms.apply_external_fill_v2(92,1,7,4002,801,501,2)==oms::Status::Ok);
  const ExecutionTargetKeyV2 target{1,7,4002,501};
  const SourceEventKeyV2 original_key{1,91,7,43,800};
  const SourceEventKeyV2 correction_key{1,91,7,43,801};
  ExecutionCorrectionV2 reverse{
      801,1,7,91,43,2,900,800,target,0,1,CorrectionKindV2::Reverse};
  reverse.source_key=correction_key;
  reverse.target_source_key=original_key;
  const auto binding=execution_flow::bind_correction_file(
      {target,original_key,correction_key,900,93},*corrections);
  assert(binding);
  execution_flow::DurableCorrectionRecoveryV2 checkpoint(gtr_path,*binding);
  assert(reconciled.commit_raw_correction(reverse).ack==AckLevel::DurableCommitted);
  assert(corrections->commit(reverse)==CorrectionStatusV2::DurableCommitted);
  corrections.reset();
  corrections=std::make_unique<DurableCorrectionJournalV2>(gtc_path,
      CorrectionJournalOpenModeV2::RecoverExisting,binding->correction_file);
  assert(checkpoint.reconcile(reconciled,*corrections,oms)==
         execution_flow::CorrectionFlowStatusV2::Applied);
  const auto project_correction=[&] {
    return positions::PositionDeltaProjectionV2::rebuild(
        reconciled,*corrections,oms,checkpoint);
  };
  calls=0;
  const auto reversed=project_correction();
  assert(reversed && reversed->delta_lots(1,10,99)==0);
  invoke_at=calls;
  const int fd=::open(gtr_path.c_str(),O_RDWR);
  const auto marker_byte=static_cast<off_t>(std::filesystem::file_size(gtr_path)-1);
  std::uint8_t saved{};
  assert(fd>=0 && ::pread(fd,&saved,1,marker_byte)==1);
  const auto damaged=static_cast<std::uint8_t>(saved^1U);
  calls=0;
  change=[&] {
    assert(::pwrite(fd,&damaged,1,marker_byte)==1 && ::fsync(fd)==0);
  };
  assert(!project_correction());
  assert(calls==invoke_at);
  change={};
  assert(::pwrite(fd,&saved,1,marker_byte)==1 && ::fsync(fd)==0 &&
         ::close(fd)==0);
  assert(project_correction());
  std::filesystem::remove_all(dir);
}

int main() {
  test_position_rechecks_v8_admission_after_recovery();
  test_position_rejects_source_changes_during_final_verification();
  using namespace gtrader;
  namespace fs=std::filesystem;
  std::string pattern="/tmp/gtrader-position-cross-source-XXXXXX";
  assert(::mkdtemp(pattern.data()));
  const fs::path dir(pattern);
  const auto old_path=dir/"old.gtw", next_path=dir/"next.gtw";
  const auto gtc_path=dir/"next.gtc", gtr_path=dir/"next.gtr";
  const auto oms_path=dir/"oms.omj", registry_path=dir/"registry.gts";
  const auto manifest_path=dir/"manifest.gtm";
  const auto consumer_path=dir/"position.gpc2";
  const execution::IngressStreamV1 old_stream{1,90,7,42};
  const execution::IngressStreamV1 next_stream{1,90,7,43};
  const execution::ExecutionTargetKeyV2 target{1,7,4001,500};
  const execution::SourceEventKeyV2 original_key{1,90,7,42,700};
  const execution::SourceEventKeyV2 correction_key{1,90,7,43,801};
  execution::ExecutionCorrectionV2 reverse{
      801,1,7,90,43,2,900,700,target,0,1,
      execution::CorrectionKindV2::Reverse};
  reverse.source_key=correction_key;
  reverse.target_source_key=original_key;
  {
    execution::ExecutionIngressJournal original(old_path,old_stream);
    execution::ExecutionIngressJournal next(next_path,next_stream);
    auto corrections=std::make_unique<execution::DurableCorrectionJournalV2>(
        gtc_path);
    oms::DurableReservationLedger oms(oms_path);
    execution_flow::DurableIngressSourceRegistry registry(registry_path);
    assert(original.healthy() && next.healthy() && corrections->healthy());
    assert(registry.register_source(original) && registry.register_source(next));
    assert(execution_flow::DurableSourceManifestV1::publish(
        manifest_path,1,registry,{old_stream,next_stream}));
    const execution_flow::CorrectionBindingV2 binding{
        target,original_key,correction_key,900,93};
    const auto bound=execution_flow::bind_correction_file(binding,*corrections);
    assert(bound);
    execution_flow::DurableCorrectionRecoveryV2 checkpoint(gtr_path,*bound);
    const execution::TradeReportV1 original_fill{
        {700,1,7,90,10,800,700,1},500,901,1,10,4001,7,99,
        contracts::Side::Buy,4,100};
    const execution::TradeReportV1 next_fill{
        {800,1,7,90,1,800,700,1},501,902,1,20,4002,7,99,
        contracts::Side::Sell,2,100};
    assert(oms.add({1,901,1,10,7,99,4,contracts::Side::Buy})==
           oms::Status::Ok);
    assert(oms.reserve_external(91,1,901,1,801,4)==oms::Status::Ok);
    assert(oms.apply_external_fill_v2(92,1,7,4001,801,500,4)==
           oms::Status::Ok);
    assert(original.append(original_fill).ack==
           execution::AckLevel::BusinessApplied);
    assert(next.append(next_fill).ack==execution::AckLevel::BusinessApplied);
    assert(next.commit_raw_correction(reverse).ack==
           execution::AckLevel::DurableCommitted);
    assert(corrections->commit(reverse)==
           execution::CorrectionStatusV2::DurableCommitted);
    corrections.reset();
    corrections=std::make_unique<execution::DurableCorrectionJournalV2>(
        gtc_path,execution::CorrectionJournalOpenModeV2::RecoverExisting,
        checkpoint.binding().correction_file);
    assert(corrections->healthy());
    assert(checkpoint.reconcile(original,next,*corrections,oms)==
           execution_flow::CorrectionFlowStatusV2::Applied);
  }
  const positions::CorrectionSourceLocationV2 location{
      next_stream,gtc_path,gtr_path};
  std::uintmax_t first_checkpoint_size{};
  {
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover(
        manifest_path);
    oms::DurableReservationLedger oms(oms_path);
    assert(registry.healthy() && manifest && oms.healthy());
    assert(!positions::PositionDeltaProjectionV2::rebuild(
        *manifest,registry,oms,{location}));
  }
  {
    execution_flow::DurableCorrectionRecoveryV2 checkpoint(gtr_path);
    execution::DurableCorrectionJournalV2 corrections(
        gtc_path,execution::CorrectionJournalOpenModeV2::RecoverExisting,
        checkpoint.binding().correction_file);
    execution::ExecutionIngressJournal next(
        next_path,next_stream,{},execution::IngressOpenMode::RecoverExisting);
    assert(checkpoint.checkpointed() && corrections.healthy() && next.healthy());
    assert(next.classify_raw_correction(reverse,corrections)==
           execution::RawCorrectionClassificationStatusV1::Classified);
  }
  {
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover(
        manifest_path);
    oms::DurableReservationLedger oms(oms_path);
    assert(registry.healthy() && manifest && oms.healthy());
    const auto projected=positions::PositionDeltaProjectionV2::rebuild(
        *manifest,registry,oms,{location});
    assert(projected);
    assert(projected->delta_lots(1,10,99)==0);
    assert(projected->delta_lots(1,20,99)==-2);
    assert(projected->snapshot_token());
    assert(projected->snapshot_token()->sources.size()==2);
    assert(projected->snapshot_token()->sources[1].correction_id==900);
    assert(projected->snapshot_token()->sources[1].reconciled);
    positions::DurablePositionCheckpointV2 consumer(consumer_path,77);
    assert(consumer.healthy());
    assert(consumer.capture(1,*manifest,registry,oms,{location}));
    assert(consumer.verify(*manifest,registry,oms,{location}));
    const auto consumer_cut=consumer.validated_checkpoint_file_cut();
    assert(consumer_cut && (*consumer_cut)[2]==fs::file_size(consumer_path));
    first_checkpoint_size=fs::file_size(consumer_path);
    assert(!positions::PositionDeltaProjectionV2::rebuild(
        *manifest,registry,oms,{}));
    assert(!positions::PositionDeltaProjectionV2::rebuild(
        *manifest,registry,oms,{location,location}));
    for (const auto& path:{old_path,gtc_path,gtr_path}) {
      const auto saved=path.string()+".saved";
      fs::rename(path,saved);
      assert(!consumer.verify(*manifest,registry,oms,{location}));
      assert(!positions::PositionDeltaProjectionV2::rebuild(
          *manifest,registry,oms,{location}));
      fs::rename(saved,path);
    }
    const auto saved=gtc_path.string()+".saved";
    fs::rename(gtc_path,saved);
    fs::copy_file(saved,gtc_path);
    assert(!consumer.verify(*manifest,registry,oms,{location}));
    assert(!positions::PositionDeltaProjectionV2::rebuild(
        *manifest,registry,oms,{location}));
    fs::remove(gtc_path);
    fs::rename(saved,gtc_path);
    assert(consumer.verify(*manifest,registry,oms,{location}));
  }
  {
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover(
        manifest_path);
    oms::DurableReservationLedger oms(oms_path);
    positions::DurablePositionCheckpointV2 recovered(
        consumer_path,77,
        positions::PositionCheckpointOpenModeV2::RecoverExisting);
    assert(registry.healthy() && manifest && oms.healthy() &&
           recovered.healthy());
    assert(recovered.verify(*manifest,registry,oms,{location}));
    execution::ExecutionIngressJournal old_source(
        old_path,old_stream,{},execution::IngressOpenMode::RecoverExisting);
    execution::ExecutionIngressJournal next_source(
        next_path,next_stream,{},execution::IngressOpenMode::RecoverExisting);
    execution_flow::DurableCorrectionRecoveryV2 checkpoint(gtr_path);
    execution::DurableCorrectionJournalV2 observed(
        gtc_path,execution::CorrectionJournalOpenModeV2::RecoverExisting,
        checkpoint.binding().correction_file);
    const std::vector<const execution::ExecutionIngressJournal*> sources{
        &old_source,&next_source};
    const std::vector<positions::OpenedCorrectionSourceV2> opened{
        {next_stream,&observed,&checkpoint}};
    assert(old_source.healthy() && next_source.healthy() &&
           checkpoint.checkpointed() && observed.healthy());
    assert(recovered.verify(*manifest,registry,oms,{location},sources,opened));
    const auto projection=positions::PositionDeltaProjectionV2::rebuild_opened(
        *manifest,registry,oms,{location},sources,opened);
    assert(projection && projection->delta_lots(1,10,99)==0 &&
           projection->delta_lots(1,20,99)==-2);
    assert(!recovered.verify(*manifest,registry,oms,{location},sources,
        {{old_stream,&observed,&checkpoint}}));
  }
  {
    execution_flow::DurableCorrectionRecoveryV2 checkpoint(gtr_path);
    execution::DurableCorrectionJournalV2 observed(
        gtc_path,execution::CorrectionJournalOpenModeV2::RecoverExisting,
        checkpoint.binding().correction_file);
    execution::ExecutionIngressJournal next(
        next_path,next_stream,{},execution::IngressOpenMode::RecoverExisting);
    assert(checkpoint.checkpointed() && observed.healthy() && next.healthy());
    const auto classified=next.validated_classification_cut(reverse);
    assert(classified && classified==observed.validated_durable_cut(reverse));
    const auto alternate_path=dir/"alternate.gtc";
    execution::DurableCorrectionJournalV2 alternate(alternate_path);
    auto changed=reverse;
    changed.correction_id=901;
    assert(alternate.commit(changed)==
           execution::CorrectionStatusV2::DurableCommitted);
    const auto count=fs::file_size(gtc_path);
    assert(count==fs::file_size(alternate_path));
    std::vector<std::uint8_t> saved(count),replacement(count);
    const int fd=::open(gtc_path.c_str(),O_RDWR);
    const int other=::open(alternate_path.c_str(),O_RDONLY);
    assert(fd>=0 && other>=0);
    assert(::pread(fd,saved.data(),count,0)==static_cast<ssize_t>(count));
    assert(::pread(other,replacement.data(),count,0)==
           static_cast<ssize_t>(count));
    assert(::pwrite(fd,replacement.data(),count,0)==
           static_cast<ssize_t>(count) && ::fsync(fd)==0);
    assert(!observed.validated_durable_cut(reverse));
    assert(::pwrite(fd,saved.data(),count,0)==
           static_cast<ssize_t>(count) && ::fsync(fd)==0);
    assert(observed.validated_durable_cut(reverse)==classified);
    assert(::pwrite(fd,replacement.data(),count,count)==
           static_cast<ssize_t>(count) && ::fsync(fd)==0);
    assert(!observed.validated_durable_cut(reverse));
    assert(::ftruncate(fd,static_cast<off_t>(count))==0 && ::fsync(fd)==0);
    assert(observed.validated_durable_cut(reverse)==classified);
    assert(::close(other)==0 && ::close(fd)==0);
  }
  {
    execution::ExecutionIngressJournal original(
        old_path,old_stream,{},execution::IngressOpenMode::RecoverExisting);
    const auto original_cut=original.validated_wal_cut();
    assert(original.healthy() && original_cut);
    const auto alternate_path=dir/"alternate-old.gtw";
    execution::ExecutionIngressJournal alternate(alternate_path,old_stream);
    const execution::TradeReportV1 changed{
        {700,1,7,90,10,800,700,1},777,901,1,10,4001,7,99,
        contracts::Side::Buy,4,100};
    assert(alternate.append(changed).ack==execution::AckLevel::BusinessApplied);
    const auto count=fs::file_size(old_path);
    assert(count==fs::file_size(alternate_path));
    std::vector<std::uint8_t> saved(count),replacement(count);
    const int fd=::open(old_path.c_str(),O_RDWR);
    const int other=::open(alternate_path.c_str(),O_RDONLY);
    assert(fd>=0 && other>=0);
    assert(::pread(fd,saved.data(),count,0)==static_cast<ssize_t>(count));
    assert(::pread(other,replacement.data(),count,0)==
           static_cast<ssize_t>(count));
    assert(::pwrite(fd,replacement.data(),count,0)==
           static_cast<ssize_t>(count) && ::fsync(fd)==0);
    assert(!original.validated_wal_cut());
    assert(::pwrite(fd,saved.data(),count,0)==
           static_cast<ssize_t>(count) && ::fsync(fd)==0);
    assert(original.validated_wal_cut()==original_cut);
    assert(::close(other)==0 && ::close(fd)==0);
  }
  {
    execution_flow::DurableCorrectionRecoveryV2 checkpoint(gtr_path);
    const auto original_cut=checkpoint.validated_checkpoint_cut();
    assert(checkpoint.healthy() && original_cut);
    auto changed=checkpoint.binding();
    changed.oms_command_id=94;
    const auto alternate_path=dir/"alternate.gtr";
    execution_flow::DurableCorrectionRecoveryV2 alternate(
        alternate_path,changed);
    assert(alternate.healthy());
    const auto count=fs::file_size(alternate_path);
    assert(fs::file_size(gtr_path)==2*count);
    std::vector<std::uint8_t> saved(count),replacement(count);
    const int fd=::open(gtr_path.c_str(),O_RDWR);
    const int other=::open(alternate_path.c_str(),O_RDONLY);
    assert(fd>=0 && other>=0);
    assert(::pread(fd,saved.data(),count,0)==static_cast<ssize_t>(count));
    assert(::pread(other,replacement.data(),count,0)==
           static_cast<ssize_t>(count));
    assert(::pwrite(fd,replacement.data(),count,0)==
           static_cast<ssize_t>(count) && ::fsync(fd)==0);
    assert(!checkpoint.validated_checkpoint_cut());
    assert(::pwrite(fd,saved.data(),count,0)==
           static_cast<ssize_t>(count) && ::fsync(fd)==0);
    assert(checkpoint.validated_checkpoint_cut()==original_cut);
    assert(::close(other)==0 && ::close(fd)==0);
  }
  std::uintmax_t before_late_size{};
  {
    execution::ExecutionIngressJournal next(
        next_path,next_stream,{},execution::IngressOpenMode::RecoverExisting);
    assert(next.healthy());
    before_late_size=fs::file_size(next_path);
    assert(next.append_non_economic({802,1,7,90,3,800,700,1}).ack==
           execution::AckLevel::BusinessApplied);
  }
  {
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover(
        manifest_path);
    oms::DurableReservationLedger oms(oms_path);
    assert(registry.healthy() && manifest && oms.healthy());
    const auto projected=positions::PositionDeltaProjectionV2::rebuild(
        *manifest,registry,oms,{location});
    assert(projected && projected->delta_lots(1,10,99)==0 &&
           projected->delta_lots(1,20,99)==-2);
    assert(projected->snapshot_token()->sources[1].durable_sequence==3);
    assert(projected->snapshot_token()->sources[1].classified_sequence==3);
    {
      positions::DurablePositionCheckpointV2 uncertain(
          consumer_path,77,
          positions::PositionCheckpointOpenModeV2::RecoverExisting,
          [](int) { errno=EIO; return -1; });
      assert(uncertain.healthy());
      assert(!uncertain.verify(*manifest,registry,oms,{location}));
      assert(!uncertain.capture(1,*manifest,registry,oms,{location}));
      assert(!uncertain.healthy());
    }
    positions::DurablePositionCheckpointV2 consumer(
        consumer_path,77,
        positions::PositionCheckpointOpenModeV2::RecoverExisting);
    assert(consumer.healthy());
    assert(!consumer.verify(*manifest,registry,oms,{location}));
    assert(consumer.capture(1,*manifest,registry,oms,{location}));
    assert(consumer.verify(*manifest,registry,oms,{location}));
  }
  {
    const auto alternate_path=dir/"alternate-late.gtw";
    fs::copy_file(next_path,alternate_path);
    const int alternate_fd=::open(alternate_path.c_str(),O_RDWR);
    assert(alternate_fd>=0);
    assert(::ftruncate(alternate_fd,static_cast<off_t>(before_late_size))==0 &&
           ::fsync(alternate_fd)==0 && ::close(alternate_fd)==0);
    {
      execution::ExecutionIngressJournal alternate(
          alternate_path,next_stream,{},execution::IngressOpenMode::RecoverExisting);
      assert(alternate.healthy());
      assert(alternate.append_non_economic({803,1,7,90,3,800,700,1}).ack==
             execution::AckLevel::BusinessApplied);
    }
    const auto tail_size=fs::file_size(next_path)-before_late_size;
    assert(tail_size==fs::file_size(alternate_path)-before_late_size);
    std::vector<std::uint8_t> saved(tail_size),replacement(tail_size);
    const int fd=::open(next_path.c_str(),O_RDWR);
    const int other=::open(alternate_path.c_str(),O_RDONLY);
    assert(fd>=0 && other>=0);
    assert(::pread(fd,saved.data(),tail_size,before_late_size)==
           static_cast<ssize_t>(tail_size));
    assert(::pread(other,replacement.data(),tail_size,before_late_size)==
           static_cast<ssize_t>(tail_size));
    assert(::pwrite(fd,replacement.data(),tail_size,before_late_size)==
           static_cast<ssize_t>(tail_size) && ::fsync(fd)==0);
    {
      execution_flow::DurableIngressSourceRegistry registry(
          registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
      const auto manifest=execution_flow::DurableSourceManifestV1::recover(
          manifest_path);
      oms::DurableReservationLedger oms(oms_path);
      positions::DurablePositionCheckpointV2 consumer(
          consumer_path,77,
          positions::PositionCheckpointOpenModeV2::RecoverExisting);
      assert(registry.healthy() && manifest && oms.healthy() && consumer.healthy());
      assert(positions::PositionDeltaProjectionV2::rebuild(
          *manifest,registry,oms,{location}));
      assert(!consumer.verify(*manifest,registry,oms,{location}));
      assert(!consumer.capture(1,*manifest,registry,oms,{location}));
    }
    assert(::pwrite(fd,saved.data(),tail_size,before_late_size)==
           static_cast<ssize_t>(tail_size) && ::fsync(fd)==0);
    assert(::close(other)==0 && ::close(fd)==0);
  }
  {
    execution::ExecutionIngressJournal next(
        next_path,next_stream,{},execution::IngressOpenMode::RecoverExisting);
    assert(next.healthy());
    assert(next.append_non_economic({804,1,7,90,4,800,700,1}).ack==
           execution::AckLevel::BusinessApplied);
  }
  {
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover(
        manifest_path);
    oms::DurableReservationLedger oms(oms_path);
    assert(registry.healthy() && manifest && oms.healthy());
    int syncs{};
    {
      positions::DurablePositionCheckpointV2 uncertain(
          consumer_path,77,
          positions::PositionCheckpointOpenModeV2::RecoverExisting,
          [&](int) { if (++syncs==2) { errno=EIO; return -1; } return 0; });
      assert(uncertain.healthy());
      assert(!uncertain.capture(1,*manifest,registry,oms,{location}));
      assert(syncs==2 && !uncertain.healthy());
    }
    positions::DurablePositionCheckpointV2 recovered(
        consumer_path,77,
        positions::PositionCheckpointOpenModeV2::RecoverExisting);
    assert(recovered.healthy());
    assert(recovered.verify(*manifest,registry,oms,{location}));
  }
  {
    const int fd=::open(next_path.c_str(),O_RDWR);
    assert(fd>=0 && before_late_size>0);
    assert(::ftruncate(fd,static_cast<off_t>(before_late_size))==0 &&
           ::fsync(fd)==0);
    assert(::close(fd)==0);
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover(
        manifest_path);
    oms::DurableReservationLedger oms(oms_path);
    positions::DurablePositionCheckpointV2 consumer(
        consumer_path,77,
        positions::PositionCheckpointOpenModeV2::RecoverExisting);
    assert(registry.healthy() && manifest && oms.healthy() && consumer.healthy());
    assert(!consumer.capture(1,*manifest,registry,oms,{location}));
  }
  {
    const auto total=fs::file_size(consumer_path);
    assert(first_checkpoint_size>0 && total>first_checkpoint_size);
    const int fd=::open(consumer_path.c_str(),O_RDWR);
    assert(fd>=0);
    std::array<std::uint8_t,4> saved{};
    assert(::pread(fd,saved.data(),saved.size(),
                   static_cast<off_t>(first_checkpoint_size+4))==4);
    const auto second_size=total-first_checkpoint_size;
    std::array<std::uint8_t,4> corrupt{
        static_cast<std::uint8_t>((second_size+1)>>24),
        static_cast<std::uint8_t>((second_size+1)>>16),
        static_cast<std::uint8_t>((second_size+1)>>8),
        static_cast<std::uint8_t>(second_size+1)};
    assert(::pwrite(fd,corrupt.data(),corrupt.size(),
                    static_cast<off_t>(first_checkpoint_size+4))==4 &&
           ::fsync(fd)==0);
    const std::array<std::uint8_t,3> torn_suffix{'x','y','z'};
    assert(::pwrite(fd,torn_suffix.data(),torn_suffix.size(),
                    static_cast<off_t>(total))==3 && ::fsync(fd)==0);
    {
      positions::DurablePositionCheckpointV2 damaged(
          consumer_path,77,
          positions::PositionCheckpointOpenModeV2::RecoverExisting);
      assert(!damaged.healthy() &&
             damaged.status()==positions::PositionCheckpointStatusV2::Corrupt);
      assert(!damaged.validated_checkpoint_file_cut());
      assert(fs::file_size(consumer_path)==total+torn_suffix.size());
    }
    assert(::ftruncate(fd,static_cast<off_t>(total))==0 && ::fsync(fd)==0);
    assert(::pwrite(fd,saved.data(),saved.size(),
                    static_cast<off_t>(first_checkpoint_size+4))==4 &&
           ::fsync(fd)==0);
    assert(::close(fd)==0);
  }
  fs::remove_all(dir);
}
