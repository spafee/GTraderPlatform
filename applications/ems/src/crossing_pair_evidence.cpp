#include "crossing_pair_evidence.hpp"

#include <algorithm>

namespace gtrader::ems {
namespace {
bool same_stream(const execution::IngressStreamV1& a,
                 const execution::IngressStreamV1& b) {
  return a.tenant_id==b.tenant_id && a.producer_id==b.producer_id &&
      a.partition_key==b.partition_key && a.epoch==b.epoch;
}

const execution::ExecutionIngressJournal* find_source(
    const execution_flow::OpenedIngressSourcesV1& sources,
    const execution::IngressStreamV1& stream) {
  const execution::ExecutionIngressJournal* result=nullptr;
  for (const auto& source:sources) {
    if (!source || !same_stream(source->stream(),stream)) continue;
    if (result) return nullptr;
    result=source.get();
  }
  return result;
}

execution::IngressStreamV1 stream_for(const runtime::EventIdentityV1& event,
                                      std::uint64_t epoch) {
  return {event.tenant_id,event.producer_id,event.partition_key,epoch};
}
} // namespace

CrossingPairEvidence::CrossingPairEvidence(
    const std::filesystem::path& pair_path,const std::filesystem::path& route_path,
    const RoutePlanV1& plan,const execution::IngressStreamV1& external,
    const risk::DurableQuantityRiskLedgerV1& risk,
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const execution_flow::OpenedIngressSourcesV1& sources)
    : pair_(pair_path,std::nullopt,execution_flow::PairOpenMode::InspectExistingReadOnly),
      route_(route_path,execution_flow::InternalPairRouteOpenModeV1::RecoverExisting) {
  if (!pair_.healthy() || !route_.healthy() || !pair_.checkpointed()) return;
  const bool shared=pair_.version()==1;
  const std::size_t count=shared ? 2 : 3;
  if (sources.size()!=count || manifest.required().size()!=count ||
      registry.sources().size()!=count) return;
  const auto& binding=pair_.binding();
  const auto& admitted=binding.admitted;
  if (admitted.proposal.tenant_id!=plan.tenant_id ||
      !((admitted.buy_order_id==plan.order_id &&
         admitted.buy_revision==plan.order_revision) ||
        (admitted.sell_order_id==plan.order_id &&
         admitted.sell_revision==plan.order_revision))) return;

  if (!pair_.route_binding()) {
    if (!risk.legacy_migration_enabled()) return;
    const auto& inventory_path=risk.legacy_quarantine_inventory_path();
    const auto& directory=risk.legacy_migration_directory();
    const auto record_path=execution_flow::legacy_pair_migration_record_path(
        directory,plan.tenant_id,binding.command_id);
    const auto inventory_cut=CrossingHoldHandoffV1::capture_file_cut(inventory_path);
    const auto record_cut=CrossingHoldHandoffV1::capture_file_cut(record_path);
    if (!inventory_cut || !record_cut) return;
    auto recovered=execution_flow::recover_legacy_pair_migration(
        directory,plan.tenant_id,binding.command_id);
    if (!recovered.record) return;
    record_=std::move(recovered.record);
    inventory_.emplace(inventory_path);
    migration_=CrossingMigrationHandoffV1{
        pair_.version(),inventory_path,record_path,*inventory_cut,*record_cut};
  }

  const auto& scoped=record_ ? record_->archived_route.scoped : *pair_.scoped_binding();
  const auto* buy=find_source(sources,stream_for(binding.buy_event,scoped.buy_epoch));
  const auto* sell=find_source(sources,stream_for(binding.sell_event,scoped.sell_epoch));
  const auto* external_source=find_source(sources,external);
  if (!buy || !sell || (buy==sell)!=shared || !external_source ||
      external_source==buy || external_source==sell ||
      !external_source->path_identity_matches()) return;
  buy_=buy;
  sell_=sell;
}

bool CrossingPairEvidence::verifies(const oms::DurableReservationLedger& oms,
    const execution_flow::DurableIngressSourceRegistry& registry) const {
  if (!buy_ || !sell_) return false;
  if (!record_) return pair_.verifies_checkpoint(oms,*buy_,*sell_,registry,route_);
  return execution_flow::verifies_legacy_pair_migration(
      *record_,pair_,*inventory_,oms,*buy_,*sell_,registry,route_) &&
      CrossingHoldHandoffV1::verify_migration(*migration_);
}

bool crossing_migration_matches_risk(
    const std::optional<CrossingMigrationHandoffV1>& migration,
    const risk::DurableQuantityRiskLedgerV1& risk) {
  return !migration || (risk.legacy_migration_enabled() &&
      migration->inventory_path==risk.legacy_quarantine_inventory_path() &&
      migration->record_path.parent_path()==risk.legacy_migration_directory() &&
      CrossingHoldHandoffV1::verify_migration(*migration));
}

bool crossing_source_roles_match(
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const CrossingHoldHandoffPayloadV1& payload) {
  const auto& buy=payload.cuts[6];
  const auto& sell=payload.cuts[7];
  const bool shared=payload.migration && payload.migration->pair_version==1;
  if (registry.sources().size()!=(shared ? 2U : 3U) ||
      manifest.required().size()!=registry.sources().size() ||
      (buy==sell)!=shared) return false;
  const auto& stream=payload.external_stream;
  const execution::IngressStreamV1 external{stream[0],stream[1],stream[2],stream[3]};
  return std::count_if(registry.sources().begin(),registry.sources().end(),
      [&](const auto& source) {
        if (!same_stream(source.stream,external)) return false;
        const auto cut=CrossingHoldHandoffV1::capture_file_cut(source.path);
        return cut && cut->at(1)==source.device && cut->at(2)==source.inode &&
            cut->at(0)!=buy[0] && cut->at(0)!=sell[0];
      })==1;
}

} // namespace gtrader::ems
