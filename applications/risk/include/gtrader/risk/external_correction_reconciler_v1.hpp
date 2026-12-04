#pragma once

#include <gtrader/risk/durable_quantity_risk_ledger_v1.hpp>
#include <gtrader/execution_flow/durable_correction_recovery_v2.hpp>

namespace gtrader::risk {

enum class CorrectionReconcileStatusV1 : std::uint8_t {
  Applied, Replay, Pending, Conflict, RiskUnavailable, DurabilityError,
  ForbiddenHotPath
};

// Offline sequencing only: raw correction, GTC2, OMS/GTR2, then GRK2.
// It does not acknowledge a venue event or certify a complete source cut.
class ExternalCorrectionReconcilerV1 {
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
};

} // namespace gtrader::risk
