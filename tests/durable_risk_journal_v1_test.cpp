#include <gtrader/risk/durable_quantity_risk_ledger_v1.hpp>
#include <gtrader/risk/durable_risk_consumer_checkpoint_v1.hpp>
#include <gtrader/risk/external_fill_reconciler_v1.hpp>
#include <gtrader/execution/durable_correction_journal_v2.hpp>
#include <gtrader/positions/durable_position_checkpoint_v2.hpp>
#include <gtrader/positions/position_delta_projection.hpp>
#include <gtrader/settlement/settlement_handoff_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <filesystem>
#include <fstream>
#include <fcntl.h>
#include <memory>
#include <string>
#include <vector>
#include <unistd.h>

void test_v7_reconciliation_unblocks_risk_admission() {
  using namespace gtrader;
  std::string pattern="/tmp/gtrader-risk-v7-reconciled-XXXXXX";
  assert(::mkdtemp(pattern.data()));
  const std::filesystem::path dir(pattern);
  const auto ingress_path=dir/"fills.gtw";
  const auto registry_path=dir/"sources.gts";
  const auto manifest_path=dir/"sources.gtm";
  const execution::IngressStreamV1 stream{1,90,7,42};
  const execution::TradeReportV1 fill{
      {700,1,7,90,1,100,70,1},500,901,1,10,4001,7,99,
      contracts::Side::Buy,4,100};
  {
    execution::ExecutionIngressJournal ingress(ingress_path,stream,{},
        execution::IngressOpenMode::CreateIfMissing,{},
        [](const execution::TradeReportV1&) { return false; });
    execution_flow::DurableIngressSourceRegistry registry(registry_path);
    assert(ingress.healthy() && registry.register_source(ingress));
    assert(execution_flow::DurableSourceManifestV1::publish(
        manifest_path,1,registry,{stream}));
  }
  execution_flow::DurableIngressSourceRegistry registry(
      registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
  const auto manifest=execution_flow::DurableSourceManifestV1::recover(
      manifest_path);
  assert(manifest && registry.healthy());
  bool authority_valid=true;
  const auto verifier=[&](const execution::TradeReportV1& candidate,
      const execution::IngressReconciliationWitnessV1& witness) {
    using Verification=execution::IngressReconciliationVerificationV1;
    if (!authority_valid || candidate.execution_id!=500 ||
        witness.authority_bytes!=std::vector<std::uint8_t>({1,2,3}))
      return Verification(false);
    return Verification::for_external_reservation(801);
  };
  auto risk=std::make_unique<risk::DurableQuantityRiskLedgerV1>(
      dir/"risk.grk",*manifest,registry,
      risk::RiskJournalOpenModeV1::CreateIfMissing,
      std::vector<risk::RiskCorrectionEvidenceV1>{},verifier);
  assert(risk->healthy() && risk->set_limit({1,10,99},5));
  oms::DurableReservationLedger oms(dir/"orders.omj");
  risk::DurableRiskConsumerCheckpointV1 risk_checkpoint(
      dir/"risk.grcp",77);
  positions::DurablePositionCheckpointV2 position_checkpoint(
      dir/"position.gpc2",75);
  assert(oms.healthy() && risk_checkpoint.healthy() &&
         position_checkpoint.healthy());
  {
    execution::ExecutionIngressJournal ingress(ingress_path,stream,{},
        execution::IngressOpenMode::RecoverExisting,{},
        [](const execution::TradeReportV1&) { return false; });
    assert(ingress.healthy());
    assert(risk_checkpoint.capture(*manifest,registry,*risk,oms,{&ingress},{}));
    assert(position_checkpoint.capture(1,*manifest,registry,oms,{},
        {&ingress}));
    assert(ingress.commit_raw_trade(fill).status==
           execution::IngressAppendStatus::RawDurable);
    assert(!risk_checkpoint.verify(*manifest,registry,*risk,oms,
        {&ingress},{}));
    assert(!position_checkpoint.verify(*manifest,registry,oms,{},
        {&ingress}));
    assert(!settlement::SettlementFactHandoffV1::read(
        *manifest,registry,oms,position_checkpoint,{}, {&ingress},{}));
  }
  const contracts::ExecutionIntentV1 intent{
      100,1,10,300,7,99,contracts::Side::Buy,100,4,0};
  assert(risk->admit(1,intent).status==
         risk::AdmissionStatusV1::CorrectionPending);
  {
    execution::ExecutionIngressJournal pending(ingress_path,stream,{},
        execution::IngressOpenMode::RecoverExisting,{}, {},verifier);
    assert(!pending.healthy() && pending.validated_unclassified_raw_cut());
    const execution::IngressReconciliationWitnessV1 witness{1,
        *pending.validated_unclassified_raw_cut(),{1,2,3}};
    assert(pending.reconcile_unclassified_raw(witness).status==
           execution::IngressAppendStatus::ReconciliationCommitted);
  }
  {
    execution::ExecutionIngressJournal recovered(ingress_path,stream,{},
        execution::IngressOpenMode::RecoverExisting,{}, {},verifier);
    assert(recovered.healthy() && recovered.ledger().snapshot().size()==1);
    authority_valid=false;
    assert(risk->admit(1,intent).status==
           risk::AdmissionStatusV1::CorrectionPending);
    authority_valid=true;
    const auto admitted=risk->admit(1,intent);
    assert(admitted.status==risk::AdmissionStatusV1::Accepted &&
           admitted.admission);
    const auto token=admitted.admission->token;
    assert(risk->bind_route(token,901,1,801));
    assert(oms.add({1,901,1,10,7,99,4,contracts::Side::Buy})==
           oms::Status::Ok);
    assert(oms.reserve_external(91,1,901,1,801,4)==oms::Status::Ok);
    assert(!risk_checkpoint.capture(*manifest,registry,*risk,oms,
        {&recovered},{}));
    const auto risk_cut=risk->journal_position();
    authority_valid=false;
    assert(!risk->register_fill(token,92,fill,oms,recovered));
    assert(risk->consume_fill(token,fill,recovered)==
           risk::ConsumeStatusV1::UnconfirmedFact);
    assert(risk->journal_position()==risk_cut);
    authority_valid=true;
    const auto risk_path=dir/"risk.grk";
    const auto moved_risk_path=dir/"risk-moved.grk";
    std::filesystem::rename(risk_path,moved_risk_path);
    {
      runtime::HotPathIoScopeV1 owner_scope;
      assert(!risk->register_fill(token,92,fill,oms,recovered));
      assert(risk->healthy());
      assert(risk->consume_fill(token,fill,recovered)==
             risk::ConsumeStatusV1::UnconfirmedFact);
      assert(risk::ExternalFillReconcilerV1::apply(
          *risk,oms,recovered,token,801,92,fill)==
          risk::FillReconcileStatusV1::RiskRejected);
      const execution_flow::OpenedIngressSourcesV1 no_sources;
      const auto batch=risk::ExternalFillReconcilerV1::apply_all_discovered(
          *risk,oms,no_sources);
      assert(batch.status==risk::FillBatchStatusV1::ForbiddenHotPath &&
             batch.completed==0);
    }
    assert(risk->healthy());
    std::filesystem::rename(moved_risk_path,risk_path);
    assert(risk->journal_position()==risk_cut);
    assert(risk::ExternalFillReconcilerV1::apply(
        *risk,oms,recovered,token,801,92,fill)==
        risk::FillReconcileStatusV1::Applied);
    assert(risk::ExternalFillReconcilerV1::apply(
        *risk,oms,recovered,token,801,92,fill)==
        risk::FillReconcileStatusV1::Replay);
    assert(oms.snapshot(1,901)->executed==4);
    assert(risk->reserved_lots({1,10,99})==0);
    assert(risk_checkpoint.capture(*manifest,registry,*risk,oms,
        {&recovered},{}));
    assert(position_checkpoint.capture(1,*manifest,registry,oms,{},
        {&recovered}));
    const auto handoff=settlement::SettlementFactHandoffV1::read(
        *manifest,registry,oms,position_checkpoint,{}, {&recovered},{});
    assert(handoff && handoff->lines().size()==1 &&
           handoff->lines().front().original.execution_id==fill.execution_id &&
           handoff->lines().front().effective_lots==fill.quantity_lots &&
           handoff->lines().front().effective_price_ticks==fill.price_ticks);
    execution::DurableCorrectionJournalV2 empty_corrections(dir/"empty.gtc");
    const auto direct=positions::PositionDeltaProjectionV2::rebuild(
        recovered,empty_corrections,oms);
    assert(direct && direct->delta_lots(1,10,99)==4);
    authority_valid=false;
    assert(!positions::PositionDeltaProjectionV2::rebuild(
        recovered,empty_corrections,oms));
    assert(!recovered.validated_complete_prefix_cut());
    assert(!positions::PositionDeltaProjectionV1::rebuild(recovered));
    assert(!position_checkpoint.verify(*manifest,registry,oms,{},
        {&recovered}));
    assert(!settlement::SettlementFactHandoffV1::read(
        *manifest,registry,oms,position_checkpoint,{}, {&recovered},{}));
    auto next=intent;
    next.intent_id++;
    assert(risk->admit(2,next).status==
           risk::AdmissionStatusV1::CorrectionPending);
  }
  risk.reset();
  authority_valid=true;
  assert(!positions::PositionDeltaProjectionV2::rebuild(
      *manifest,registry,oms,{}));
  const auto reopened_projection=positions::PositionDeltaProjectionV2::rebuild(
      *manifest,registry,oms,{},verifier);
  assert(reopened_projection && reopened_projection->delta_lots(1,10,99)==4 &&
         reopened_projection->snapshot_token());
  const auto checkpoint_path=dir/"position-reopen.gpc2";
  {
    positions::DurablePositionCheckpointV2 automatic(checkpoint_path,76,
        positions::PositionCheckpointOpenModeV2::CreateIfMissing,{},verifier);
    assert(automatic.capture(1,*manifest,registry,oms,{}));
    const auto cut=automatic.validated_checkpoint_file_cut();
    assert(cut && automatic.verify(*manifest,registry,oms,{}));
    authority_valid=false;
    assert(!automatic.capture(1,*manifest,registry,oms,{}) &&
           !automatic.verify(*manifest,registry,oms,{}) &&
           automatic.validated_checkpoint_file_cut()==cut);
  }
  {
    positions::DurablePositionCheckpointV2 automatic(checkpoint_path,76,
        positions::PositionCheckpointOpenModeV2::RecoverExisting,{},verifier);
    assert(automatic.healthy() && !automatic.verify(*manifest,registry,oms,{}));
    authority_valid=true;
    assert(automatic.verify(*manifest,registry,oms,{}));
  }
  authority_valid=false;
  assert(!positions::PositionDeltaProjectionV2::rebuild(
      *manifest,registry,oms,{},verifier));
  authority_valid=true;
  {
    risk::DurableQuantityRiskLedgerV1 unverified(dir/"risk.grk",*manifest,
        registry,risk::RiskJournalOpenModeV1::RecoverExisting);
    assert(!unverified.healthy());
  }
  risk::DurableQuantityRiskLedgerV1 reopened(dir/"risk.grk",*manifest,
      registry,risk::RiskJournalOpenModeV1::RecoverExisting,{},verifier);
  assert(reopened.healthy());
  {
    execution::ExecutionIngressJournal recovered(ingress_path,stream,{},
        execution::IngressOpenMode::RecoverExisting,{}, {},verifier);
    assert(recovered.healthy());
    assert(risk_checkpoint.verify(*manifest,registry,reopened,oms,
        {&recovered},{}));
    assert(position_checkpoint.verify(*manifest,registry,oms,{},
        {&recovered}));
    const auto handoff=settlement::SettlementFactHandoffV1::read(
        *manifest,registry,oms,position_checkpoint,{}, {&recovered},{});
    assert(handoff && handoff->lines().size()==1 &&
           handoff->lines().front().original.execution_id==fill.execution_id);
  }
  auto next=intent;
  next.intent_id++;
  next.open_quantity_lots=1;
  authority_valid=false;
  assert(reopened.admit(3,next).status==
         risk::AdmissionStatusV1::CorrectionPending);
  authority_valid=true;
  const auto next_admission=reopened.admit(3,next);
  assert(next_admission.status==risk::AdmissionStatusV1::Accepted &&
         next_admission.admission);
  {
    execution::ExecutionIngressJournal recovered(ingress_path,stream,{},
        execution::IngressOpenMode::RecoverExisting,{}, {},verifier);
    const auto token=next_admission.admission->token;
    const contracts::ExternalCancelConfirmedV1 cancel{
        {701,1,7,90,2,101,700,1},7,4001,8001,94,
        10,902,1,802,99,contracts::Side::Buy,1};
    assert(recovered.healthy() && reopened.bind_route(token,902,1,802));
    assert(oms.add({1,902,1,10,7,99,1,contracts::Side::Buy})==
           oms::Status::Ok);
    assert(oms.reserve_external(93,1,902,1,802,1)==oms::Status::Ok);
    assert(oms.request_cancel_external(94,1,802)==oms::Status::Ok);
    assert(recovered.append_cancel_confirmed(cancel).ack==
           execution::AckLevel::BusinessApplied);
    const auto before_registration=reopened.journal_position();
    authority_valid=false;
    assert(!reopened.register_cancel(token,95,cancel,oms,recovered));
    assert(reopened.journal_position()==before_registration);
    authority_valid=true;
    assert(reopened.register_cancel(token,95,cancel,oms,recovered));
    const auto before_transfer=reopened.journal_position();
    authority_valid=false;
    assert(reopened.transfer_cancel(token,cancel,recovered)==
           risk::CancelStatusV1::UnconfirmedFact);
    assert(reopened.journal_position()==before_transfer);
    authority_valid=true;
    assert(reopened.transfer_cancel(token,cancel,recovered)==
           risk::CancelStatusV1::Applied);
  }
  std::filesystem::remove_all(dir);
}

void test_mixed_v8_v9_risk_restart_requires_both_authorities() {
  using namespace gtrader;
  std::string pattern="/tmp/gtrader-risk-mixed-v8-v9-XXXXXX";
  assert(::mkdtemp(pattern.data()));
  const std::filesystem::path dir(pattern);
  const auto ingress_path=dir/"fills.gtw";
  const auto registry_path=dir/"sources.gts";
  const auto manifest_path=dir/"sources.gtm";
  const auto risk_path=dir/"risk.grk";
  const execution::IngressStreamV1 stream{1,90,7,42};
  const execution::TradeReportV1 legacy{
      {699,1,7,90,1,99,69,1},501,900,1,10,4001,7,99,
      contracts::Side::Buy,1,100};
  const execution::TradeReportV1 historical{
      {700,1,7,90,2,100,70,1},500,901,1,10,4001,7,99,
      contracts::Side::Buy,1,100};
  const auto admit_legacy=[](const execution::TradeReportV1& report) {
    return report.execution_id==501;
  };
  const auto verify_v9=[](const execution::TradeReportV1& report,
      const execution::IngressReconciliationWitnessV1& witness) {
    return report.execution_id==500 &&
           witness.authority_bytes==std::vector<std::uint8_t>({1,2,3});
  };
  {
    execution::ExecutionIngressJournal journal(ingress_path,stream);
    execution_flow::DurableIngressSourceRegistry registry(registry_path);
    assert(journal.healthy() && registry.register_source(journal));
    assert(execution_flow::DurableSourceManifestV1::publish(
        manifest_path,1,registry,{stream}));
  }
  execution_flow::DurableIngressSourceRegistry registry(
      registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
  const auto manifest=execution_flow::DurableSourceManifestV1::recover(
      manifest_path);
  assert(manifest);
  {
    risk::DurableQuantityRiskLedgerV1 risk(risk_path,*manifest,registry);
    assert(risk.healthy() && risk.set_limit({1,10,99},5));
  }
  {
    execution::ExecutionIngressJournal journal(ingress_path,stream,{},
        execution::IngressOpenMode::RecoverExisting,{},admit_legacy,verify_v9);
    assert(journal.healthy());
    assert(journal.commit_raw_trade(legacy).status==
           execution::IngressAppendStatus::RawDurable);
    assert(journal.classify_raw_trade().status==
           execution::IngressAppendStatus::BusinessApplied);
    assert(journal.commit_raw_trade(historical).status==
           execution::IngressAppendStatus::RawDurable);
  }
  {
    execution::ExecutionIngressJournal pending(ingress_path,stream,{},
        execution::IngressOpenMode::RecoverExisting,{},admit_legacy,verify_v9);
    assert(!pending.healthy() && pending.validated_unclassified_raw_cut());
    const execution::IngressReconciliationWitnessV1 witness{1,
        *pending.validated_unclassified_raw_cut(),{1,2,3}};
    assert(pending.reconcile_unclassified_raw(witness).status==
           execution::IngressAppendStatus::ReconciliationCommitted);
  }
  {
    oms::DurableReservationLedger oms(dir/"orders.omj");
    assert(oms.healthy());
    assert(!positions::PositionDeltaProjectionV2::rebuild(
        *manifest,registry,oms,{},verify_v9));
    assert(!positions::PositionDeltaProjectionV2::rebuild(
        *manifest,registry,oms,{},{},admit_legacy));
    const auto both=positions::PositionDeltaProjectionV2::rebuild(
        *manifest,registry,oms,{},verify_v9,admit_legacy);
    assert(both && both->delta_lots(1,10,99)==2 && both->snapshot_token());
    positions::DurablePositionCheckpointV2 checkpoint(dir/"mixed.gpc2",75,
        positions::PositionCheckpointOpenModeV2::CreateIfMissing,{},
        verify_v9,admit_legacy);
    assert(checkpoint.capture(1,*manifest,registry,oms,{}) &&
           checkpoint.verify(*manifest,registry,oms,{}));
  }
  {
    risk::DurableQuantityRiskLedgerV1 missing_v8(risk_path,*manifest,registry,
        risk::RiskJournalOpenModeV1::RecoverExisting,{},verify_v9);
    assert(!missing_v8.healthy());
  }
  {
    risk::DurableQuantityRiskLedgerV1 missing_v9(risk_path,*manifest,registry,
        risk::RiskJournalOpenModeV1::RecoverExisting,{}, {},admit_legacy);
    assert(!missing_v9.healthy());
  }
  {
    risk::DurableQuantityRiskLedgerV1 recovered(risk_path,*manifest,registry,
        risk::RiskJournalOpenModeV1::RecoverExisting,{},verify_v9,admit_legacy);
    assert(recovered.healthy());
    const contracts::ExecutionIntentV1 intent{
        101,1,10,300,7,99,contracts::Side::Buy,100,1,0};
    assert(recovered.admit(1,intent).status==
           risk::AdmissionStatusV1::Accepted);
    auto conflict=historical;
    conflict.envelope.event_id=701;
    conflict.envelope.producer_sequence=3;
    {
      execution::ExecutionIngressJournal journal(ingress_path,stream,{},
          execution::IngressOpenMode::RecoverExisting,{},admit_legacy,verify_v9);
      assert(journal.healthy() && journal.commit_raw_trade(conflict).status==
             execution::IngressAppendStatus::RawDurable);
    }
    {
      execution::ExecutionIngressJournal pending(ingress_path,stream,{},
          execution::IngressOpenMode::RecoverExisting,{},admit_legacy,verify_v9);
      assert(!pending.healthy() && pending.validated_unclassified_raw_cut());
      const execution::IngressReconciliationWitnessV1 witness{1,
          *pending.validated_unclassified_raw_cut(),{1,2,3}};
      assert(pending.reconcile_unclassified_raw(witness).status==
             execution::IngressAppendStatus::ReconciliationCommitted);
    }
    {
      execution::ExecutionIngressJournal rejected(ingress_path,stream,{},
          execution::IngressOpenMode::RecoverExisting,{},admit_legacy,verify_v9);
      assert(!rejected.healthy() && rejected.recovery_status()==
          execution::JournalRecoveryStatus::BusinessConflict);
    }
    auto next=intent;
    next.intent_id++;
    assert(recovered.admit(2,next).status==
           risk::AdmissionStatusV1::CorrectionPending);
  }
  std::filesystem::remove_all(dir);
}

void test_v9_fill_requires_witness_reservation() {
  using namespace gtrader;
  using Verification=execution::IngressReconciliationVerificationV1;
  std::string pattern="/tmp/gtrader-risk-v9-reservation-XXXXXX";
  assert(::mkdtemp(pattern.data()));
  const std::filesystem::path dir(pattern);
  const auto ingress_path=dir/"fills.gtw";
  const auto registry_path=dir/"sources.gts";
  const auto manifest_path=dir/"sources.gtm";
  const auto risk_path=dir/"risk.grk";
  const execution::IngressStreamV1 stream{1,90,7,42};
  const execution::TradeReportV1 fill{
      {700,1,7,90,1,70,70,1},501,901,1,10,4001,7,99,
      contracts::Side::Buy,2,90};
  constexpr std::uint64_t witnessed=801,alternate=802;
  std::uint64_t reservation=witnessed;
  const auto verifier=[&](const execution::TradeReportV1& candidate,
      const execution::IngressReconciliationWitnessV1& witness) {
    if (candidate.execution_id!=fill.execution_id ||
        witness.authority_bytes!=std::vector<std::uint8_t>{1})
      return Verification(false);
    return reservation ? Verification::for_external_reservation(reservation)
                       : Verification(true);
  };
  const auto original_authority=[](const execution::TradeReportV1&,
      const execution::IngressReconciliationWitnessV1&) {
    return Verification::for_external_reservation(witnessed);
  };
  execution_flow::DurableIngressSourceRegistry registry(registry_path);
  {
    execution::ExecutionIngressJournal ingress(ingress_path,stream,{},
        execution::IngressOpenMode::CreateIfMissing,{},
        [](const execution::TradeReportV1&) { return false; });
    assert(ingress.healthy() && registry.register_source(ingress));
    assert(execution_flow::DurableSourceManifestV1::publish(
        manifest_path,1,registry,{stream}));
  }
  const auto manifest=execution_flow::DurableSourceManifestV1::recover(
      manifest_path);
  assert(manifest);
  oms::DurableReservationLedger oms(dir/"orders.omj");
  assert(oms.add({1,901,1,10,7,99,8,contracts::Side::Buy})==oms::Status::Ok);
  assert(oms.reserve_external(11,1,901,1,witnessed,4)==oms::Status::Ok);
  assert(oms.reserve_external(12,1,901,1,alternate,4)==oms::Status::Ok);
  std::uint64_t expected_token=0;
  {
    risk::DurableQuantityRiskLedgerV1 risk(risk_path,*manifest,registry,
        risk::RiskJournalOpenModeV1::CreateIfMissing,{},verifier);
    assert(risk.healthy() && risk.set_limit({1,10,99},8));
    contracts::ExecutionIntentV1 intent{
        100,1,10,300,7,99,contracts::Side::Buy,100,4,0};
    const auto expected=risk.admit(1,intent).admission;
    ++intent.intent_id;
    const auto other=risk.admit(2,intent).admission;
    assert(expected && other);
    expected_token=expected->token;
    assert(risk.bind_route(expected_token,901,1,witnessed));
    assert(risk.bind_route(other->token,901,1,alternate));
    {
      execution::ExecutionIngressJournal ingress(ingress_path,stream,{},
          execution::IngressOpenMode::RecoverExisting,{},
          [](const execution::TradeReportV1&) { return false; });
      assert(ingress.commit_raw_trade(fill).status==
             execution::IngressAppendStatus::RawDurable);
    }
    {
      execution::ExecutionIngressJournal pending(ingress_path,stream,{},
          execution::IngressOpenMode::RecoverExisting,{},{},verifier);
      const auto cut=pending.validated_unclassified_raw_cut();
      assert(cut && pending.reconcile_unclassified_raw({1,*cut,{1}}).status==
             execution::IngressAppendStatus::ReconciliationCommitted);
    }
    {
      const auto divergent=[](const execution::TradeReportV1&,
          const execution::IngressReconciliationWitnessV1&) {
        return Verification::for_external_reservation(alternate);
      };
      execution::ExecutionIngressJournal ingress(ingress_path,stream,{},
          execution::IngressOpenMode::RecoverExisting,{},{},divergent);
      assert(ingress.reconciled_external_reservation(fill)==alternate);
      const auto risk_cut=risk.journal_position();
      const auto oms_cut=oms.journal_position();
      assert(risk_cut && oms_cut);
      assert(!risk.register_fill(other->token,13,fill,oms,ingress));
      assert(risk.consume_fill(other->token,fill,ingress)==
             risk::ConsumeStatusV1::UnconfirmedFact);
      assert(risk.journal_position()==risk_cut &&
             oms.journal_position()==oms_cut);
    }
    execution::ExecutionIngressJournal ingress(ingress_path,stream,{},
        execution::IngressOpenMode::RecoverExisting,{},{},original_authority);
    assert(ingress.reconciled_external_reservation(fill)==witnessed);
    const auto risk_cut=risk.journal_position();
    const auto oms_cut=oms.journal_position();
    assert(risk_cut && oms_cut);
    assert(!risk.register_fill(other->token,13,fill,oms,ingress));
    assert(risk.consume_fill(other->token,fill,ingress)==
           risk::ConsumeStatusV1::ScopeMismatch);
    assert(risk::ExternalFillReconcilerV1::apply(
        risk,oms,ingress,other->token,alternate,13,fill)==
           risk::FillReconcileStatusV1::RiskRejected);
    reservation=0;
    assert(ingress.durable_report_matches(fill));
    assert(!risk.register_fill(expected_token,13,fill,oms,ingress));
    assert(risk.consume_fill(expected_token,fill,ingress)==
           risk::ConsumeStatusV1::UnconfirmedFact);
    assert(risk.journal_position()==risk_cut &&
           oms.journal_position()==oms_cut);
    reservation=witnessed;
    // OMS already has the fill. The V9 witness disambiguates the Risk token.
    assert(oms.apply_external_fill_v2(13,1,7,4001,witnessed,fill.execution_id,
                                  fill.quantity_lots)==oms::Status::Ok);
    reservation=alternate;
    assert(!risk.discover_unreconciled(oms,{&ingress}));
    reservation=witnessed;
    const auto pending=risk.discover_unreconciled(oms,{&ingress});
    assert(pending && pending->size()==1 &&
           pending->front().token==expected_token &&
           pending->front().reservation_id==witnessed &&
           pending->front().side==risk::PendingFillSideV1::OmsOnly);
    assert(risk.consume_fill(expected_token,fill,ingress)==
           risk::ConsumeStatusV1::Applied);
    assert(risk.consume_fill(expected_token,fill,ingress)==
           risk::ConsumeStatusV1::Replay);
    assert(oms.snapshot_hold(1,witnessed)->lots==2 &&
           oms.snapshot_hold(1,alternate)->lots==4);
  }
  {
    risk::DurableQuantityRiskLedgerV1 reopened(risk_path,*manifest,registry,
        risk::RiskJournalOpenModeV1::RecoverExisting,{},verifier);
    assert(reopened.healthy() &&
           reopened.fill_match(expected_token,1,7,4001,501,2)==true);
    execution::ExecutionIngressJournal ingress(ingress_path,stream,{},
        execution::IngressOpenMode::RecoverExisting,{},{},original_authority);
    assert(reopened.replay_liabilities_snapshot(oms,{&ingress},{}));
    reservation=alternate;
    assert(!reopened.replay_liabilities_snapshot(oms,{&ingress},{}));
    reservation=witnessed;
  }
  const auto journal_size=std::filesystem::file_size(risk_path);
  const auto oms_cut=oms.journal_position();
  {
    reservation=alternate;
    risk::DurableQuantityRiskLedgerV1 rejected(risk_path,*manifest,registry,
        risk::RiskJournalOpenModeV1::RecoverExisting,{},verifier);
    assert(!rejected.healthy());
  }
  assert(std::filesystem::file_size(risk_path)==journal_size &&
         oms.journal_position()==oms_cut);
  std::filesystem::remove_all(dir);
}

int main() {
  test_v9_fill_requires_witness_reservation();
  test_v7_reconciliation_unblocks_risk_admission();
  test_mixed_v8_v9_risk_restart_requires_both_authorities();
  using namespace gtrader;
  std::string pattern="/tmp/gtrader-durable-risk-XXXXXX";
  assert(::mkdtemp(pattern.data()));
  const std::filesystem::path dir(pattern);
  const auto ingress_path=dir/"fills.gtw";
  const auto registry_path=dir/"sources.gts";
  const auto manifest_path=dir/"sources.gtm";
  const auto risk_path=dir/"risk.grk";
  const execution::IngressStreamV1 stream{1,90,7,42};
  const contracts::ExecutionIntentV1 intent{
      100,1,10,300,7,99,contracts::Side::Buy,100,4,0};
  const execution::TradeReportV1 fill{
      {700,1,7,90,10,100,70,1},500,901,1,10,4001,7,99,
      contracts::Side::Buy,4,100};
  {
    execution::ExecutionIngressJournal ingress(ingress_path,stream);
    execution_flow::DurableIngressSourceRegistry registry(registry_path);
    assert(ingress.healthy() && registry.register_source(ingress));
    assert(execution_flow::DurableSourceManifestV1::publish(
        manifest_path,1,registry,{stream}));
  }
  {
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover(
        manifest_path);
    assert(manifest && registry.healthy());
    risk::DurableQuantityRiskLedgerV1 risk(risk_path,*manifest,registry);
    const auto empty_cut=risk.journal_position();
    assert(empty_cut && (*empty_cut)[2]==0);
    assert(risk.healthy() && risk.set_limit({1,10,99},5));
    const auto limit_cut=risk.journal_position();
    assert(limit_cut && (*limit_cut)[0]==(*empty_cut)[0] &&
           (*limit_cut)[1]==(*empty_cut)[1] &&
           (*limit_cut)[2]>(*empty_cut)[2]);
    auto invalid=intent;
    invalid.limit_price_ticks=-1;
    assert(risk.admit(99,invalid).status==
           risk::AdmissionStatusV1::Invalid);
    const auto admitted=risk.admit(1,intent);
    assert(admitted.status==risk::AdmissionStatusV1::Accepted);
    assert(admitted.admission && admitted.admission->token);
    assert(risk.bind_route(admitted.admission->token,901,1,801));
    assert(risk.reserved_lots({1,10,99})==4);
    auto rejected_intent=intent;
    rejected_intent.intent_id=101;
    rejected_intent.open_quantity_lots=2;
    assert(risk.admit(2,rejected_intent).status==
           risk::AdmissionStatusV1::LimitExceeded);
    execution::ExecutionIngressJournal ingress(
        ingress_path,stream,{},execution::IngressOpenMode::RecoverExisting);
    assert(ingress.healthy());
    assert(risk.consume_fill(admitted.admission->token,fill,ingress)==
           risk::ConsumeStatusV1::UnconfirmedFact);
    assert(ingress.append(fill).ack==execution::AckLevel::BusinessApplied);
    assert(risk.consume_fill(admitted.admission->token,fill,ingress)==
           risk::ConsumeStatusV1::Applied);
    assert(risk.reserved_lots({1,10,99})==0);
    const auto final_cut=risk.journal_position();
    assert(final_cut && (*final_cut)[2]>(*limit_cut)[2]);
    const auto moved=dir/"moved-risk.grk";
    std::filesystem::rename(risk_path,moved);
    std::filesystem::copy_file(moved,risk_path);
    assert(!risk.journal_position());
    std::filesystem::remove(risk_path);
    std::filesystem::rename(moved,risk_path);
  }
  {
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover(
        manifest_path);
    assert(manifest && registry.healthy());
    risk::DurableQuantityRiskLedgerV1 risk(
        risk_path,*manifest,registry,risk::RiskJournalOpenModeV1::RecoverExisting);
    assert(risk.healthy() && risk.reserved_lots({1,10,99})==0);
    const auto replay=risk.admit(1,intent);
    assert(replay.status==risk::AdmissionStatusV1::Replay);
    assert(replay.admission && replay.admission->token==1);
    assert(!risk.bind_route(1,901,1,801));
    auto rejected_intent=intent;
    rejected_intent.intent_id=101;
    rejected_intent.open_quantity_lots=2;
    assert(risk.admit(2,rejected_intent).status==
           risk::AdmissionStatusV1::LimitExceeded);
  }
  for (int size=1;size<=3;++size) {
    {
      std::ofstream tail(risk_path,std::ios::binary|std::ios::app);
      tail.write("GRK",size);
    }
    {
      execution_flow::DurableIngressSourceRegistry registry(
          registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
      const auto manifest=execution_flow::DurableSourceManifestV1::recover(
          manifest_path);
      assert(manifest);
      risk::DurableQuantityRiskLedgerV1 recovered(risk_path,*manifest,registry,
          risk::RiskJournalOpenModeV1::RecoverExisting);
      assert(!recovered.healthy() &&
             recovered.status()==risk::RiskJournalStatusV1::Corrupt);
    }
    std::filesystem::resize_file(risk_path,
        std::filesystem::file_size(risk_path)-size);
  }
  {
    const auto old=dir/"old-fills.gtw";
    std::filesystem::rename(ingress_path,old);
    std::filesystem::copy_file(old,ingress_path);
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover(
        manifest_path);
    assert(manifest);
    risk::DurableQuantityRiskLedgerV1 rejected(
        risk_path,*manifest,registry,risk::RiskJournalOpenModeV1::RecoverExisting);
    assert(!rejected.healthy());
    assert(rejected.status()==risk::RiskJournalStatusV1::SourceUnavailable);
    std::filesystem::remove(ingress_path);
    std::filesystem::rename(old,ingress_path);
  }
  {
    const int fd=::open(risk_path.c_str(),O_RDWR);
    assert(fd>=0);
    char changed{};
    assert(::pread(fd,&changed,1,20)==1);
    changed^=1;
    assert(::pwrite(fd,&changed,1,20)==1);
    assert(::fsync(fd)==0);
    ::close(fd);
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover(
        manifest_path);
    assert(manifest);
    risk::DurableQuantityRiskLedgerV1 corrupt(
        risk_path,*manifest,registry,risk::RiskJournalOpenModeV1::RecoverExisting);
    assert(!corrupt.healthy());
    assert(corrupt.status()==risk::RiskJournalStatusV1::Corrupt);
  }
  std::filesystem::remove_all(dir);
}
