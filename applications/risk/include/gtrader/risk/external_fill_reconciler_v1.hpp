#pragma once

#include <gtrader/risk/durable_quantity_risk_ledger_v1.hpp>

#include <cstddef>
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
enum class FillBatchStatusV1 : std::uint8_t {
  Converged, ScanUnavailable, MissingBinding, FillFailed, StillDivergent,
  ForbiddenHotPath
};
struct FillBatchResultV1 {
  FillBatchStatusV1 status{FillBatchStatusV1::ScanUnavailable};
  std::size_t completed{};
};

// Explicit offline recovery of one caller-supplied, Ingress-confirmed fill.
// Idempotent journal commands allow retry after either write/ACK gap.
// A registered cancel must converge in both journals before the fill applies.
class ExternalFillReconcilerV1 {
public:
  // Validate the current durable hold before a fresh Ingress write.
  [[nodiscard]] static bool eligible(
      const DurableQuantityRiskLedgerV1& risk,
      const oms::DurableReservationLedger& oms,
      std::uint64_t token,std::uint64_t reservation_id,
      std::uint64_t oms_command_id,const execution::TradeReportV1& report);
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
  [[nodiscard]] static FillBatchResultV1 apply_all_discovered(
      DurableQuantityRiskLedgerV1& risk,
      oms::DurableReservationLedger& oms,
      const execution_flow::OpenedIngressSourcesV1& sources);
};
} // namespace gtrader::risk
