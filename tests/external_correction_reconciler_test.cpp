#include <gtrader/execution_flow/durable_correction_recovery_v2.hpp>
#include <gtrader/risk/external_correction_reconciler_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <unistd.h>

void test_external_correction(bool reconciled,bool legacy_fill_command=false) {
  using namespace gtrader;
  std::string pattern="/tmp/gtrader-external-correction-XXXXXX";
  assert(::mkdtemp(pattern.data()));
  const std::filesystem::path dir(pattern);
  const execution::IngressStreamV1 original_stream{1,90,7,42};
  const execution::IngressStreamV1 successor_stream{1,90,7,43};
  const execution::TradeReportV1 fill{
      {700,1,7,90,10,800,700,1},500,901,1,10,4001,7,99,
      contracts::Side::Buy,4,90};
  bool authority_valid=true,withdraw_on_successor=false;
  std::uint64_t authority_reservation=801;
  const execution::TradeReportV1 successor_fill{
      {703,1,7,90,1,800,700,1},501,902,1,10,4002,7,99,
      contracts::Side::Buy,1,90};
  const auto verifier=[&](const execution::TradeReportV1& report,
      const execution::IngressReconciliationWitnessV1& witness) {
    using Verification=execution::IngressReconciliationVerificationV1;
    if (report.execution_id==successor_fill.execution_id &&
        witness.authority_bytes==std::vector<std::uint8_t>{4}) {
      if (withdraw_on_successor) authority_reservation=0;
      return Verification(true);
    }
    if (!authority_valid || report.execution_id!=fill.execution_id ||
        witness.authority_bytes!=std::vector<std::uint8_t>{1,2,3})
      return Verification(false);
    return authority_reservation
        ? Verification::for_external_reservation(authority_reservation)
        : Verification(true);
  };
  execution::ExecutionCorrectionV2 reverse{
      701,1,7,90,43,reconciled ? 2U : 1U,900,700,{1,7,4001,500},0,1,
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
  const auto pending_risk_path=dir/"pending-risk.grk";
  execution::CorrectionFileIdentityV2 identity{};
  {
    execution::ExecutionIngressJournal original(original_path,original_stream);
    execution::ExecutionIngressJournal successor(successor_path,successor_stream);
    execution_flow::DurableIngressSourceRegistry registry(registry_path);
    assert(original.healthy() && successor.healthy());
    assert(registry.register_source(original));
    assert(registry.register_source(successor));
    assert(execution_flow::DurableSourceManifestV1::publish(
        manifest_path,1,registry,{original_stream,successor_stream}));
  }
  if (reconciled) {
    {
      execution::ExecutionIngressJournal successor(successor_path,
          successor_stream,{},execution::IngressOpenMode::RecoverExisting,{},
          [](const execution::TradeReportV1&) { return false; });
      assert(successor.commit_raw_trade(successor_fill).status==
             execution::IngressAppendStatus::RawDurable);
    }
    execution::ExecutionIngressJournal pending(successor_path,successor_stream,
        {},execution::IngressOpenMode::RecoverExisting,{},{},verifier);
    const auto cut=pending.validated_unclassified_raw_cut();
    assert(cut && pending.reconcile_unclassified_raw({1,*cut,{4}}).status==
           execution::IngressAppendStatus::ReconciliationCommitted);
  }
  {
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover(
        manifest_path);
    assert(manifest);
    risk::DurableQuantityRiskLedgerV1 risk(risk_path,*manifest,registry,
        risk::RiskJournalOpenModeV1::CreateIfMissing,{},verifier);
    execution::ExecutionIngressJournal successor(
        successor_path,successor_stream,{},
        execution::IngressOpenMode::RecoverExisting,{},{},verifier);
    oms::DurableReservationLedger oms(oms_path);
    assert(risk.healthy() && successor.healthy() &&
           oms.healthy());
    assert(risk.set_limit({1,10,99},5));
    const contracts::ExecutionIntentV1 intent{
        100,1,10,300,7,99,contracts::Side::Buy,100,4,0};
    assert(risk.admit(1,intent).admission);
    assert(risk.bind_route(1,901,1,801));
    assert(oms.add({1,901,1,10,7,99,4,contracts::Side::Buy})==oms::Status::Ok);
    assert(oms.reserve_external(91,1,901,1,801,4)==oms::Status::Ok);
    if (reconciled) {
      {
        execution::ExecutionIngressJournal writer(original_path,original_stream,
            {},execution::IngressOpenMode::RecoverExisting,{},
            [](const execution::TradeReportV1&) { return false; });
        assert(writer.commit_raw_trade(fill).status==
               execution::IngressAppendStatus::RawDurable);
      }
      execution::ExecutionIngressJournal pending(original_path,original_stream,
          {},execution::IngressOpenMode::RecoverExisting,{}, {},verifier);
      const auto cut=pending.validated_unclassified_raw_cut();
      assert(cut && pending.reconcile_unclassified_raw({1,*cut,{1,2,3}})
          .status==execution::IngressAppendStatus::ReconciliationCommitted);
    }
    execution::ExecutionIngressJournal original(original_path,original_stream,
        {},execution::IngressOpenMode::RecoverExisting,{}, {},verifier);
    assert(original.healthy());
    if (!reconciled)
      assert(original.append(fill).ack==execution::AckLevel::BusinessApplied);
    assert(risk.register_fill(1,92,fill,oms,original));
    assert(oms.apply_external_fill_v2(legacy_fill_command ? 192 : 92,
                                      1,7,4001,801,500,4)==
           oms::Status::Ok);
    assert(risk.consume_fill(1,fill,original)==
           risk::ConsumeStatusV1::Applied);
    {
      execution::DurableCorrectionJournalV2 initial(correction_path);
      const execution_flow::CorrectionBindingV2 pending_binding{
          reverse.target,reverse.target_source_key,reverse.source_key,900,93};
      execution_flow::DurableCorrectionRecoveryV2 pending_recovery(
          dir/"pending.gtr",pending_binding);
      const auto before_owner_risk=risk.journal_position();
      const auto before_owner_oms=oms.journal_position();
      {
        runtime::HotPathIoScopeV1 owner_scope;
        const auto owner_result=risk::ExternalCorrectionReconcilerV1::reconcile(
            risk,oms,original,successor,initial,pending_recovery,1,fill,reverse);
        assert(owner_result==
               risk::CorrectionReconcileStatusV1::ForbiddenHotPath);
      }
      assert(risk.journal_position()==before_owner_risk &&
             oms.journal_position()==before_owner_oms &&
             !pending_recovery.checkpointed());
      assert(risk::ExternalCorrectionReconcilerV1::reconcile(
          risk,oms,original,successor,initial,pending_recovery,1,fill,reverse)==
          risk::CorrectionReconcileStatusV1::Pending);
      assert(successor.commit_raw_correction(reverse).ack==
             execution::AckLevel::DurableCommitted);
      const auto reject_unrelated_oms=[&](const char* name,
                                          std::uint64_t order_id,
                                          std::uint64_t fill_command) {
        oms::DurableReservationLedger unrelated_oms(dir/name);
        assert(unrelated_oms.add({1,order_id,1,10,7,99,4,contracts::Side::Buy})==
               oms::Status::Ok);
        assert(unrelated_oms.reserve_external(91,1,order_id,1,801,4)==oms::Status::Ok);
        assert(unrelated_oms.apply_external_fill_v2(fill_command,1,7,4001,801,500,4)==
               oms::Status::Ok);
        const auto risk_cut=risk.journal_position();
        const auto oms_cut=unrelated_oms.journal_position();
        assert(risk::ExternalCorrectionReconcilerV1::reconcile_verified(
            risk,unrelated_oms,original,successor,initial,pending_recovery,1,
            fill,reverse)==risk::CorrectionReconcileStatusV1::Conflict);
        assert(risk_cut && oms_cut && risk.journal_position()==risk_cut &&
               unrelated_oms.journal_position()==oms_cut &&
               !pending_recovery.checkpointed());
      };
      reject_unrelated_oms("wrong-command.omj",901,192);
      reject_unrelated_oms("wrong-order.omj",911,92);
      // V9 recovery already rejects copies because its marker binds the inode.
      if (!legacy_fill_command && !reconciled) {
        const auto copied_wal=dir/"copied-original.gtw";
        assert(std::filesystem::copy_file(original_path,copied_wal));
        execution::ExecutionIngressJournal copied(
            copied_wal,original_stream,{},execution::IngressOpenMode::RecoverExisting,
            {},{},verifier);
        assert(copied.healthy() && copied.durable_report_matches(fill));
        auto reused_binding=pending_binding;
        reused_binding.oms_command_id=91;
        execution_flow::DurableCorrectionRecoveryV2 reused_command(
            dir/"reused-command.gtr",reused_binding);
        const auto risk_cut=risk.journal_position();
        const auto oms_cut=oms.validated_journal_cut();
        assert(risk::ExternalCorrectionReconcilerV1::reconcile_verified(
            risk,oms,copied,successor,initial,pending_recovery,1,fill,reverse)==
               risk::CorrectionReconcileStatusV1::Conflict);
        assert(risk::ExternalCorrectionReconcilerV1::reconcile_verified(
            risk,oms,original,successor,initial,reused_command,1,fill,reverse)==
               risk::CorrectionReconcileStatusV1::Conflict);
        assert(risk_cut && oms_cut && risk.journal_position()==risk_cut &&
               oms.validated_journal_cut()==oms_cut &&
               !pending_recovery.checkpointed() && !reused_command.checkpointed());
      }
      if (reconciled) {
        const auto risk_cut=risk.journal_position();
        withdraw_on_successor=true;
        assert(!risk.register_pending_correction(1,fill,successor,reverse,
            initial,pending_recovery));
        assert(authority_reservation==0 && risk.journal_position()==risk_cut);
        withdraw_on_successor=false;
        authority_reservation=801;
      }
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
    if (reconciled) {
      const auto risk_cut=risk.journal_position();
      authority_valid=false;
      assert(!risk.register_pending_correction(1,fill,successor,reverse,
          corrections,recovery));
      authority_valid=true;
      assert(risk.journal_position()==risk_cut);
    }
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
    if (reconciled) {
      const auto risk_cut=risk.journal_position();
      authority_valid=false;
      assert(risk.apply_correction(1,fill,successor,reverse,corrections,
          recovery,oms)==risk::RiskCorrectionStatusV1::EvidenceUnavailable);
      authority_valid=true;
      assert(risk.journal_position()==risk_cut);
      const auto oms_cut=oms.journal_position();
      withdraw_on_successor=true;
      assert(risk.apply_correction(1,fill,successor,reverse,corrections,
          recovery,oms)==risk::RiskCorrectionStatusV1::EvidenceUnavailable);
      assert(authority_reservation==0 && risk.journal_position()==risk_cut &&
             oms.journal_position()==oms_cut);
      withdraw_on_successor=false;
      authority_reservation=801;
      {
        std::ifstream stream(original_path,std::ios::binary);
        assert(stream);
        const std::string saved(std::istreambuf_iterator<char>{stream},{});
        assert(!saved.empty());
        stream.close();
        std::filesystem::resize_file(original_path,0);
        assert(!risk.correction_eligible(1,fill,reverse,93));
        assert(risk.apply_correction(1,fill,successor,reverse,corrections,
            recovery,oms)==risk::RiskCorrectionStatusV1::EvidenceUnavailable);
        assert(risk.journal_position()==risk_cut &&
               oms.journal_position()==oms_cut);
        std::ofstream restored(original_path,std::ios::binary);
        assert(restored.write(saved.data(),
                              static_cast<std::streamsize>(saved.size())));
        restored.close();
        assert(restored && original.durable_report_matches(fill));
      }
      for (const std::uint64_t reservation : {0,802}) {
        authority_reservation=reservation;
        assert(original.durable_report_matches(fill));
        assert(risk.apply_correction(1,fill,successor,reverse,corrections,
            recovery,oms)==risk::RiskCorrectionStatusV1::EvidenceUnavailable);
        assert(!risk.correction_eligible(1,fill,reverse,93));
        assert(!risk.register_pending_correction(1,fill,successor,reverse,
            corrections,recovery));
        assert(risk.journal_position()==risk_cut &&
               oms.journal_position()==oms_cut);
      }
      authority_reservation=801;
    }
    assert(recovery.reconcile(original,successor,corrections,oms)==
           execution_flow::CorrectionFlowStatusV2::Replay);
    assert(risk::ExternalCorrectionReconcilerV1::reconcile(
        risk,oms,original,successor,corrections,recovery,1,fill,reverse)==
        risk::CorrectionReconcileStatusV1::Applied);
    assert(risk.reserved_lots({1,10,99})==4);
    if (reconciled) {
      const auto risk_cut=risk.journal_position();
      withdraw_on_successor=true;
      assert(risk.apply_correction(1,fill,successor,reverse,corrections,
          recovery,oms)==risk::RiskCorrectionStatusV1::EvidenceUnavailable);
      assert(authority_reservation==0 && risk.journal_position()==risk_cut);
      withdraw_on_successor=false;
      authority_reservation=801;
      assert(risk.apply_correction(1,fill,successor,reverse,corrections,
          recovery,oms)==risk::RiskCorrectionStatusV1::Replay);
    }
  }
  {
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover(
        manifest_path);
    assert(manifest);
    risk::DurableQuantityRiskLedgerV1 pending(pending_risk_path,*manifest,
        registry,risk::RiskJournalOpenModeV1::RecoverExisting,{},verifier);
    const contracts::ExecutionIntentV1 next{
        101,1,10,300,7,99,contracts::Side::Buy,100,1,0};
    assert(pending.healthy() && !pending.reserved_lots({1,10,99}));
    assert(pending.admit(100,next).status==
           risk::AdmissionStatusV1::CorrectionPending);
  }
  {
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover(
        manifest_path);
    assert(manifest);
    oms::DurableReservationLedger oms(oms_path);
    execution::DurableCorrectionJournalV2 corrections(
        correction_path,execution::CorrectionJournalOpenModeV2::RecoverExisting,
        identity);
    execution_flow::DurableCorrectionRecoveryV2 recovery(recovery_path);
    const risk::RiskCorrectionEvidenceV1 evidence{
        nullptr,&corrections,&recovery,&oms};
    risk::DurableQuantityRiskLedgerV1 risk(risk_path,*manifest,registry,
        risk::RiskJournalOpenModeV1::RecoverExisting,{evidence},verifier);
    assert(risk.healthy() && risk.reserved_lots({1,10,99})==4);
    execution::ExecutionIngressJournal original(
        original_path,original_stream,{},execution::IngressOpenMode::RecoverExisting,
        {},{},verifier);
    execution::ExecutionIngressJournal successor(
        successor_path,successor_stream,{},
        execution::IngressOpenMode::RecoverExisting,{},{},verifier);
    const auto verified=risk::ExternalCorrectionReconcilerV1::reconcile_verified(
        risk,oms,original,successor,corrections,recovery,1,fill,reverse);
    if (legacy_fill_command) {
      assert(verified==risk::CorrectionReconcileStatusV1::Conflict);
      assert(risk::ExternalCorrectionReconcilerV1::reconcile(
          risk,oms,original,successor,corrections,recovery,1,fill,reverse)==
          risk::CorrectionReconcileStatusV1::Replay);
    } else {
      assert(verified==risk::CorrectionReconcileStatusV1::Replay);
    }
  }
  // A newly durable raw record has no GRK pending frame. Restart must still
  // withhold admission until that record is classified and reconciled.
  {
    execution::ExecutionIngressJournal successor(
        successor_path,successor_stream,{},
        execution::IngressOpenMode::RecoverExisting,{},{},verifier);
    auto unbound=reverse;
    unbound.source_event_id=702;
    unbound.source_key.event_id=702;
    unbound.producer_sequence=reverse.producer_sequence+1;
    // Same logical key, different raw source event: key-only matching must
    // not mistake this for the already applied GRK2 result.
    assert(successor.commit_raw_correction(unbound).ack==
           execution::AckLevel::DurableCommitted);
  }
  {
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover(
        manifest_path);
    assert(manifest);
    oms::DurableReservationLedger oms(oms_path);
    execution::DurableCorrectionJournalV2 corrections(
        correction_path,execution::CorrectionJournalOpenModeV2::RecoverExisting,
        identity);
    execution_flow::DurableCorrectionRecoveryV2 recovery(recovery_path);
    const risk::RiskCorrectionEvidenceV1 evidence{
        nullptr,&corrections,&recovery,&oms};
    risk::DurableQuantityRiskLedgerV1 risk(risk_path,*manifest,registry,
        risk::RiskJournalOpenModeV1::RecoverExisting,{evidence},verifier);
    const contracts::ExecutionIntentV1 next{
        101,1,10,300,7,99,contracts::Side::Buy,100,1,0};
    assert(risk.healthy());
    assert(risk.admit(100,next).status==
           risk::AdmissionStatusV1::CorrectionPending);
  }
  std::filesystem::remove_all(dir);
}

int main() {
  test_external_correction(false);
  test_external_correction(true);
  test_external_correction(false,true);
}
