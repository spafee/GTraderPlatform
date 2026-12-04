#include <gtrader/execution_flow/confirmed_pair.hpp>
#include "confirmed_pair_internal.hpp"

namespace gtrader::execution_flow {

template <bool VerifyOnly, class OmsLedger>
FlowStatus apply_pair_impl(
    OmsLedger& orders,
    const execution::ExecutionIngressJournal& buy_ingress,
    const execution::ExecutionIngressJournal& sell_ingress,
    const AdmittedPairV1& admitted,
    const runtime::EventIdentityV1& buy_event,
    const runtime::EventIdentityV1& sell_event,
    std::uint64_t command_id,
    const std::function<bool()>& route_proof={}) {
  if (!buy_ingress.healthy() || !sell_ingress.healthy())
    return FlowStatus::NotCommitted;
  const auto buy_cut=buy_ingress.validated_wal_cut();
  const auto sell_cut=&buy_ingress==&sell_ingress ? buy_cut :
      sell_ingress.validated_wal_cut();
  if (!buy_cut || !sell_cut) return FlowStatus::NotCommitted;
  const auto buy = buy_ingress.ledger().find(buy_event);
  const auto sell = sell_ingress.ledger().find(sell_event);
  if (!buy || !sell) return FlowStatus::NotCommitted;

  // V9 recovers an external route-plan fill. Matching order fields do not
  // make that report evidence for either leg of an internal reservation.
  if (buy_ingress.recovered_via_reconciliation(buy->envelope.producer_sequence) ||
      sell_ingress.recovered_via_reconciliation(sell->envelope.producer_sequence))
    return FlowStatus::Mismatch;

  const auto& proposal = admitted.proposal;
  const auto tenant = proposal.tenant_id;
  const auto buy_order = orders.snapshot(tenant, admitted.buy_order_id);
  const auto sell_order = orders.snapshot(tenant, admitted.sell_order_id);
  const auto buy_hold = orders.snapshot_hold(tenant, admitted.buy_reservation_id);
  const auto sell_hold = orders.snapshot_hold(tenant, admitted.sell_reservation_id);
  if (!buy_order || !sell_order || !buy_hold || !sell_hold ||
      proposal.buy_intent_id == 0 || proposal.sell_intent_id == 0 ||
      buy_order->order.revision != admitted.buy_revision ||
      sell_order->order.revision != admitted.sell_revision ||
      buy_order->order.account != proposal.buy_account_id ||
      sell_order->order.account != proposal.sell_account_id ||
      buy_order->order.venue != proposal.venue_id ||
      sell_order->order.venue != proposal.venue_id ||
      buy_order->order.instrument != proposal.instrument_id ||
      sell_order->order.instrument != proposal.instrument_id ||
      buy_order->order.side != contracts::Side::Buy ||
      sell_order->order.side != contracts::Side::Sell ||
      buy_hold->route != oms::Route::Internal ||
      sell_hold->route != oms::Route::Internal ||
      buy_hold->order != admitted.buy_order_id ||
      sell_hold->order != admitted.sell_order_id ||
      buy_hold->revision != admitted.buy_revision ||
      sell_hold->revision != admitted.sell_revision ||
      buy_hold->peer != admitted.sell_reservation_id ||
      sell_hold->peer != admitted.buy_reservation_id ||
      buy->envelope.tenant_id != tenant || sell->envelope.tenant_id != tenant ||
      buy->order_id != admitted.buy_order_id ||
      sell->order_id != admitted.sell_order_id ||
      buy->order_revision != admitted.buy_revision ||
      sell->order_revision != admitted.sell_revision ||
      buy->account_id != proposal.buy_account_id ||
      sell->account_id != proposal.sell_account_id ||
      buy->venue_id != proposal.venue_id || sell->venue_id != proposal.venue_id ||
      buy->instrument_id != proposal.instrument_id ||
      sell->instrument_id != proposal.instrument_id ||
      buy->side != contracts::Side::Buy || sell->side != contracts::Side::Sell ||
      buy->quantity_lots == 0 || buy->quantity_lots != sell->quantity_lots ||
      buy->quantity_lots > proposal.quantity_lots ||
      buy->price_ticks != proposal.reference_price_ticks ||
      sell->price_ticks != proposal.reference_price_ticks ||
      buy->execution_id == sell->execution_id) {
    return FlowStatus::Mismatch;
  }

  if constexpr (VerifyOnly) {
    if (buy_ingress.validated_wal_cut()!=buy_cut ||
        sell_ingress.validated_wal_cut()!=sell_cut)
      return FlowStatus::NotCommitted;
    return orders.pair_fill_recorded(command_id,tenant,
        admitted.buy_reservation_id,admitted.sell_reservation_id,
        buy->execution_id,sell->execution_id,buy->quantity_lots)
        ? FlowStatus::Replay : FlowStatus::Mismatch;
  } else {
    if (buy_ingress.validated_wal_cut()!=buy_cut ||
        sell_ingress.validated_wal_cut()!=sell_cut)
      return FlowStatus::NotCommitted;
    if (route_proof && !route_proof()) return FlowStatus::SourceUnavailable;
    const auto result = orders.apply_pair_fill(
        command_id, tenant, admitted.buy_reservation_id,
        admitted.sell_reservation_id, buy->execution_id, sell->execution_id,
        buy->quantity_lots);
    if (result == oms::Status::Ok) return FlowStatus::Applied;
    if (result == oms::Status::Replay) return FlowStatus::Replay;
    return FlowStatus::OmsRejected;
  }
}

FlowStatus apply_confirmed_pair_route_bound(
    oms::DurableReservationLedger& orders,
    const execution::ExecutionIngressJournal& buy_ingress,
    const execution::ExecutionIngressJournal& sell_ingress,
    const AdmittedPairV1& admitted,
    const runtime::EventIdentityV1& buy_event,
    const runtime::EventIdentityV1& sell_event,
    std::uint64_t command_id,
    const std::function<bool()>& route_proof) {
  if (!orders.healthy() || !route_proof) return FlowStatus::SourceUnavailable;
  return apply_pair_impl<false>(orders,buy_ingress,sell_ingress,admitted,
      buy_event,sell_event,command_id,route_proof);
}

FlowStatus apply_confirmed_pair(
    oms::ReservationLedger& orders,
    const execution::ExecutionIngressJournal& ingress,
    const AdmittedPairV1& admitted,
    const runtime::EventIdentityV1& buy_event,
    const runtime::EventIdentityV1& sell_event,
    std::uint64_t command_id) {
  return apply_pair_impl<false>(orders, ingress, ingress, admitted, buy_event, sell_event,
                         command_id);
}

FlowStatus apply_confirmed_pair(
    oms::DurableReservationLedger& orders,
    const execution::ExecutionIngressJournal& ingress,
    const AdmittedPairV1& admitted,
    const runtime::EventIdentityV1& buy_event,
    const runtime::EventIdentityV1& sell_event,
    std::uint64_t command_id) {
  if (!orders.healthy()) return FlowStatus::OmsRejected;
  return apply_pair_impl<false>(orders, ingress, ingress, admitted, buy_event, sell_event,
                         command_id);
}

FlowStatus apply_confirmed_pair(
    oms::DurableReservationLedger& orders,
    const execution::ExecutionIngressJournal& buy_ingress,
    const execution::ExecutionIngressJournal& sell_ingress,
    const AdmittedPairV1& admitted,
    const runtime::EventIdentityV1& buy_event,
    const runtime::EventIdentityV1& sell_event,
    std::uint64_t command_id) {
  if (!orders.healthy()) return FlowStatus::OmsRejected;
  return apply_pair_impl<false>(orders,buy_ingress,sell_ingress,admitted,buy_event,
                         sell_event,command_id);
}

FlowStatus verify_confirmed_pair(
    const oms::DurableReservationLedger& orders,
    const execution::ExecutionIngressJournal& buy_ingress,
    const execution::ExecutionIngressJournal& sell_ingress,
    const AdmittedPairV1& admitted,
    const runtime::EventIdentityV1& buy_event,
    const runtime::EventIdentityV1& sell_event,
    std::uint64_t command_id) {
  if (!orders.healthy()) return FlowStatus::OmsRejected;
  return apply_pair_impl<true>(orders,buy_ingress,sell_ingress,admitted,
                               buy_event,sell_event,command_id);
}

FlowStatus apply_confirmed_external(
    oms::DurableReservationLedger& orders,
    const execution::ExecutionIngressJournal& ingress,
    const AdmittedExternalV1& admitted,
    const runtime::EventIdentityV1& event,
    std::uint64_t command_id) {
  if (!ingress.healthy()) return FlowStatus::NotCommitted;
  if (!orders.healthy()) return FlowStatus::OmsRejected;
  const auto source_cut=ingress.validated_wal_cut();
  if (!source_cut) return FlowStatus::NotCommitted;
  const auto fact = ingress.ledger().find(event);
  if (!fact) return FlowStatus::NotCommitted;
  if (ingress.recovered_via_reconciliation(fact->envelope.producer_sequence)) {
    const auto reservation=ingress.reconciled_external_reservation(*fact);
    if (!reservation) return FlowStatus::NotCommitted;
    if (*reservation!=admitted.reservation_id) return FlowStatus::Mismatch;
  }
  const auto order = orders.snapshot(admitted.tenant_id, admitted.order_id);
  const auto hold = orders.snapshot_hold(admitted.tenant_id,
                                         admitted.reservation_id);
  if (!order || !hold || !admitted.tenant_id || !admitted.order_id ||
      !admitted.revision || !admitted.reservation_id ||
      hold->route != oms::Route::External ||
      hold->order != admitted.order_id ||
      hold->revision != admitted.revision ||
      order->order.revision != admitted.revision ||
      fact->envelope.tenant_id != admitted.tenant_id ||
      fact->order_id != admitted.order_id ||
      fact->order_revision != admitted.revision ||
      fact->account_id != order->order.account ||
      fact->venue_id != order->order.venue ||
      fact->instrument_id != order->order.instrument ||
      fact->side != order->order.side ||
      !fact->quantity_lots || !fact->price_ticks)
    return FlowStatus::Mismatch;
  if (ingress.validated_wal_cut()!=source_cut)
    return FlowStatus::NotCommitted;
  const auto result = orders.apply_external_fill(command_id,
      admitted.tenant_id, admitted.reservation_id, fact->execution_id,
      fact->quantity_lots);
  if (result == oms::Status::Ok) return FlowStatus::Applied;
  if (result == oms::Status::Replay) return FlowStatus::Replay;
  return FlowStatus::OmsRejected;
}

} // namespace gtrader::execution_flow
