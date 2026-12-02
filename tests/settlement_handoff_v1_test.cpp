#include <gtrader/settlement/settlement_handoff_v1.hpp>
#include <gtrader/execution_flow/source_manifest.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <filesystem>
#include <optional>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

void verify_strict_handoff_cut(const std::filesystem::path& dir,
    const gtrader::execution::IngressStreamV1& original_stream,
    const gtrader::execution::TradeReportV1& fill) {
  using namespace gtrader;
  namespace fs=std::filesystem;
  const auto strict_dir=dir/"strict";
  assert(fs::create_directory(strict_dir));
  const auto strict_wal=strict_dir/"source.gtw";
  const auto strict_checkpoint=strict_dir/"position.gpc2";
  execution_flow::DurableIngressSourceRegistry strict_registry(
      strict_dir/"sources.gts");
  oms::DurableReservationLedger strict_oms(strict_dir/"orders.omj");
  assert(strict_oms.add({1,901,1,10,7,99,4,contracts::Side::Buy})==
         oms::Status::Ok);
  assert(strict_oms.reserve_external(91,1,901,1,801,4)==oms::Status::Ok);
  positions::DurablePositionCheckpointV2 strict_position(strict_checkpoint,77);
  std::optional<execution_flow::DurableSourceManifestV1> strict_manifest;
  {
    execution::ExecutionIngressJournal raw(strict_wal,original_stream,{},
        execution::IngressOpenMode::CreateIfMissing,{},
        [](const execution::TradeReportV1&) { return false; });
    assert(strict_registry.register_source(raw));
    strict_manifest=execution_flow::DurableSourceManifestV1::publish(
        strict_dir/"sources.gtm",1,strict_registry,{original_stream});
    assert(strict_manifest);
    assert(strict_position.capture(1,*strict_manifest,strict_registry,strict_oms,
        {},{&raw},{}));
    const auto empty_cut=strict_position.validated_checkpoint_file_cut();
    assert(empty_cut);
    assert(raw.commit_raw_trade(fill).status==
           execution::IngressAppendStatus::RawDurable);
    assert(!settlement::SettlementFactHandoffV1::read(*strict_manifest,
        strict_registry,strict_oms,strict_position,{},{&raw},{}));
    assert(strict_position.validated_checkpoint_file_cut()==empty_cut);
  }
  const auto detached_checkpoint=strict_dir/"detached.gpc2";
  unsigned calls{};
  unsigned replace_at{};
  bool replaced=false;
  const auto verify=[&](const execution::TradeReportV1& report,
      const execution::IngressReconciliationWitnessV1& witness) {
    using Verification=execution::IngressReconciliationVerificationV1;
    if (++calls==replace_at) {
      fs::rename(strict_checkpoint,detached_checkpoint);
      assert(fs::copy_file(detached_checkpoint,strict_checkpoint));
      replaced=true;
    }
    if (report.execution_id!=fill.execution_id ||
        witness.authority_bytes!=std::vector<std::uint8_t>{1})
      return Verification(false);
    return Verification::for_external_reservation(801);
  };
  {
    execution::ExecutionIngressJournal pending(strict_wal,original_stream,{},
        execution::IngressOpenMode::RecoverExisting,{},{},verify);
    const auto cut=pending.validated_unclassified_raw_cut();
    assert(cut && pending.reconcile_unclassified_raw({1,*cut,{1}}).status==
           execution::IngressAppendStatus::ReconciliationCommitted);
  }
  execution::ExecutionIngressJournal strict_source(strict_wal,original_stream,
      {},execution::IngressOpenMode::RecoverExisting,{},{},verify);
  assert(strict_oms.apply_external_fill_v2(92,1,7,4001,801,500,4)==
         oms::Status::Ok);
  assert(strict_position.capture(1,*strict_manifest,strict_registry,strict_oms,
      {},{&strict_source},{}));
  const auto recaptured_cut=strict_position.validated_checkpoint_file_cut();
  assert(recaptured_cut);
  const auto read_strict=[&] {
    return settlement::SettlementFactHandoffV1::read(*strict_manifest,
        strict_registry,strict_oms,strict_position,{},{&strict_source},{});
  };
  calls=0;
  const auto verified=read_strict();
  assert(verified && verified->lines().size()==1 &&
         verified->checkpoint_cut()==*recaptured_cut && calls>0);
  replace_at=calls;
  calls=0;
  const auto stale=read_strict();
  assert(replaced && !stale);
  replace_at=0;
  fs::rename(detached_checkpoint,strict_checkpoint);
  const auto retried=read_strict();
  assert(retried && retried->checkpoint_cut()==*recaptured_cut);
}

} // namespace

