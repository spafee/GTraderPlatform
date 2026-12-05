#include <gtrader/risk/external_correction_reconciler_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <algorithm>

namespace gtrader::risk {

CorrectionReconcileStatusV1 ExternalCorrectionReconcilerV1::reconcile(
    DurableQuantityRiskLedgerV1& risk,oms::DurableReservationLedger& oms,
    const execution::ExecutionIngressJournal& original_ingress,
    const execution::ExecutionIngressJournal& correction_ingress,
    const execution::DurableCorrectionJournalV2& corrections,
    execution_flow::DurableCorrectionRecoveryV2& recovery,
    std::uint64_t token,const execution::TradeReportV1& original,
    const execution::ExecutionCorrectionV2& event) {
  return reconcile_impl(risk,oms,original_ingress,correction_ingress,
                        corrections,recovery,token,original,event,false);
}

CorrectionReconcileStatusV1 ExternalCorrectionReconcilerV1::reconcile_verified(
    DurableQuantityRiskLedgerV1& risk,oms::DurableReservationLedger& oms,
    const execution::ExecutionIngressJournal& original_ingress,
    const execution::ExecutionIngressJournal& correction_ingress,
    const execution::DurableCorrectionJournalV2& corrections,
    execution_flow::DurableCorrectionRecoveryV2& recovery,
    std::uint64_t token,const execution::TradeReportV1& original,
    const execution::ExecutionCorrectionV2& event) {
  return reconcile_impl(risk,oms,original_ingress,correction_ingress,
                        corrections,recovery,token,original,event,true);
}

CorrectionReconcileStatusV1 ExternalCorrectionReconcilerV1::resume_verified(
    DurableQuantityRiskLedgerV1& risk,oms::DurableReservationLedger& oms,
    const execution::ExecutionIngressJournal& original_ingress,
    execution::ExecutionIngressJournal& correction_ingress,
    execution::DurableCorrectionJournalV2& corrections,
    execution_flow::DurableCorrectionRecoveryV2& recovery,
    std::uint64_t token,const execution::TradeReportV1& original,
    const execution::ExecutionCorrectionV2& event) {
  return resume_impl(risk,oms,original_ingress,correction_ingress,corrections,
                     recovery,token,original,event,true);
}

CorrectionReconcileStatusV1 ExternalCorrectionReconcilerV1::resume_impl(
    DurableQuantityRiskLedgerV1& risk,oms::DurableReservationLedger& oms,
    const execution::ExecutionIngressJournal& original_ingress,
    execution::ExecutionIngressJournal& correction_ingress,
    execution::DurableCorrectionJournalV2& corrections,
    execution_flow::DurableCorrectionRecoveryV2& recovery,
    std::uint64_t token,const execution::TradeReportV1& original,
    const execution::ExecutionCorrectionV2& event,bool require_full_consistency) {
  using Result=CorrectionReconcileStatusV1;
  using Classification=execution::RawCorrectionClassificationStatusV1;
  if (runtime::HotPathIoScopeV1::active()) return Result::ForbiddenHotPath;
  const auto file=recovery.binding().correction_file;
  if (!file.device || !file.inode || !recovery.validated_journal_fingerprint() ||
      !corrections.matches_file_identity(file)) return Result::Conflict;
  const auto result=reconcile_impl(risk,oms,original_ingress,correction_ingress,
                                  corrections,recovery,token,original,event,
                                  true,&corrections,require_full_consistency);
  if (result!=Result::Applied && result!=Result::Replay) return result;
  const auto classification=correction_ingress.classify_raw_correction(event,corrections);
  if (classification==Classification::IoError ||
      classification==Classification::NotHealthy) return Result::DurabilityError;
  if (classification!=Classification::Classified &&
      classification!=Classification::Replay) return Result::Conflict;
  if (!correction_ingress.validated_correction_visibility_cut(event))
    return Result::Pending;
  return classification==Classification::Classified ? Result::Applied : result;
}

CorrectionReconcileStatusV1 ExternalCorrectionReconcilerV1::reconcile_impl(
    DurableQuantityRiskLedgerV1& risk,oms::DurableReservationLedger& oms,
    const execution::ExecutionIngressJournal& original_ingress,
    const execution::ExecutionIngressJournal& correction_ingress,
    const execution::DurableCorrectionJournalV2& corrections,
    execution_flow::DurableCorrectionRecoveryV2& recovery,
    std::uint64_t token,const execution::TradeReportV1& original,
    const execution::ExecutionCorrectionV2& event,bool verify_original_command,
    execution::DurableCorrectionJournalV2* resume_journal,
    bool require_full_consistency) {
  using Flow=execution_flow::CorrectionFlowStatusV2;
  using Result=CorrectionReconcileStatusV1;
  if (runtime::HotPathIoScopeV1::active())
    return Result::ForbiddenHotPath;
  if (!token || !risk.healthy() || !oms.healthy())
    return Result::RiskUnavailable;
  const auto& binding=recovery.binding();
  if (binding.target.tie()!=event.target.tie() ||
      binding.original_source.tie()!=event.target_source_key.tie() ||
      binding.correction_source.tie()!=event.source_key.tie() ||
      binding.correction_id!=event.correction_id)
    return Result::Conflict;
  const bool eligible=verify_original_command
      ? risk.correction_eligible(token,original,event,binding.oms_command_id,
                                oms,original_ingress)
      : risk.correction_eligible(token,original,event,binding.oms_command_id);
  if (!eligible)
    return Result::Conflict;
  const auto& raw=correction_ingress.raw_corrections();
  const auto raw_found=std::find_if(raw.begin(),raw.end(),
      [&](const auto& candidate) {
        return candidate.source_key.tie()==event.source_key.tie() ||
            (candidate.target.tie()==event.target.tie() &&
             candidate.correction_id==event.correction_id);
      });
  if (raw_found==raw.end()) return Result::Pending;
  if (raw_found->tie()!=event.tie() ||
      !correction_ingress.validated_raw_correction_cut(event))
    return Result::Conflict;
  const auto& records=corrections.records();
  const auto recorded=std::find_if(records.begin(),records.end(),
      [&](const auto& candidate) {
        return candidate.source_key.tie()==event.source_key.tie() ||
            (candidate.target.tie()==event.target.tie() &&
             candidate.correction_id==event.correction_id);
      });
  if (resume_journal && recorded==records.end() && recovery.checkpointed())
    return Result::Conflict;
  if (!risk.register_pending_correction(token,original,
      correction_ingress,event,corrections,recovery))
    return Result::RiskUnavailable;
  if (recorded==records.end()) {
    if (!resume_journal) return Result::Pending;
    const auto status=resume_journal->commit(event);
    if (status==execution::CorrectionStatusV2::IoError)
      return Result::DurabilityError;
    if (status!=execution::CorrectionStatusV2::DurableCommitted &&
        status!=execution::CorrectionStatusV2::Replay) return Result::Conflict;
  } else if (recorded->tie()!=event.tie()) {
    return Result::Conflict;
  }
  const auto flow=recovery.reconcile(original_ingress,correction_ingress,
                                     corrections,oms);
  if (flow==Flow::Pending) return Result::Pending;
  if (flow==Flow::OmsRecoveryRequired || flow==Flow::CheckpointIoError)
    return Result::DurabilityError;
  if (flow!=Flow::Applied && flow!=Flow::Replay)
    return Result::Conflict;
  const auto result=risk.apply_correction(token,original,correction_ingress,
      event,corrections,recovery,oms);
  if (result==RiskCorrectionStatusV1::DurabilityError)
    return Result::DurabilityError;
  if (result==RiskCorrectionStatusV1::EvidenceUnavailable ||
      result==RiskCorrectionStatusV1::MissingFill)
    return Result::RiskUnavailable;
  if (result!=RiskCorrectionStatusV1::Applied &&
      result!=RiskCorrectionStatusV1::Replay)
    return Result::Conflict;
  if (require_full_consistency && !risk.oms_consistent(oms))
    return Result::RiskUnavailable;
  return result==RiskCorrectionStatusV1::Applied
      ? Result::Applied : Result::Replay;
}

} // namespace gtrader::risk
