#include <gtrader/crossing_recovery/joint_economic_handoff_v1.hpp>

#include <utility>
#include <algorithm>

namespace gtrader::crossing_recovery {
namespace {
struct ProofCut {
  std::array<std::uint64_t,3> risk{},oms{};
  std::array<std::uint64_t,4> registry{};
  std::vector<JointSourceCutV1> sources;
  std::optional<risk::LegacyMigrationPublicationCutV1> migration;
  bool operator==(const ProofCut&) const = default;
};

std::optional<ProofCut> verified_cut(
    const risk::DurableQuantityRiskLedgerV1& risk,
    const oms::DurableReservationLedger& oms,
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const std::vector<const execution::ExecutionIngressJournal*>& sources,
    const std::vector<CrossingRoutePublicationV1>& routes) {
  if (!risk.healthy() || !oms.healthy() || !manifest.matches(registry) ||
      sources.size()!=manifest.required().size()) return std::nullopt;
  const auto choices=oms.crossing_external_choices();
  if (!choices || choices->size()!=routes.size()) return std::nullopt;
  for (const auto& choice:*choices) {
    const auto count=std::count_if(routes.begin(),routes.end(),
        [&](const auto& route) {
          if (route.tenant!=choice.tenant ||
              route.reservation!=choice.reservation ||
              route.plan_id!=choice.choice.plan_id || !route.owner ||
              bool(route.gro1)==bool(route.gro2)) return false;
          if (choice.choice.kind==oms::ExternalRouteKindV1::Gro1)
            return route.gro1 && route.gro1->verifies_crossing_route(
                route.plan_id,oms,*route.owner,risk,registry,
                manifest,route.pair_path,route.internal_route_path);
          if (choice.choice.kind==oms::ExternalRouteKindV1::Gro2)
            return route.gro2 && route.gro2->verifies_unknown(
                route.plan_id,oms,risk,manifest,registry,*route.owner,
                route.pair_path,route.internal_route_path);
          return false;
        });
    if (count!=1) return std::nullopt;
  }
  const auto risk_cut=risk.journal_position();
  const auto oms_cut=oms.journal_position();
  const auto migrate=risk.legacy_migration_enabled();
  const auto durable_oms=migrate ? oms.validated_journal_cut() : std::nullopt;
  const auto registry_cut=registry.capture_cut();
  if (!risk_cut || !oms_cut || !registry_cut || (migrate && !durable_oms))
    return std::nullopt;
  ProofCut result{*risk_cut,*oms_cut,
      {registry_cut->device,registry_cut->inode,registry_cut->byte_size,
       registry_cut->prefix_crc32},{},{}};
  result.sources.reserve(sources.size());
  for (const auto* source:sources) {
    if (!source || !source->healthy() || !source->path_identity_matches() ||
        !source->strict_trade_admission_enabled() ||
        source->last_durable_sequence()!=source->last_classified_sequence())
      return std::nullopt;
    const auto cut=source->validated_wal_cut();
    const auto file=source->file_identity();
    if (!cut || !file) return std::nullopt;
    const auto stream=source->stream();
    result.sources.push_back({stream.tenant_id,stream.producer_id,
        stream.partition_key,stream.epoch,file->device,file->inode,
        source->last_classified_sequence(),cut->first,cut->second});
  }
  if (migrate) {
    auto discovery=risk.discover_unreconciled_sources(oms,sources);
    if (discovery.status!=risk::RiskSourceDiscoveryStatusV1::Ready ||
        !discovery.pending_fills.empty() || !discovery.pending_cancels.empty() ||
        !discovery.migration_cut) return std::nullopt;
    result.migration=std::move(discovery.migration_cut);
  } else {
    const auto pending=risk.discover_unreconciled(oms,sources);
    const auto cancels=risk.discover_unreconciled_cancels(oms,sources);
    if (!pending || !pending->empty() || !cancels || !cancels->empty())
      return std::nullopt;
  }
  if (!risk.oms_consistent(oms)) return std::nullopt;
  if (risk.journal_position()!=risk_cut || oms.journal_position()!=oms_cut)
    return std::nullopt;
  const auto registry_after=registry.capture_cut();
  if (!registry_after ||
      std::array<std::uint64_t,4>{registry_after->device,
          registry_after->inode,registry_after->byte_size,
          registry_after->prefix_crc32}!=result.registry) return std::nullopt;
  for (std::size_t i=0;i<sources.size();++i) {
    const auto cut=sources[i]->validated_wal_cut();
    const auto file=sources[i]->file_identity();
    const auto& expected=result.sources[i];
    if (!cut || !file || file->device!=expected.device ||
        file->inode!=expected.inode || sources[i]->last_classified_sequence()!=expected.sequence ||
        cut->first!=expected.bytes || cut->second!=expected.crc)
      return std::nullopt;
  }
  if (result.migration) {
    if (!risk.legacy_migration_cut_is_current(*result.migration) ||
        oms.validated_journal_cut()!=durable_oms || risk.journal_position()!=risk_cut)
      return std::nullopt;
    for (std::size_t i=0;i<sources.size();++i) {
      const auto& expected=result.sources[i];
      if (!sources[i]->observed_wal_matches_disk({expected.bytes,expected.crc}))
        return std::nullopt;
    }
  }
  return result;
}
} // namespace

std::optional<JointEconomicHandoffV1> JointEconomicHandoffV1::read(
    const risk::DurableQuantityRiskLedgerV1& risk,
    const oms::DurableReservationLedger& oms,
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const std::vector<const execution::ExecutionIngressJournal*>& sources,
    const positions::DurablePositionCheckpointV2& checkpoint,
    const std::vector<CrossingRoutePublicationV1>& routes) {
  const auto before=verified_cut(risk,oms,manifest,registry,sources,routes);
  if (!before) return std::nullopt;
  auto settlement=settlement::SettlementFactHandoffV1::read(manifest,registry,
      oms,checkpoint,{},sources,{});
  const auto after=verified_cut(risk,oms,manifest,registry,sources,routes);
  if (!settlement || !after || *after!=*before) return std::nullopt;
  return JointEconomicHandoffV1{std::move(*settlement),before->risk,
      before->oms,before->sources,before->migration};
}

std::optional<JointEconomicHandoffV1> JointEconomicHandoffV1::capture(
    std::uint64_t projection_version,
    const risk::DurableQuantityRiskLedgerV1& risk,
    const oms::DurableReservationLedger& oms,
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const std::vector<const execution::ExecutionIngressJournal*>& sources,
    positions::DurablePositionCheckpointV2& checkpoint,
    const std::vector<CrossingRoutePublicationV1>& routes) {
  const auto before=verified_cut(risk,oms,manifest,registry,sources,routes);
  if (!before || !checkpoint.capture(projection_version,manifest,registry,
          oms,{},sources)) return std::nullopt;
  auto handoff=read(risk,oms,manifest,registry,sources,checkpoint,routes);
  const auto after=verified_cut(risk,oms,manifest,registry,sources,routes);
  if (!handoff || !after || *after!=*before ||
      handoff->migration_cut!=before->migration) return std::nullopt;
  return handoff;
}

} // namespace gtrader::crossing_recovery
