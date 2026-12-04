#pragma once

#include <gtrader/risk/durable_quantity_risk_ledger_v1.hpp>

#include <cstddef>
#include <cstdint>

namespace gtrader::oms { class DurableReservationLedger; }

namespace gtrader::risk {

enum class CancelBatchStatusV1 : std::uint8_t {
  Converged, ScanUnavailable, OmsRejected, RiskRejected, StillDivergent,
  ForbiddenHotPath
};
struct CancelBatchResultV1 {
  CancelBatchStatusV1 status{CancelBatchStatusV1::ScanUnavailable};
  std::size_t completed{};
};

// Explicit offline retry of previously fsynced Risk cancel bindings.
class ExternalCancelReconcilerV1 {
public:
  [[nodiscard]] static CancelBatchResultV1 apply_all_discovered(
      DurableQuantityRiskLedgerV1& risk,
      oms::DurableReservationLedger& oms,
      const execution_flow::OpenedIngressSourcesV1& sources);
};

} // namespace gtrader::risk
