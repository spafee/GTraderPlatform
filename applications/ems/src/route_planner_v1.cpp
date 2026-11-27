#include <gtrader/ems/route_planner_v1.hpp>

namespace gtrader::ems {

std::optional<RoutePlanV1> RoutePlannerV1::plan(
    std::uint64_t plan_id,const contracts::ExecutionIntentV1& intent,
    const risk::AdmissionV1& admission,
    risk::QuantityRiskLedgerV1& risk,
    const oms::DurableReservationLedger& oms,
    std::uint64_t order_id,std::uint64_t order_revision,
    std::uint64_t reservation_id) {
  if (!plan_id || !order_id || !order_revision || !reservation_id ||
      !risk.verifies(admission,intent) || !oms.path_identity_matches())
    return std::nullopt;
  const auto order=oms.snapshot(intent.tenant_id,order_id);
  const auto hold=oms.snapshot_hold(intent.tenant_id,reservation_id);
  if (!order || !hold || hold->route!=oms::Route::External ||
      hold->order!=order_id || hold->revision!=order_revision ||
      hold->lots!=intent.open_quantity_lots ||
      order->order.revision!=order_revision ||
      order->order.account!=intent.account_id ||
      order->order.venue!=intent.venue_id ||
      order->order.instrument!=intent.instrument_id ||
      order->order.side!=intent.side ||
      order->external<intent.open_quantity_lots ||
      !risk.bind_route(admission.token,order_id,order_revision,reservation_id))
    return std::nullopt;
  return RoutePlanV1{plan_id,intent.intent_id,intent.tenant_id,
      intent.account_id,order_id,order_revision,reservation_id,
      intent.venue_id,intent.instrument_id,intent.open_quantity_lots,
      admission.token,intent.side,intent.limit_price_ticks};
}

} // namespace gtrader::ems
