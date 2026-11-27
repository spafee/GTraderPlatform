#pragma once

#include <gtrader/risk/durable_quantity_risk_ledger_v1.hpp>

namespace gtrader::risk {

// Explicit offline retry. The GTR2 marker must be durable before GRK2
// can expose the corrected capacity.
enum class CorrectionReconcileStatusV1 : std::uint8_t {
  Applied, Replay, PendingEvidence, Unavailable, OmsRejected,
  RecoveryRequired, RiskRejected
};

class ExternalCorrectionReconcilerV1 {
public:
  [[nodiscard]] static CorrectionReconcileStatusV1 reconcile(
      std::uint64_t token, const execution::TradeReportV1& original,
      const execution::ExecutionCorrectionV2& correction,
      const execution::ExecutionIngressJournal& ingress,
      const execution::DurableCorrectionJournalV2& corrections,
      execution_flow::DurableCorrectionRecoveryV2& recovery,
      oms::DurableReservationLedger& oms,
      DurableQuantityRiskLedgerV1& risk);
};

} // namespace gtrader::risk