int main() {
  using namespace gtrader;
  namespace fs=std::filesystem;
  std::string pattern="/tmp/gtrader-settlement-handoff-XXXXXX";
  assert(::mkdtemp(pattern.data()));
  const fs::path dir(pattern);
  const execution::IngressStreamV1 original_stream{1,90,7,42};
  const execution::IngressStreamV1 correction_stream{1,90,7,43};
  const auto original_path=dir/"original.gtw";
  const auto successor_path=dir/"successor.gtw";
  const auto registry_path=dir/"sources.gts";
  const auto manifest_path=dir/"sources.gtm";
  const auto oms_path=dir/"orders.omj";
  const auto correction_path=dir/"correction.gtc";
  const auto recovery_path=dir/"correction.gtr";
  const auto checkpoint_path=dir/"position.gpc2";
  const execution::TradeReportV1 fill{
      {700,1,7,90,1,800,700,1},500,901,1,10,4001,7,99,
      contracts::Side::Buy,4,90};
  execution::ExecutionCorrectionV2 replace{
      701,1,7,90,43,1,900,700,{1,7,4001,500},0,1,
      execution::CorrectionKindV2::Replace};
  replace.source_key={1,90,7,43,701};
  replace.target_source_key={1,90,7,42,700};
  replace.replacement=contracts::ReplacementTradeV2{
      10,99,contracts::Side::Buy,901,1,4,101};
  execution::CorrectionFileIdentityV2 correction_file{};
  {
    execution::ExecutionIngressJournal original(original_path,original_stream);
    execution::ExecutionIngressJournal successor(successor_path,correction_stream);
    execution_flow::DurableIngressSourceRegistry registry(registry_path);
    assert(original.healthy() && successor.healthy() &&
           registry.register_source(original) &&
           registry.register_source(successor));
    assert(execution_flow::DurableSourceManifestV1::publish(
        manifest_path,1,registry,{original_stream,correction_stream}));
  }
  {
    execution_flow::DurableIngressSourceRegistry registry(registry_path,
        execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover(
        manifest_path);
    assert(manifest);
    execution::ExecutionIngressJournal original(original_path,original_stream,{},
        execution::IngressOpenMode::RecoverExisting);
    execution::ExecutionIngressJournal successor(successor_path,
        correction_stream,{},execution::IngressOpenMode::RecoverExisting);
    oms::DurableReservationLedger oms(oms_path);
    assert(oms.add({1,901,1,10,7,99,4,contracts::Side::Buy})==
           oms::Status::Ok);
    assert(oms.reserve_external(91,1,901,1,801,4)==oms::Status::Ok);
    assert(original.append(fill).ack==execution::AckLevel::BusinessApplied);
    assert(oms.apply_external_fill_v2(92,1,7,4001,801,500,4)==
           oms::Status::Ok);
    assert(successor.commit_raw_correction(replace).ack==
           execution::AckLevel::DurableCommitted);
    {
      execution::DurableCorrectionJournalV2 created(correction_path);
      assert(created.commit(replace)==
             execution::CorrectionStatusV2::DurableCommitted);
      assert(created.file_identity());
      correction_file=*created.file_identity();
    }
    execution::DurableCorrectionJournalV2 corrections(correction_path,
        execution::CorrectionJournalOpenModeV2::RecoverExisting,
        correction_file);
    const execution_flow::CorrectionBindingV2 logical{
        replace.target,replace.target_source_key,replace.source_key,900,93};
    const auto binding=execution_flow::bind_correction_file(logical,corrections);
    assert(binding);
    execution_flow::DurableCorrectionRecoveryV2 recovery(recovery_path,*binding);
    assert(recovery.reconcile(original,successor,corrections,oms)==
           execution_flow::CorrectionFlowStatusV2::Applied);
    assert(successor.classify_raw_correction(replace,corrections)==
           execution::RawCorrectionClassificationStatusV1::Classified);
    const positions::CorrectionSourceLocationV2 location{
        correction_stream,correction_path,recovery_path};
    const std::vector<positions::OpenedCorrectionSourceV2> opened{
        {correction_stream,&corrections,&recovery}};
    positions::DurablePositionCheckpointV2 position(checkpoint_path,77);
    assert(position.capture(1,*manifest,registry,oms,{location},
        {&original,&successor},opened));
    const auto handoff=settlement::SettlementFactHandoffV1::read(
        *manifest,registry,oms,position,{location},{&original,&successor},opened);
    assert(handoff && handoff->lines().size()==1);
    const auto& line=handoff->lines().front();
    assert(line.original.price_ticks==90 && line.original.quantity_lots==4 &&
           line.effective_lots==4 && line.effective_price_ticks==101 &&
           line.correction && line.correction->correction_id==900 &&
           line.correction->revision==1 &&
           line.correction->target_source_key.tie()==
               replace.target_source_key.tie());
  }
  {
    execution_flow::DurableIngressSourceRegistry registry(registry_path,
        execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover(
        manifest_path);
    assert(manifest);
    execution::ExecutionIngressJournal original(original_path,original_stream,{},
        execution::IngressOpenMode::RecoverExisting);
    execution::ExecutionIngressJournal successor(successor_path,
        correction_stream,{},execution::IngressOpenMode::RecoverExisting);
    oms::DurableReservationLedger oms(oms_path);
    execution::DurableCorrectionJournalV2 corrections(correction_path,
        execution::CorrectionJournalOpenModeV2::RecoverExisting,
        correction_file);
    execution_flow::DurableCorrectionRecoveryV2 recovery(recovery_path);
    positions::DurablePositionCheckpointV2 position(checkpoint_path,77,
        positions::PositionCheckpointOpenModeV2::RecoverExisting);
    const positions::CorrectionSourceLocationV2 location{
        correction_stream,correction_path,recovery_path};
    const std::vector<positions::OpenedCorrectionSourceV2> opened{
        {correction_stream,&corrections,&recovery}};
    assert(recovery.reconcile(original,successor,corrections,oms)==
           execution_flow::CorrectionFlowStatusV2::Replay);
    const auto handoff=settlement::SettlementFactHandoffV1::read(
        *manifest,registry,oms,position,{location},{&original,&successor},opened);
    assert(handoff && handoff->lines().size()==1 &&
           handoff->lines()[0].effective_lots==4 &&
           handoff->lines()[0].effective_price_ticks==101 &&
           handoff->lines()[0].original.price_ticks==90 &&
           handoff->lines()[0].correction &&
           handoff->lines()[0].correction->source_key.tie()==
               replace.source_key.tie());
  }
  verify_strict_handoff_cut(dir,original_stream,fill);
  fs::remove_all(dir);
}
