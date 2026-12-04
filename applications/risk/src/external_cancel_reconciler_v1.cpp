#include <gtrader/risk/external_cancel_reconciler_v1.hpp>
#include <gtrader/oms/durable_reservation_ledger.hpp>
#include <gtrader/execution/ingress_journal.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

namespace gtrader::risk {

CancelBatchResultV1 ExternalCancelReconcilerV1::apply_all_discovered(
    DurableQuantityRiskLedgerV1& risk,
    oms::DurableReservationLedger& oms,
    const execution_flow::OpenedIngressSourcesV1& sources) {
  if (runtime::HotPathIoScopeV1::active())
    return {CancelBatchStatusV1::ForbiddenHotPath,0};
  runtime::RetirementPublicationFenceV1 publication_guard(risk.owner_pid_);
  const auto pending=risk.discover_unreconciled_cancels(oms,sources);
  if (!pending) return {CancelBatchStatusV1::ScanUnavailable,0};
  std::size_t completed{};
  for (const auto& item : *pending) {
    if (item.source_index>=sources.size() || !sources[item.source_index])
      return {CancelBatchStatusV1::ScanUnavailable,completed};
    if (item.side!=PendingCancelSideV1::OmsOnly) {
      const auto result=oms.confirm_cancel_external_v2(
          item.oms_command_id,item.fact);
      if (result!=oms::Status::Ok && result!=oms::Status::Replay)
        return {CancelBatchStatusV1::OmsRejected,completed};
    }
    if (item.side!=PendingCancelSideV1::RiskOnly) {
      const auto result=risk.transfer_cancel(
          item.token,item.fact,*sources[item.source_index]);
      if (result!=CancelStatusV1::Applied &&
          result!=CancelStatusV1::Replay)
        return {CancelBatchStatusV1::RiskRejected,completed};
    }
    ++completed;
  }
  const auto remaining=risk.discover_unreconciled_cancels(oms,sources);
  if (!remaining || !remaining->empty() || !risk.oms_consistent(oms))
    return {CancelBatchStatusV1::StillDivergent,completed};
  return {CancelBatchStatusV1::Converged,completed};
}

} // namespace gtrader::risk
