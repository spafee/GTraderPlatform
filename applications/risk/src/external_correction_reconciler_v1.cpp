#include <gtrader/risk/external_correction_reconciler_v1.hpp>

namespace gtrader::risk {

CorrectionReconcileStatusV1 ExternalCorrectionReconcilerV1::reconcile(
    std::uint64_t token, const execution::TradeReportV1& original,
    const execution::ExecutionCorrectionV2& correction,
    const execution::ExecutionIngressJournal& ingress,
    const execution::DurableCorrectionJournalV2& corrections,
    execution_flow::DurableCorrectionRecoveryV2& recovery,
    oms::DurableReservationLedger& oms,
    DurableQuantityRiskLedgerV1& risk) {
  const auto flow=recovery.reconcile(ingress,corrections,oms);
  switch (flow) {
    case execution_flow::CorrectionFlowStatusV2::Pending:
      return CorrectionReconcileStatusV1::PendingEvidence;
    case execution_flow::CorrectionFlowStatusV2::Mismatch:
      return CorrectionReconcileStatusV1::Unavailable;
    case execution_flow::CorrectionFlowStatusV2::OmsRejected:
      return CorrectionReconcileStatusV1::OmsRejected;
    case execution_flow::CorrectionFlowStatusV2::OmsRecoveryRequired:
    case execution_flow::CorrectionFlowStatusV2::CheckpointIoError:
      return CorrectionReconcileStatusV1::RecoveryRequired;
    case execution_flow::CorrectionFlowStatusV2::Applied:
    case execution_flow::CorrectionFlowStatusV2::Replay:
      break;
  }
  const auto result=risk.apply_correction(token,original,ingress,correction,
                                           corrections,recovery,oms);
  switch (result) {
    case RiskCorrectionStatusV1::Applied:
      return CorrectionReconcileStatusV1::Applied;
    case RiskCorrectionStatusV1::Replay:
      return CorrectionReconcileStatusV1::Replay;
    case RiskCorrectionStatusV1::EvidenceUnavailable:
      return CorrectionReconcileStatusV1::Unavailable;
    default:
      return CorrectionReconcileStatusV1::RiskRejected;
  }
}

} // namespace gtrader::risk
