#pragma once

#include <gtrader/risk/durable_quantity_risk_ledger_v1.hpp>
#include <gtrader/execution_flow/durable_correction_recovery_v2.hpp>

namespace gtrader::risk {
class GroupedRecoveryCorrectionAccessV1;

enum class CorrectionReconcileStatusV1 : std::uint8_t {
  Applied, Replay, Pending, Conflict, RiskUnavailable, DurabilityError,
  ForbiddenHotPath
};

// Offline sequencing only: raw correction, GTC2, OMS/GTR2, then GRK2.
// It does not acknowledge a venue event or certify a complete source cut.
class ExternalCorrectionReconcilerV1 {
  friend class GroupedRecoveryCorrectionAccessV1;
  [[nodiscard]] static CorrectionReconcileStatusV1 reconcile_impl(
      DurableQuantityRiskLedgerV1& risk,oms::DurableReservationLedger& oms,
      const execution::ExecutionIngressJournal& original_ingress,
      const execution::ExecutionIngressJournal& correction_ingress,
      const execution::DurableCorrectionJournalV2& corrections,
      execution_flow::DurableCorrectionRecoveryV2& recovery,
      std::uint64_t token,const execution::TradeReportV1& original,
      const execution::ExecutionCorrectionV2& event,bool verify_original_command,
      execution::DurableCorrectionJournalV2* resume_journal=nullptr,
      bool require_full_consistency=true);
  [[nodiscard]] static CorrectionReconcileStatusV1 resume_impl(
      DurableQuantityRiskLedgerV1& risk,oms::DurableReservationLedger& oms,
      const execution::ExecutionIngressJournal& original_ingress,
      execution::ExecutionIngressJournal& correction_ingress,
      execution::DurableCorrectionJournalV2& corrections,
      execution_flow::DurableCorrectionRecoveryV2& recovery,
      std::uint64_t token,const execution::TradeReportV1& original,
      const execution::ExecutionCorrectionV2& event,bool require_full_consistency);
public:
  [[nodiscard]] static CorrectionReconcileStatusV1 reconcile(
      DurableQuantityRiskLedgerV1& risk,
      oms::DurableReservationLedger& oms,
      const execution::ExecutionIngressJournal& original_ingress,
      const execution::ExecutionIngressJournal& correction_ingress,
      const execution::DurableCorrectionJournalV2& corrections,
      execution_flow::DurableCorrectionRecoveryV2& recovery,
      std::uint64_t token,const execution::TradeReportV1& original,
      const execution::ExecutionCorrectionV2& event);
  // Use for new owner credentials that require the original OMS fill command
  // to match the exact command recorded by durable Risk.
  [[nodiscard]] static CorrectionReconcileStatusV1 reconcile_verified(
      DurableQuantityRiskLedgerV1& risk,
      oms::DurableReservationLedger& oms,
      const execution::ExecutionIngressJournal& original_ingress,
      const execution::ExecutionIngressJournal& correction_ingress,
      const execution::DurableCorrectionJournalV2& corrections,
      execution_flow::DurableCorrectionRecoveryV2& recovery,
      std::uint64_t token,const execution::TradeReportV1& original,
      const execution::ExecutionCorrectionV2& event);
  // The caller must provide the full restart-stable authorization for token
  // and event. Success also verifies Ingress classification.
  [[nodiscard]] static CorrectionReconcileStatusV1 resume_verified(
      DurableQuantityRiskLedgerV1& risk,oms::DurableReservationLedger& oms,
      const execution::ExecutionIngressJournal& original_ingress,
      execution::ExecutionIngressJournal& correction_ingress,
      execution::DurableCorrectionJournalV2& corrections,
      execution_flow::DurableCorrectionRecoveryV2& recovery,
      std::uint64_t token,const execution::TradeReportV1& original,
      const execution::ExecutionCorrectionV2& event);
};

} // namespace gtrader::risk
