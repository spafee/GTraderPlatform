#pragma once

#include <gtrader/risk/durable_quantity_risk_ledger_v1.hpp>

#include <cstdint>

namespace gtrader::execution {
class ExecutionIngressJournal;
struct TradeReportV1;
}
namespace gtrader::oms { class DurableReservationLedger; }

namespace gtrader::risk {

enum class FillReconcileStatusV1 : std::uint8_t {
  Applied, Replay, Invalid, RiskRejected, OmsRejected, Divergent
};

// Explicit offline recovery of one caller-supplied, Ingress-confirmed fill.
// Idempotent journal commands allow retry after either write/ACK gap.
class ExternalFillReconcilerV1 {
public:
  [[nodiscard]] static FillReconcileStatusV1 apply(
      DurableQuantityRiskLedgerV1& risk,
      oms::DurableReservationLedger& oms,
      const execution::ExecutionIngressJournal& ingress,
      std::uint64_t token,std::uint64_t reservation_id,
      std::uint64_t oms_command_id,
      const execution::TradeReportV1& report);
  [[nodiscard]] static FillReconcileStatusV1 apply_discovered(
      DurableQuantityRiskLedgerV1& risk,
      oms::DurableReservationLedger& oms,
      const execution_flow::OpenedIngressSourcesV1& sources,
      const PendingExternalFillV1& pending);
};
} // namespace gtrader::risk
