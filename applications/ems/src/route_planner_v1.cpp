#include <gtrader/ems/route_planner_v1.hpp>
#include <gtrader/execution_flow/source_manifest.hpp>

#include <algorithm>
#include <set>
#include <tuple>

namespace gtrader::ems {

std::optional<RoutePlanV1> RoutePlannerV1::plan(
    std::uint64_t plan_id,const contracts::ExecutionIntentV1& intent,
    const risk::AdmissionV1& admission,
    risk::DurableQuantityRiskLedgerV1& risk,
    const oms::DurableReservationLedger& oms,
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const execution_flow::OpenedIngressSourcesV1& sources,
    std::uint64_t order_id,std::uint64_t order_revision,
    std::uint64_t reservation_id) {
  if (!plan_id || !order_id || !order_revision || !reservation_id ||
      !risk.verifies(admission,intent) || !oms.path_identity_matches() ||
      !risk.oms_consistent(oms))
    return std::nullopt;
  if (sources.size()!=manifest.required().size() ||
      !manifest.matches(registry)) return std::nullopt;
  std::set<std::tuple<std::uint64_t,std::uint64_t,
                      std::uint64_t,std::uint64_t>> seen;
  for (const auto& source : sources) {
    if (!source || !source->healthy() ||
        !source->path_identity_matches() ||
        source->last_durable_sequence()!=source->last_classified_sequence())
      return std::nullopt;
    const auto current=source->stream();
    if (!seen.emplace(current.tenant_id,current.producer_id,
                      current.partition_key,current.epoch).second)
      return std::nullopt;
    const auto found=std::find_if(registry.sources().begin(),
        registry.sources().end(),[&](const auto& registered) {
          return registered.stream.tenant_id==current.tenant_id &&
                 registered.stream.producer_id==current.producer_id &&
                 registered.stream.partition_key==current.partition_key &&
                 registered.stream.epoch==current.epoch &&
                 registered.path==source->path();
        });
    const auto identity=source->file_identity();
    if (found==registry.sources().end() || !identity ||
        identity->device!=found->device ||
        identity->inode!=found->inode) return std::nullopt;
  }
  // Cancel facts have no Risk/OMS reconciler yet. Keep the offline route
  // gate closed until the durable cancellation transition is implemented.
  for (const auto& source : sources)
    if (!source->cancel_facts_snapshot().empty()) return std::nullopt;
  const auto pending=risk.discover_unreconciled(oms,sources);
  if (!pending || !pending->empty()) return std::nullopt;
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
      !manifest.matches(registry) ||
      !risk.bind_route(admission.token,order_id,order_revision,reservation_id))
    return std::nullopt;
  const auto post_bind_pending=risk.discover_unreconciled(oms,sources);
  for (const auto& source : sources)
    if (!source->cancel_facts_snapshot().empty()) return std::nullopt;
  if (!risk.oms_consistent(oms) || !post_bind_pending ||
      !post_bind_pending->empty()) return std::nullopt;
  return RoutePlanV1{plan_id,intent.intent_id,intent.tenant_id,
      intent.account_id,order_id,order_revision,reservation_id,
      intent.venue_id,intent.instrument_id,intent.open_quantity_lots,
      admission.token,intent.side,intent.limit_price_ticks};
}

} // namespace gtrader::ems
