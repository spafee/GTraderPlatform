#include <gtrader/risk/external_fill_reconciler_v1.hpp>
#include <gtrader/risk/durable_quantity_risk_ledger_v1.hpp>
#include <gtrader/oms/durable_reservation_ledger.hpp>
#include <gtrader/execution/ingress_journal.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <algorithm>

namespace gtrader::risk {

namespace {
bool matches_hold(const oms::DurableReservationLedger& oms,
    std::uint64_t reservation_id,const execution::TradeReportV1& report,
    bool already_in_oms) {
  const auto hold=oms.snapshot_hold(report.envelope.tenant_id,reservation_id);
  const auto order=oms.snapshot(report.envelope.tenant_id,report.order_id);
  if (!hold || !order || hold->route!=oms::Route::External ||
      hold->order!=report.order_id ||
      hold->revision!=report.order_revision ||
      order->order.revision!=report.order_revision ||
      order->order.account!=report.account_id ||
      order->order.venue!=report.venue_id ||
      order->order.instrument!=report.instrument_id ||
      order->order.side!=report.side ||
      (!already_in_oms && report.quantity_lots>hold->lots &&
       report.quantity_lots-hold->lots>hold->cancelled_lots))
    return false;
  return true;
}
} // namespace

bool ExternalFillReconcilerV1::eligible(
    const DurableQuantityRiskLedgerV1& risk,
    const oms::DurableReservationLedger& oms,
    std::uint64_t token,std::uint64_t reservation_id,std::uint64_t oms_command_id,
    const execution::TradeReportV1& report) {
  if (runtime::HotPathIoScopeV1::active() || !token || !reservation_id ||
      !oms_command_id || !report.quantity_lots ||
      !risk.route_matches(token,report.order_id,report.order_revision,reservation_id))
    return false;
  const auto risk_cut=risk.journal_position();
  const auto oms_cut=oms.validated_journal_cut();
  return risk_cut && oms_cut && matches_hold(oms,reservation_id,report,false) &&
      oms.command_id_used(report.envelope.tenant_id,oms_command_id)==false &&
      risk.oms_consistent(oms) && risk.journal_position()==risk_cut &&
      oms.validated_journal_cut()==oms_cut;
}

FillReconcileStatusV1 ExternalFillReconcilerV1::apply(
    DurableQuantityRiskLedgerV1& risk,
    oms::DurableReservationLedger& oms,
    const execution::ExecutionIngressJournal& ingress,
    std::uint64_t token,std::uint64_t reservation_id,
    std::uint64_t oms_command_id,
    const execution::TradeReportV1& report) {
  if (runtime::HotPathIoScopeV1::active())
    return FillReconcileStatusV1::RiskRejected;
  runtime::RetirementPublicationFenceV1 publication_guard(risk.owner_pid_);
  if (!token || !reservation_id || !oms_command_id ||
      !risk.reconciliation_route_matches(token,report.order_id,
                          report.order_revision,
                          reservation_id) ||
      !oms.path_identity_matches()) return FillReconcileStatusV1::Invalid;
  const bool already_in_oms=oms.external_fill_recorded(
      report.envelope.tenant_id,report.venue_id,report.venue_session_id,
      report.execution_id,reservation_id,report.quantity_lots);
  if (!matches_hold(oms,reservation_id,report,already_in_oms))
    return FillReconcileStatusV1::Invalid;
  const auto command_used=oms.command_id_used(
      report.envelope.tenant_id,oms_command_id);
  if (!command_used) return FillReconcileStatusV1::Invalid;
  if (*command_used) {
    const auto matches=oms.command_matches_external_fill(
        report.envelope.tenant_id,oms_command_id,report.venue_id,
        report.venue_session_id,reservation_id,report.execution_id,
        report.quantity_lots);
    if (!already_in_oms || !matches || !*matches)
      return FillReconcileStatusV1::Invalid;
  }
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
FillBatchResultV1 ExternalFillReconcilerV1::apply_all_discovered(
    DurableQuantityRiskLedgerV1& risk,
    oms::DurableReservationLedger& oms,
    const execution_flow::OpenedIngressSourcesV1& sources) {
  if (runtime::HotPathIoScopeV1::active())
    return {FillBatchStatusV1::ForbiddenHotPath,0};
  runtime::RetirementPublicationFenceV1 publication_guard(risk.owner_pid_);
  const auto pending=risk.discover_unreconciled(oms,sources);
  if (!pending) return {FillBatchStatusV1::ScanUnavailable,0};
  if (std::any_of(pending->begin(),pending->end(),
          [](const auto& item) { return !item.oms_command_id; }))
    return {FillBatchStatusV1::MissingBinding,0};
  std::size_t completed{};
  for (const auto& item : *pending) {
    const auto result=apply_discovered(risk,oms,sources,item);
    if (result!=FillReconcileStatusV1::Applied &&
        result!=FillReconcileStatusV1::Replay &&
        result!=FillReconcileStatusV1::Divergent)
      return {FillBatchStatusV1::FillFailed,completed};
    const auto& report=item.report;
    const auto risk_match=risk.reconciliation_fill_match(item.token,
        report.envelope.tenant_id,report.venue_id,
        report.venue_session_id,report.execution_id,report.quantity_lots);
    const auto oms_match=oms.external_fill_match(
        report.envelope.tenant_id,report.venue_id,
        report.venue_session_id,report.execution_id,
        item.reservation_id,report.quantity_lots);
    if (!risk_match || !oms_match || !*risk_match || !*oms_match)
      return {FillBatchStatusV1::FillFailed,completed};
    ++completed;
  }
  const auto remaining=risk.discover_unreconciled(oms,sources);
  if (!remaining || !remaining->empty() || !risk.oms_consistent(oms))
    return {FillBatchStatusV1::StillDivergent,completed};
  return {FillBatchStatusV1::Converged,completed};
}
} // namespace gtrader::risk
