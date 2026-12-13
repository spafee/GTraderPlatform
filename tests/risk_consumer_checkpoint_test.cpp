#include <gtrader/execution_flow/durable_correction_recovery_v2.hpp>
#include <gtrader/risk/external_correction_reconciler_v1.hpp>
#include <gtrader/risk/durable_risk_consumer_checkpoint_v1.hpp>
#include <gtrader/positions/durable_position_checkpoint_v2.hpp>
#include <gtrader/source_retirement/retirement_readiness_v1.hpp>
#include <gtrader/source_retirement/retirement_history_v1.hpp>
#include <gtrader/source_retirement/successor_manifest_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>
#include <gtrader/runtime/verified_file_cut_v1.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <fcntl.h>
#include <filesystem>
#include <string>
#include <unistd.h>

int main() {
  using namespace gtrader;
  std::string pattern="/tmp/gtrader-external-correction-XXXXXX";
  assert(::mkdtemp(pattern.data()));
  const std::filesystem::path dir(pattern);
  const execution::IngressStreamV1 original_stream{1,90,7,42};
  const execution::IngressStreamV1 successor_stream{1,90,7,43};
  const execution::TradeReportV1 fill{
      {700,1,7,90,10,800,700,1},500,901,1,10,4001,7,99,
      contracts::Side::Buy,4,90};
  execution::ExecutionCorrectionV2 reverse{
      701,1,7,90,43,1,900,700,{1,7,4001,500},0,1,
      execution::CorrectionKindV2::Reverse};
  reverse.source_key={1,90,7,43,701};
  reverse.target_source_key={1,90,7,42,700};
  const auto original_path=dir/"original.gtw";
  const auto successor_path=dir/"successor.gtw";
  const auto correction_path=dir/"correction.gtc";
  const auto recovery_path=dir/"correction.gtr";
  const auto oms_path=dir/"orders.omj";
  const auto registry_path=dir/"sources.gts";
  const auto manifest_path=dir/"sources.gtm";
  const auto risk_path=dir/"risk.grk";
  const auto checkpoint_path=dir/"risk.grcp";
  const auto pending_risk_path=dir/"pending-risk.grk";
  execution::CorrectionFileIdentityV2 identity{};
  std::array<std::uint64_t,4> transition_cut{};
  std::array<std::uint64_t,4> early_transition_cut{};
  {
    execution::ExecutionIngressJournal original(original_path,original_stream);
    execution::ExecutionIngressJournal successor(successor_path,successor_stream);
    execution_flow::DurableIngressSourceRegistry registry(registry_path);
    assert(original.healthy() && successor.healthy());
    assert(registry.register_source(original));
    const auto first=execution_flow::DurableSourceManifestV1::publish(
        dir/"first.gtm",1,registry,{original_stream});
    assert(first && registry.register_source(successor));
    assert(execution_flow::DurableSourceManifestV1::publish_next(
        manifest_path,2,registry,{original_stream,successor_stream},*first));
  }
  {
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto first=execution_flow::DurableSourceManifestV1::recover(
        dir/"first.gtm");
    assert(first);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover_next(
        manifest_path,*first,registry);
    assert(manifest);
    risk::DurableQuantityRiskLedgerV1 risk(risk_path,*manifest,registry);
    execution::ExecutionIngressJournal original(
        original_path,original_stream,{},execution::IngressOpenMode::RecoverExisting);
    execution::ExecutionIngressJournal successor(
        successor_path,successor_stream,{},execution::IngressOpenMode::RecoverExisting);
    oms::DurableReservationLedger oms(oms_path);
    assert(risk.healthy() && original.healthy() && successor.healthy() &&
           oms.healthy());
    assert(risk.set_limit({1,10,99},5));
    const contracts::ExecutionIntentV1 intent{
        100,1,10,300,7,99,contracts::Side::Buy,100,4,0};
    assert(risk.admit(1,intent).admission);
    assert(risk.bind_route(1,901,1,801));
    assert(oms.add({1,901,1,10,7,99,4,contracts::Side::Buy})==oms::Status::Ok);
    assert(oms.reserve_external(91,1,901,1,801,4)==oms::Status::Ok);
    assert(original.append(fill).ack==execution::AckLevel::BusinessApplied);
    assert(risk.register_fill(1,92,fill,oms,original));
    assert(oms.apply_external_fill_v2(92,1,7,4001,801,500,4)==
           oms::Status::Ok);
    assert(risk.consume_fill(1,fill,original)==
           risk::ConsumeStatusV1::Applied);
    gateway_sim::SimulatedProducerEpochV1 producer(
        dir/"old.gtp",original,registry);
    const auto terminal=gateway_sim::SimulatedTerminalCandidateV1::publish(
        dir/"old.gtt",original,registry,original.last_durable_sequence());
    assert(terminal && producer.close(*terminal));
    risk::DurableRiskConsumerCheckpointV1 early_risk(
        dir/"early.grcp",76);
    positions::DurablePositionCheckpointV2 early_position(
        dir/"early.gpc2",75);
    assert(early_risk.capture(*manifest,registry,risk,oms,
        {&original,&successor},{}));
    assert(early_position.capture(1,*manifest,registry,oms,{},
        {&original,&successor}));
    const auto verify_runtime_cut=[](
        const std::filesystem::path& path,
        const std::optional<std::array<std::uint64_t,4>>& domain_cut) {
      assert(domain_cut);
      const auto runtime_cut=runtime::verified_file_cut_v1(path);
      assert(runtime_cut && runtime_cut->device==(*domain_cut)[0] &&
             runtime_cut->inode==(*domain_cut)[1] &&
             runtime_cut->length==(*domain_cut)[2] &&
             runtime_cut->crc32==(*domain_cut)[3] &&
             runtime_cut->file_size==(*domain_cut)[2]);
    };
    verify_runtime_cut(dir/"early.grcp",
        early_risk.validated_checkpoint_file_cut());
    verify_runtime_cut(dir/"early.gpc2",
        early_position.validated_checkpoint_file_cut());
    source_retirement::RetirementReadinessInputsV1 early_current{
        *manifest,registry,original,*terminal,producer,oms,risk,
        early_risk,early_position,{&original,&successor},{},{}};
    const auto early_readiness=source_retirement::RetirementReadinessV1::
        capture(early_current);
    assert(early_readiness);
    const auto early_transition=
        source_retirement::DurableRetirementTransitionV1::publish(
            dir/"early.gtrt",*early_readiness,early_current);
    assert(early_transition);
    early_transition_cut=early_transition->bound_cut();
    const source_retirement::RetirementHistoryInputsV1 early_history{
        *manifest,registry,original,*terminal,producer,{&original,&successor}};
    const auto early_successor=
        source_retirement::DurableSuccessorManifestV1::publish(
            dir/"early.gtm4",*early_transition,early_history,early_current);
    assert(early_successor);
    const auto before_correction=early_successor->rebuild_position(
        early_history,early_current);
    assert(before_correction && before_correction->delta_lots(1,10,99)==4);
    const auto before_combined=early_successor->read_combined(
        early_history,early_current,{1,10,99});
    assert(before_combined && before_combined->position.delta_lots(1,10,99)==4 &&
           before_combined->risk_reserved_lots==0);
    {
      execution::DurableCorrectionJournalV2 initial(correction_path);
      const execution_flow::CorrectionBindingV2 pending_binding{
          reverse.target,reverse.target_source_key,reverse.source_key,900,93};
      execution_flow::DurableCorrectionRecoveryV2 pending_recovery(
          dir/"pending.gtr",pending_binding);
      assert(risk::ExternalCorrectionReconcilerV1::reconcile(
          risk,oms,original,successor,initial,pending_recovery,1,fill,reverse)==
          risk::CorrectionReconcileStatusV1::Pending);
      assert(successor.commit_raw_correction(reverse).ack==
             execution::AckLevel::DurableCommitted);
      assert(early_successor->state(original_stream,early_history,
          early_current)==
          source_retirement::RetirementSourceStateV1::RetirementPending);
      assert(!early_successor->rebuild_position(early_history,early_current));
      assert(!early_successor->read_combined(
          early_history,early_current,{1,10,99}));
      const contracts::ExecutionIntentV1 blocked{
          101,1,10,300,7,99,contracts::Side::Buy,100,1,0};
      assert(risk.admit(100,blocked).status==
             risk::AdmissionStatusV1::CorrectionPending);
      assert(risk::ExternalCorrectionReconcilerV1::reconcile(
          risk,oms,original,successor,initial,pending_recovery,1,fill,reverse)==
          risk::CorrectionReconcileStatusV1::Pending);
      assert(oms.snapshot(1,901)->executed==4 &&
             !risk.reserved_lots({1,10,99}) &&
             risk.admit(100,blocked).status==
                 risk::AdmissionStatusV1::CorrectionPending);
      assert(initial.commit(reverse)==
             execution::CorrectionStatusV2::DurableCommitted);
      assert(initial.file_identity());
      identity=*initial.file_identity();
    }
    execution::DurableCorrectionJournalV2 corrections(
        correction_path,execution::CorrectionJournalOpenModeV2::RecoverExisting,
        identity);
    const execution_flow::CorrectionBindingV2 logical{
        reverse.target,reverse.target_source_key,reverse.source_key,900,93};
    const auto binding=execution_flow::bind_correction_file(logical,corrections);
    assert(binding);
    execution_flow::DurableCorrectionRecoveryV2 recovery(recovery_path,*binding);
    auto wrong=reverse;
    wrong.target.execution_id=501;
    assert(risk::ExternalCorrectionReconcilerV1::reconcile(
        risk,oms,original,successor,corrections,recovery,1,fill,wrong)==
        risk::CorrectionReconcileStatusV1::Conflict);
    assert(oms.snapshot(1,901)->executed==4 && !recovery.checkpointed());
    assert(risk::ExternalCorrectionReconcilerV1::reconcile(
        risk,oms,original,successor,corrections,recovery,2,fill,reverse)==
        risk::CorrectionReconcileStatusV1::Conflict);
    assert(oms.snapshot(1,901)->executed==4 && !recovery.checkpointed());
    assert(risk.register_pending_correction(1,fill,successor,reverse,
        corrections,recovery));
    std::filesystem::copy_file(risk_path,pending_risk_path);
    auto next=intent;
    next.intent_id=101;
    next.open_quantity_lots=1;
    assert(risk.admit(100,next).status==
           risk::AdmissionStatusV1::CorrectionPending);
    assert(recovery.reconcile(original,successor,corrections,oms)==
           execution_flow::CorrectionFlowStatusV2::Applied);
    assert(risk.admit(100,next).status==
           risk::AdmissionStatusV1::CorrectionPending);
    assert(recovery.checkpointed() && oms.snapshot(1,901)->executed==0);
    assert(recovery.reconcile(original,successor,corrections,oms)==
           execution_flow::CorrectionFlowStatusV2::Replay);
    assert(risk::ExternalCorrectionReconcilerV1::reconcile(
        risk,oms,original,successor,corrections,recovery,1,fill,reverse)==
        risk::CorrectionReconcileStatusV1::Applied);
    assert(risk.reserved_lots({1,10,99})==4);
    assert(successor.append_non_economic({702,1,7,90,2,801,701,1}).ack==
           execution::AckLevel::BusinessApplied);
    auto later_fill=fill;
    later_fill.envelope={703,1,7,90,3,802,702,1};
    later_fill.execution_id=502;
    later_fill.quantity_lots=1;
    assert(successor.append(later_fill).ack==
           execution::AckLevel::BusinessApplied);
    assert(risk.register_fill(1,94,later_fill,oms,successor));
    assert(oms.apply_external_fill_v2(94,1,7,4001,801,502,1)==
           oms::Status::Ok);
    assert(risk.consume_fill(1,later_fill,successor)==
           risk::ConsumeStatusV1::Applied);
    assert(risk.reserved_lots({1,10,99})==3);
    assert(oms.request_cancel_external(95,1,801)==oms::Status::Ok);
    const contracts::ExternalCancelConfirmedV1 cancel{
        {704,1,7,90,4,803,703,1},7,4001,8002,95,
        10,901,1,801,99,contracts::Side::Buy,3};
    assert(successor.append_cancel_confirmed(cancel).ack==
           execution::AckLevel::BusinessApplied);
    assert(risk.register_cancel(1,96,cancel,oms,successor));
    assert(oms.confirm_cancel_external_v2(96,cancel)==oms::Status::Ok);
    assert(risk.transfer_cancel(1,cancel,successor)==
           risk::CancelStatusV1::Applied);
    assert(risk.oms_consistent(oms));
    const auto classified=successor.classify_raw_correction(
        reverse,corrections);
    assert(classified==execution::RawCorrectionClassificationStatusV1::Classified ||
           classified==execution::RawCorrectionClassificationStatusV1::Replay);
    const std::vector<const execution::ExecutionIngressJournal*> opened{
        &original,&successor};
    {
      runtime::HotPathIoScopeV1 owner_scope;
      assert(!risk.discover_unreconciled(oms,opened));
      assert(!risk.discover_unreconciled_cancels(oms,opened));
    }
    const auto pending_fills=risk.discover_unreconciled(oms,opened);
    const auto pending_cancels=risk.discover_unreconciled_cancels(oms,opened);
    assert(pending_fills && pending_fills->empty());
    assert(pending_cancels && pending_cancels->empty());
    assert(risk.applied_corrections_snapshot()->size()==1);
    bool fail_sync=true;
    risk::DurableRiskConsumerCheckpointV1 uncertain(
        dir/"uncertain.grcp",78,
        risk::RiskConsumerCheckpointOpenModeV1::CreateIfMissing,
        [&](int) { return fail_sync ? -1 : 0; });
    assert(uncertain.healthy());
    assert(!uncertain.capture(*manifest,registry,risk,oms,
        {&original,&successor},{{&corrections,&recovery}}));
    assert(!uncertain.healthy());
    fail_sync=false;
    int sync_attempts=0;
    risk::DurableRiskConsumerCheckpointV1 uncertain_marker(
        dir/"uncertain-marker.grcp",80,
        risk::RiskConsumerCheckpointOpenModeV1::CreateIfMissing,
        [&](int) { return ++sync_attempts==2 ? -1 : 0; });
    assert(uncertain_marker.healthy());
    assert(!uncertain_marker.capture(*manifest,registry,risk,oms,
        {&original,&successor},{{&corrections,&recovery}}));
    assert(sync_attempts==2 && !uncertain_marker.healthy());
    risk::DurableRiskConsumerCheckpointV1 checkpoint(checkpoint_path,77);
    assert(checkpoint.healthy());
    assert(checkpoint.capture(*manifest,registry,risk,oms,
        {&original,&successor},{{&corrections,&recovery}}));
    assert(checkpoint.verify(*manifest,registry,risk,oms,
        {&original,&successor},{{&corrections,&recovery}}));
    positions::DurablePositionCheckpointV2 position(
        dir/"position.gpc2",79);
    const positions::CorrectionSourceLocationV2 location{
        successor_stream,correction_path,recovery_path};
    const std::vector<positions::OpenedCorrectionSourceV2> opened_correction{
        {successor_stream,&corrections,&recovery}};
    assert(position.capture(1,*manifest,registry,oms,{location},opened,
        opened_correction));
    assert(position.verify(*manifest,registry,oms,{location},opened,
        opened_correction));
    assert(!position.verify(*manifest,registry,oms,{location},{},
        opened_correction));
    assert(checkpoint.verify(*manifest,registry,risk,oms,
        opened,{{&corrections,&recovery}}));
    early_current.risk_corrections={{&corrections,&recovery}};
    early_current.position_corrections={location};
    assert(early_successor->state(original_stream,early_history,
        early_current)!=source_retirement::RetirementSourceStateV1::
            RetiredHistory);
    assert(early_risk.capture(*manifest,registry,risk,oms,opened,
        {{&corrections,&recovery}}));
    assert(early_position.capture(1,*manifest,registry,oms,{location},opened,
        opened_correction));
    assert(early_successor->state(original_stream,early_history,
        early_current)==source_retirement::RetirementSourceStateV1::
            RetiredHistory);
    const auto late_rebuilt=early_successor->rebuild_position(
        early_history,early_current,opened_correction);
    assert(late_rebuilt && late_rebuilt->delta_lots(1,10,99)==1);
    const auto late_combined=early_successor->read_combined(
        early_history,early_current,{1,10,99},opened_correction);
    assert(late_combined);
    assert(late_combined->position.delta_lots(1,10,99)==1);
    assert(late_combined->risk_reserved_lots==3);
    assert(late_combined->position.snapshot_token() &&
           late_combined->risk_journal_cut==*risk.journal_position() &&
           late_combined->risk_checkpoint_cut==
               *early_risk.validated_checkpoint_file_cut() &&
           late_combined->position_checkpoint_cut==
               *early_position.validated_checkpoint_file_cut());
    const source_retirement::RetirementReadinessInputsV1 readiness_inputs{
        *manifest,registry,original,*terminal,producer,oms,risk,
        checkpoint,position,opened,{{&corrections,&recovery}},{location}};
    const auto readiness=source_retirement::RetirementReadinessV1::capture(
        readiness_inputs);
    assert(readiness && readiness->matches_exact(readiness_inputs));
    const auto transition=source_retirement::DurableRetirementTransitionV1::
        publish(dir/"corrected.gtrt",*readiness,readiness_inputs);
    assert(transition);
    const source_retirement::RetirementHistoryInputsV1 history_inputs{
        *manifest,registry,original,*terminal,producer,opened};
    assert(source_retirement::validates_retirement_history_v1(
        *transition,history_inputs));
    transition_cut=transition->bound_cut();
    const auto successor_manifest=
        source_retirement::DurableSuccessorManifestV1::publish(
            dir/"successor.gtm4",*transition,history_inputs,readiness_inputs);
    assert(successor_manifest);
    const auto rebuilt=successor_manifest->rebuild_position(
        history_inputs,readiness_inputs,opened_correction);
    assert(rebuilt && rebuilt->delta_lots(1,10,99)==1);
    auto missing_correction=readiness_inputs;
    missing_correction.position_corrections.clear();
    assert(!source_retirement::RetirementReadinessV1::capture(
        missing_correction));
    const auto checkpoint_cut=checkpoint.validated_checkpoint_file_cut();
    assert(checkpoint_cut && (*checkpoint_cut)[2]==
        std::filesystem::file_size(checkpoint_path));
    const auto unrelated=execution_flow::DurableSourceManifestV1::publish(
        dir/"unrelated.gtm",1,registry,{original_stream,successor_stream});
    assert(unrelated);
    assert(!checkpoint.capture(*unrelated,registry,risk,oms,
        {&original,&successor},{{&corrections,&recovery}}));
    const auto checkpoint_size=std::filesystem::file_size(checkpoint_path);
    std::filesystem::resize_file(checkpoint_path,checkpoint_size-1);
    assert(!checkpoint.validated_checkpoint_file_cut());
    assert(!readiness->matches_exact(readiness_inputs));
    assert(!source_retirement::validates_retirement_history_v1(
        *transition,history_inputs));
    assert(!checkpoint.verify(*manifest,registry,risk,oms,
        {&original,&successor},{{&corrections,&recovery}}));
    const int checkpoint_fd=::open(checkpoint_path.c_str(),O_WRONLY);
    assert(checkpoint_fd>=0);
    const std::uint8_t last_marker_byte=0x54;
    assert(::pwrite(checkpoint_fd,&last_marker_byte,1,
                    static_cast<off_t>(checkpoint_size-1))==1);
    assert(::fsync(checkpoint_fd)==0);
    ::close(checkpoint_fd);
    assert(checkpoint.verify(*manifest,registry,risk,oms,
        {&original,&successor},{{&corrections,&recovery}}));
    assert(checkpoint.validated_checkpoint_file_cut()==checkpoint_cut);
    assert(readiness->matches_exact(readiness_inputs));
    assert(source_retirement::validates_retirement_history_v1(
        *transition,history_inputs));
  }
  {
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto first=execution_flow::DurableSourceManifestV1::recover(
        dir/"first.gtm");
    assert(first);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover_next(
        manifest_path,*first,registry);
    assert(manifest);
    risk::DurableQuantityRiskLedgerV1 pending(pending_risk_path,*manifest,
        registry,risk::RiskJournalOpenModeV1::RecoverExisting);
    const contracts::ExecutionIntentV1 next{
        101,1,10,300,7,99,contracts::Side::Buy,100,1,0};
    assert(pending.healthy() && !pending.reserved_lots({1,10,99}));
    assert(pending.admit(100,next).status==
           risk::AdmissionStatusV1::CorrectionPending);
  }
  {
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto first=execution_flow::DurableSourceManifestV1::recover(
        dir/"first.gtm");
    assert(first);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover_next(
        manifest_path,*first,registry);
    assert(manifest);
    oms::DurableReservationLedger oms(oms_path);
    execution::DurableCorrectionJournalV2 corrections(
        correction_path,execution::CorrectionJournalOpenModeV2::RecoverExisting,
        identity);
    execution_flow::DurableCorrectionRecoveryV2 recovery(recovery_path);
    const risk::RiskCorrectionEvidenceV1 evidence{
        nullptr,&corrections,&recovery,&oms};
    risk::DurableQuantityRiskLedgerV1 risk(risk_path,*manifest,registry,
        risk::RiskJournalOpenModeV1::RecoverExisting,{evidence});
    assert(risk.healthy() && risk.reserved_lots({1,10,99})==3);
    execution::ExecutionIngressJournal original(
        original_path,original_stream,{},execution::IngressOpenMode::RecoverExisting);
    execution::ExecutionIngressJournal successor(
        successor_path,successor_stream,{},execution::IngressOpenMode::RecoverExisting);
    assert(risk::ExternalCorrectionReconcilerV1::reconcile(
        risk,oms,original,successor,corrections,recovery,1,fill,reverse)==
        risk::CorrectionReconcileStatusV1::Replay);
    risk::DurableRiskConsumerCheckpointV1 checkpoint(checkpoint_path,77,
        risk::RiskConsumerCheckpointOpenModeV1::RecoverExisting);
    assert(checkpoint.healthy());
    assert(checkpoint.verify(*manifest,registry,risk,oms,
        {&original,&successor},{{&corrections,&recovery}}));
    positions::DurablePositionCheckpointV2 position(
        dir/"position.gpc2",79,
        positions::PositionCheckpointOpenModeV2::RecoverExisting);
    gateway_sim::SimulatedProducerEpochV1 producer(
        dir/"old.gtp",original,registry,
        gateway_sim::SimulatedProducerOpenModeV1::RecoverExisting);
    const auto terminal=gateway_sim::SimulatedTerminalCandidateV1::recover(
        dir/"old.gtt");
    assert(position.healthy() && terminal &&
           producer.closed_and_matches(*terminal));
    const positions::CorrectionSourceLocationV2 location{
        successor_stream,correction_path,recovery_path};
    const std::vector<positions::OpenedCorrectionSourceV2> opened_correction{
        {successor_stream,&corrections,&recovery}};
    const source_retirement::RetirementReadinessInputsV1 current{
        *manifest,registry,original,*terminal,producer,oms,risk,
        checkpoint,position,{&original,&successor},
        {{&corrections,&recovery}},{location}};
    const source_retirement::RetirementHistoryInputsV1 history{
        *manifest,registry,original,*terminal,producer,{&original,&successor}};
    const auto transition=source_retirement::DurableRetirementTransitionV1::
        recover_bound(dir/"corrected.gtrt",transition_cut);
    assert(transition);
    const auto successor_manifest=
        source_retirement::DurableSuccessorManifestV1::recover(
            dir/"successor.gtm4",*transition,history);
    assert(successor_manifest);
    const auto rebuilt=successor_manifest->rebuild_position(
        history,current,opened_correction);
    assert(rebuilt && rebuilt->delta_lots(1,10,99)==1);
    const auto early_transition=source_retirement::
        DurableRetirementTransitionV1::recover_bound(
            dir/"early.gtrt",early_transition_cut);
    assert(early_transition);
    const auto early_successor=source_retirement::
        DurableSuccessorManifestV1::recover(
            dir/"early.gtm4",*early_transition,history);
    assert(early_successor);
    const auto late_rebuilt=early_successor->rebuild_position(
        history,current,opened_correction);
    assert(late_rebuilt && late_rebuilt->delta_lots(1,10,99)==1);
    const auto late_combined=early_successor->read_combined(
        history,current,{1,10,99},opened_correction);
    assert(late_combined && late_combined->position.delta_lots(1,10,99)==1 &&
           late_combined->risk_reserved_lots==3);
    assert(late_combined->position.snapshot_token() &&
           late_combined->risk_journal_cut==*risk.journal_position() &&
           late_combined->risk_checkpoint_cut==
               *checkpoint.validated_checkpoint_file_cut());
    risk::DurableRiskConsumerCheckpointV1 uncertain_recovered(
        dir/"uncertain.grcp",78,
        risk::RiskConsumerCheckpointOpenModeV1::RecoverExisting);
    assert(!uncertain_recovered.healthy() &&
           uncertain_recovered.status()==
               risk::RiskConsumerCheckpointStatusV1::Corrupt);
    risk::DurableRiskConsumerCheckpointV1 marker_recovered(
        dir/"uncertain-marker.grcp",80,
        risk::RiskConsumerCheckpointOpenModeV1::RecoverExisting);
    assert(marker_recovered.healthy());
    assert(marker_recovered.verify(*manifest,registry,risk,oms,
        {&original,&successor},{{&corrections,&recovery}}));
    for (const auto& bound: {risk_path,oms_path,correction_path,
                             recovery_path}) {
      const auto moved=std::filesystem::path(bound.string()+".moved");
      std::filesystem::rename(bound,moved);
      assert(!checkpoint.verify(*manifest,registry,risk,oms,
          {&original,&successor},{{&corrections,&recovery}}));
      std::filesystem::copy_file(moved,bound);
      assert(!checkpoint.verify(*manifest,registry,risk,oms,
          {&original,&successor},{{&corrections,&recovery}}));
      std::filesystem::remove(bound);
      std::filesystem::rename(moved,bound);
      assert(checkpoint.verify(*manifest,registry,risk,oms,
          {&original,&successor},{{&corrections,&recovery}}));
    }
    const int changed_fd=::open(oms_path.c_str(),O_RDWR);
    assert(changed_fd>=0);
    std::uint8_t saved_byte{};
    assert(::pread(changed_fd,&saved_byte,1,16)==1);
    const std::uint8_t changed_byte=saved_byte^0x01;
    assert(::pwrite(changed_fd,&changed_byte,1,16)==1);
    assert(::fsync(changed_fd)==0);
    assert(!checkpoint.verify(*manifest,registry,risk,oms,
        {&original,&successor},{{&corrections,&recovery}}));
    assert(::pwrite(changed_fd,&saved_byte,1,16)==1);
    assert(::fsync(changed_fd)==0);
    ::close(changed_fd);
    assert(checkpoint.verify(*manifest,registry,risk,oms,
        {&original,&successor},{{&corrections,&recovery}}));
    for (const auto& bound: {risk_path,oms_path,correction_path,
                             recovery_path}) {
      const auto size=std::filesystem::file_size(bound);
      std::filesystem::resize_file(bound,size-1);
      assert(!checkpoint.verify(*manifest,registry,risk,oms,
          {&original,&successor},{{&corrections,&recovery}}));
      const int fd=::open(bound.c_str(),O_WRONLY);
      assert(fd>=0);
      const std::uint8_t marker_tail=0x54;
      assert(::pwrite(fd,&marker_tail,1,static_cast<off_t>(size-1))==1);
      assert(::fsync(fd)==0);
      ::close(fd);
      assert(checkpoint.verify(*manifest,registry,risk,oms,
          {&original,&successor},{{&corrections,&recovery}}));
    }
    const auto registry_size=std::filesystem::file_size(registry_path);
    execution::ExecutionIngressJournal added(dir/"added.gtw",{1,90,7,44});
    assert(added.healthy());
    risk::DurableRiskConsumerCheckpointV1 racing(dir/"racing.grcp",79,
        risk::RiskConsumerCheckpointOpenModeV1::CreateIfMissing,
        [&](int) { return registry.register_source(added) ? 0 : -1; });
    assert(racing.healthy());
    assert(!racing.capture(*manifest,registry,risk,oms,
        {&original,&successor},{{&corrections,&recovery}}));
    std::filesystem::resize_file(registry_path,registry_size);
    const auto old_gtc_size=std::filesystem::file_size(correction_path);
    auto orphan=reverse;
    orphan.source_event_id=702;
    orphan.source_key.event_id=702;
    orphan.producer_sequence=2;
    orphan.correction_id=901;
    orphan.target.execution_id=501;
    assert(corrections.commit(orphan)==
           execution::CorrectionStatusV2::DurableCommitted);
    assert(!checkpoint.capture(*manifest,registry,risk,oms,
        {&original,&successor},{{&corrections,&recovery}}));
    std::filesystem::resize_file(correction_path,old_gtc_size);
  }
  // A newly durable raw record has no GRK pending frame. Restart must still
  // withhold admission until that record is classified and reconciled.
  {
    execution::ExecutionIngressJournal successor(
        successor_path,successor_stream,{},execution::IngressOpenMode::RecoverExisting);
    auto unbound=reverse;
    unbound.source_event_id=705;
    unbound.source_key.event_id=705;
    unbound.producer_sequence=5;
    // Same logical key, different raw source event: key-only matching must
    // not mistake this for the already applied GRK2 result.
    assert(successor.commit_raw_correction(unbound).ack==
           execution::AckLevel::DurableCommitted);
  }
  {
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto first=execution_flow::DurableSourceManifestV1::recover(
        dir/"first.gtm");
    assert(first);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover_next(
        manifest_path,*first,registry);
    assert(manifest);
    oms::DurableReservationLedger oms(oms_path);
    execution::DurableCorrectionJournalV2 corrections(
        correction_path,execution::CorrectionJournalOpenModeV2::RecoverExisting,
        identity);
    execution_flow::DurableCorrectionRecoveryV2 recovery(recovery_path);
    const risk::RiskCorrectionEvidenceV1 evidence{
        nullptr,&corrections,&recovery,&oms};
    risk::DurableQuantityRiskLedgerV1 risk(risk_path,*manifest,registry,
        risk::RiskJournalOpenModeV1::RecoverExisting,{evidence});
    const contracts::ExecutionIntentV1 next{
        101,1,10,300,7,99,contracts::Side::Buy,100,1,0};
    assert(risk.healthy());
    assert(risk.admit(100,next).status==
           risk::AdmissionStatusV1::CorrectionPending);
    execution::ExecutionIngressJournal original(
        original_path,original_stream,{},execution::IngressOpenMode::RecoverExisting);
    execution::ExecutionIngressJournal successor(
        successor_path,successor_stream,{},execution::IngressOpenMode::RecoverExisting);
    risk::DurableRiskConsumerCheckpointV1 checkpoint(checkpoint_path,77,
        risk::RiskConsumerCheckpointOpenModeV1::RecoverExisting);
    assert(checkpoint.healthy());
    assert(!checkpoint.verify(*manifest,registry,risk,oms,
        {&original,&successor},{{&corrections,&recovery}}));
  }
  {
    const auto torn=dir/"torn.grcp";
    std::filesystem::copy_file(checkpoint_path,torn);
    std::filesystem::resize_file(torn,std::filesystem::file_size(torn)+1);
    risk::DurableRiskConsumerCheckpointV1 recovered(torn,77,
        risk::RiskConsumerCheckpointOpenModeV1::RecoverExisting);
    assert(!recovered.healthy() &&
           recovered.status()==risk::RiskConsumerCheckpointStatusV1::Corrupt);
  }
  std::filesystem::remove_all(dir);
}
