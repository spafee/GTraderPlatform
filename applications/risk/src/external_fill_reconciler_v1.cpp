#include <gtrader/risk/external_fill_reconciler_v1.hpp>
#include <gtrader/risk/durable_quantity_risk_ledger_v1.hpp>
#include <gtrader/oms/durable_reservation_ledger.hpp>
#include <gtrader/execution/ingress_journal.hpp>

namespace gtrader::risk {

FillReconcileStatusV1 ExternalFillReconcilerV1::apply(
    DurableQuantityRiskLedgerV1& risk,
    oms::DurableReservationLedger& oms,
    const execution::ExecutionIngressJournal& ingress,
    std::uint64_t token,std::uint64_t reservation_id,
    std::uint64_t oms_command_id,
    const execution::TradeReportV1& report) {
  if (!token || !reservation_id || !oms_command_id ||
      !risk.route_matches(token,report.order_id,report.order_revision,
                          reservation_id) ||
      !oms.path_identity_matches()) return FillReconcileStatusV1::Invalid;
  const auto hold=oms.snapshot_hold(report.envelope.tenant_id,reservation_id);
  const auto order=oms.snapshot(report.envelope.tenant_id,report.order_id);
  const bool already_in_oms=oms.external_fill_recorded(
      report.envelope.tenant_id,report.venue_id,report.venue_session_id,
      report.execution_id,reservation_id,report.quantity_lots);
  if (!hold || !order || hold->route!=oms::Route::External ||
      hold->order!=report.order_id ||
      hold->revision!=report.order_revision ||
      order->order.revision!=report.order_revision ||
      order->order.account!=report.account_id ||
      order->order.venue!=report.venue_id ||
      order->order.instrument!=report.instrument_id ||
      order->order.side!=report.side ||
      (!already_in_oms && hold->lots<report.quantity_lots))
    return FillReconcileStatusV1::Invalid;
  const auto command_used=oms.command_id_used(
      report.envelope.tenant_id,oms_command_id);
  if (!command_used || (!already_in_oms && *command_used))
    return FillReconcileStatusV1::Invalid;
  if (!risk.register_fill(token,oms_command_id,report,oms,ingress))
    return FillReconcileStatusV1::RiskRejected;
  const auto risk_result=risk.consume_fill(token,report,ingress);
  if (risk_result!=ConsumeStatusV1::Applied &&
      risk_result!=ConsumeStatusV1::Replay)
    return FillReconcileStatusV1::RiskRejected;
  const auto oms_result=already_in_oms ? oms::Status::Replay :
      oms.apply_external_fill_v2(
      oms_command_id,report.envelope.tenant_id,report.venue_id,
      report.venue_session_id,reservation_id,report.execution_id,
      report.quantity_lots);
  if (oms_result!=oms::Status::Ok && oms_result!=oms::Status::Replay)
    return FillReconcileStatusV1::OmsRejected;
  if (!risk.oms_consistent(oms)) return FillReconcileStatusV1::Divergent;
  return risk_result==ConsumeStatusV1::Replay &&
         oms_result==oms::Status::Replay ? FillReconcileStatusV1::Replay
                                        : FillReconcileStatusV1::Applied;
}
FillReconcileStatusV1 ExternalFillReconcilerV1::apply_discovered(
    DurableQuantityRiskLedgerV1& risk,
    oms::DurableReservationLedger& oms,
    const execution_flow::OpenedIngressSourcesV1& sources,
    const PendingExternalFillV1& pending) {
  if (!pending.oms_command_id || pending.source_index>=sources.size() ||
      !sources[pending.source_index]) return FillReconcileStatusV1::Invalid;
  return apply(risk,oms,*sources[pending.source_index],pending.token,
      pending.reservation_id,pending.oms_command_id,pending.report);
}
} // namespace gtrader::risk
