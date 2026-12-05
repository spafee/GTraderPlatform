#pragma once

#include <gtrader/ems/crossing_hold_handoff_v1.hpp>
#include <gtrader/ems/route_planner_v1.hpp>
#include <gtrader/execution_flow/durable_pair_recovery.hpp>
#include <gtrader/execution_flow/internal_pair_route_v1.hpp>
#include <gtrader/execution_flow/legacy_pair_migration_v1.hpp>

namespace gtrader::ems {

// Keeps the read-side pair, route and migration evidence open while the caller
// captures the journal cuts for a Crossing handoff.
class CrossingPairEvidence {
  execution_flow::DurablePairRecovery pair_;
  execution_flow::DurableInternalPairRouteV1 route_;
  std::optional<execution_flow::LegacyPairMigrationRecordV1> record_;
  std::optional<execution_flow::LegacyPairQuarantineReaderV1> inventory_;
  std::optional<CrossingMigrationHandoffV1> migration_;
  const execution::ExecutionIngressJournal* buy_{};
  const execution::ExecutionIngressJournal* sell_{};

public:
  CrossingPairEvidence(const std::filesystem::path& pair_path,
      const std::filesystem::path& route_path,const RoutePlanV1& plan,
      const execution::IngressStreamV1& external,
      const risk::DurableQuantityRiskLedgerV1& risk,
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const execution_flow::OpenedIngressSourcesV1& sources);

  bool verifies(const oms::DurableReservationLedger& oms,
      const execution_flow::DurableIngressSourceRegistry& registry) const;
  const auto& buy() const { return *buy_; }
  const auto& sell() const { return *sell_; }
  const auto& migration() const { return migration_; }
};

bool crossing_migration_matches_risk(
    const std::optional<CrossingMigrationHandoffV1>& migration,
    const risk::DurableQuantityRiskLedgerV1& risk);

bool crossing_source_roles_match(
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const CrossingHoldHandoffPayloadV1& payload);

} // namespace gtrader::ems
