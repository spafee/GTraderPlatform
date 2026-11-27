#include <gtrader/execution_flow/source_manifest.hpp>
#include <gtrader/positions/durable_position_checkpoint_v1.hpp>
#include <gtrader/positions/position_delta_projection_v2.hpp>

#include <cassert>
#include <filesystem>
#include <memory>
#include <string>
#include <unistd.h>

int main() {
  using namespace gtrader;
  std::string pattern="/tmp/gtrader-multi-correction-XXXXXX";
  assert(::mkdtemp(pattern.data()));
  const std::filesystem::path dir(pattern);
  const auto a_path=dir/"a.gtw", b_path=dir/"b.gtw";
  const auto c_path=dir/"a.gtc", checkpoint_path=dir/"a.gtr";
  const auto oms_path=dir/"oms.omj", registry_path=dir/"sources.gts";
  const auto manifest_path=dir/"sources.gtm";
  const auto consumer_path=dir/"position.gpc";
  const execution::IngressStreamV1 a{1,90,7,42}, b{1,91,8,43};
  const execution::ExecutionTargetKeyV2 target{1,7,4001,500};
  const execution::SourceEventKeyV2 original_source{1,90,7,42,700};
  const execution::SourceEventKeyV2 correction_source{1,90,7,42,701};
  execution::ExecutionCorrectionV2 reverse{
      701,1,7,90,42,11,900,700,target,0,1,
      execution::CorrectionKindV2::Reverse};
  reverse.source_key=correction_source;
  reverse.target_source_key=original_source;
  {
    execution::ExecutionIngressJournal first(a_path,a), second(b_path,b);
    auto corrections=std::make_unique<execution::DurableCorrectionJournalV2>(
        c_path);
    oms::DurableReservationLedger oms(oms_path);
    execution_flow::DurableIngressSourceRegistry registry(registry_path);
    assert(first.healthy() && second.healthy() && corrections->healthy());
    assert(registry.register_source(first) && registry.register_source(second));
    assert(execution_flow::DurableSourceManifestV1::publish(
        manifest_path,1,registry,{a,b}));
    const execution_flow::CorrectionBindingV2 logical{
        target,original_source,correction_source,900,93};
    const auto bound=execution_flow::bind_correction_file(logical,*corrections);
    assert(bound);
    execution_flow::DurableCorrectionRecoveryV2 checkpoint(
        checkpoint_path,*bound);
    const execution::TradeReportV1 original{
        {700,1,7,90,10,800,700,1},500,901,1,10,4001,7,99,
        contracts::Side::Buy,4,100};
    const execution::TradeReportV1 other{
        {800,1,8,91,20,800,700,1},501,902,1,20,4002,7,99,
        contracts::Side::Sell,2,100};
    assert(oms.add({1,901,1,10,7,99,4,contracts::Side::Buy})==
           oms::Status::Ok);
    assert(oms.reserve_external(91,1,901,1,801,4)==oms::Status::Ok);
    assert(oms.apply_external_fill_v2(92,1,7,4001,801,500,4)==
           oms::Status::Ok);
    assert(first.append(original).ack==execution::AckLevel::BusinessApplied);
    assert(second.append(other).ack==execution::AckLevel::BusinessApplied);
    assert(first.commit_raw_correction(reverse).ack==
           execution::AckLevel::DurableCommitted);
    assert(corrections->commit(reverse)==
           execution::CorrectionStatusV2::DurableCommitted);
    corrections.reset();
    corrections=std::make_unique<execution::DurableCorrectionJournalV2>(
        c_path,execution::CorrectionJournalOpenModeV2::RecoverExisting,
        checkpoint.binding().correction_file);
    assert(corrections->healthy());
    assert(checkpoint.reconcile(first,*corrections,oms)==
           execution_flow::CorrectionFlowStatusV2::Applied);
    assert(first.classify_raw_correction(reverse,*corrections)==
           execution::RawCorrectionClassificationStatusV1::Classified);
    assert(first.append_non_economic({702,1,7,90,12,800,700,1}).ack==
           execution::AckLevel::BusinessApplied);
  }
  const positions::CorrectionSourceLocationV2 location{
      a,c_path,checkpoint_path};
  {
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover(
        manifest_path);
    oms::DurableReservationLedger oms(oms_path);
    assert(manifest && registry.healthy() && oms.healthy());
    const auto projection=positions::PositionDeltaProjectionV2::rebuild(
        *manifest,registry,oms,{location});
    assert(projection && projection->delta_lots(1,10,99)==0);
    assert(projection->delta_lots(1,20,99)==-2);
    const auto& token=projection->snapshot_token();
    assert(token && token->manifest_generation==1);
    assert(token->sources.size()==2);
    assert(token->sources[0].stream.producer_id==90);
    assert(token->sources[0].durable_sequence==12);
    assert(token->sources[0].classified_sequence==12);
    assert(token->sources[0].correction_id==900);
    assert(token->sources[0].reconciled);
    assert(token->sources[1].stream.producer_id==91);
    assert(token->sources[1].durable_sequence==20);
    assert(token->sources[1].classified_sequence==20);
    assert(!token->sources[1].reconciled);
    assert(token->oms_inode && token->oms_size);
    const auto unchanged=positions::PositionDeltaProjectionV2::rebuild(
        *manifest,registry,oms,{location});
    assert(unchanged && unchanged->snapshot_token());
    assert(unchanged->snapshot_token()->oms_size==token->oms_size);
    assert(oms.add({1,904,1,30,7,99,1,contracts::Side::Buy})==
           oms::Status::Ok);
    const auto advanced=positions::PositionDeltaProjectionV2::rebuild(
        *manifest,registry,oms,{location});
    assert(advanced && advanced->snapshot_token());
    assert(advanced->snapshot_token()->oms_size>token->oms_size);
    assert(advanced->delta_lots(1,20,99)==-2);
    positions::DurablePositionCheckpointV1 consumer(consumer_path,77);
    assert(consumer.healthy());
    assert(consumer.record_after_projection_persisted(
        1,*advanced->snapshot_token()));
    assert(!positions::PositionDeltaProjectionV2::rebuild(
        *manifest,registry,oms,{}));
    assert(!positions::PositionDeltaProjectionV2::rebuild(
        *manifest,registry,oms,{location,location}));
    auto missing=location;
    missing.correction_path=dir/"missing.gtc";
    assert(!positions::PositionDeltaProjectionV2::rebuild(
        *manifest,registry,oms,{missing}));
    assert(!std::filesystem::exists(missing.correction_path));
  }
  {
    positions::DurablePositionCheckpointV1 consumer(
        consumer_path,77,
        positions::PositionCheckpointOpenModeV1::RecoverExisting);
    assert(consumer.healthy() && consumer.current());
    assert(consumer.current()->token.sources.size()==2);
    assert(consumer.current()->token.sources[0].correction_id==900);
  }
  {
    const auto old=dir/"old-correction.gtc";
    std::filesystem::rename(c_path,old);
    std::filesystem::copy_file(old,c_path);
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover(
        manifest_path);
    oms::DurableReservationLedger oms(oms_path);
    assert(manifest && !positions::PositionDeltaProjectionV2::rebuild(
        *manifest,registry,oms,{location}));
    std::filesystem::remove(c_path);
    std::filesystem::rename(old,c_path);
  }
  {
    const auto old=dir/"old-b.gtw";
    std::filesystem::rename(b_path,old);
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover(
        manifest_path);
    oms::DurableReservationLedger oms(oms_path);
    assert(manifest && !positions::PositionDeltaProjectionV2::rebuild(
        *manifest,registry,oms,{location}));
    std::filesystem::rename(old,b_path);
  }
  {
    execution::ExecutionIngressJournal second(b_path,b);
    const execution::TradeReportV1 duplicate{
        {801,1,8,91,21,800,700,1},500,903,1,20,4001,7,99,
        contracts::Side::Buy,1,100};
    assert(second.append(duplicate).ack==execution::AckLevel::BusinessApplied);
  }
  {
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover(
        manifest_path);
    oms::DurableReservationLedger oms(oms_path);
    assert(manifest && !positions::PositionDeltaProjectionV2::rebuild(
        *manifest,registry,oms,{location}));
  }
  std::filesystem::remove_all(dir);
}
