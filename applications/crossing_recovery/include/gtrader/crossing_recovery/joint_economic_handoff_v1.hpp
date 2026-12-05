#pragma once

#include <gtrader/risk/durable_quantity_risk_ledger_v1.hpp>
#include <gtrader/settlement/settlement_handoff_v1.hpp>
#include <gtrader/ems/durable_route_outbox_v1.hpp>
#include <gtrader/ems/crossing_gro2_route_outbox_v1.hpp>

#include <array>
#include <cstdint>
#include <optional>
#include <vector>

namespace gtrader::crossing_recovery {

struct JointSourceCutV1 {
  std::uint64_t tenant{},producer{},partition{},epoch{};
  std::uint64_t device{},inode{},sequence{},bytes{};
  std::uint32_t crc{};
  bool operator==(const JointSourceCutV1&) const = default;
};
struct CrossingRoutePublicationV1 {
  std::uint64_t tenant{},reservation{},plan_id{};
  const ems::DurableRouteOutboxV1* gro1{};
  const ems::CrossingRouteOwnerV1* owner{};
  std::filesystem::path pair_path,internal_route_path;
  const ems::CrossingGro2RouteOutboxV1* gro2{};
};

// Offline completeness value. A durable Position checkpoint is not published
// as a Crossing Settlement result until every authority verifies again.
struct JointEconomicHandoffV1 {
  settlement::SettlementFactHandoffV1 settlement;
  std::array<std::uint64_t,3> risk_cut{};
  std::array<std::uint64_t,3> oms_cut{};
  std::vector<JointSourceCutV1> source_cuts;
  std::optional<risk::LegacyMigrationPublicationCutV1> migration_cut;

  [[nodiscard]] static std::optional<JointEconomicHandoffV1> capture(
      std::uint64_t projection_version,
      const risk::DurableQuantityRiskLedgerV1& risk,
      const oms::DurableReservationLedger& oms,
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const std::vector<const execution::ExecutionIngressJournal*>& sources,
      positions::DurablePositionCheckpointV2& checkpoint,
      const std::vector<CrossingRoutePublicationV1>& routes={});

  [[nodiscard]] static std::optional<JointEconomicHandoffV1> read(
      const risk::DurableQuantityRiskLedgerV1& risk,
      const oms::DurableReservationLedger& oms,
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const std::vector<const execution::ExecutionIngressJournal*>& sources,
      const positions::DurablePositionCheckpointV2& checkpoint,
      const std::vector<CrossingRoutePublicationV1>& routes={});
};

} // namespace gtrader::crossing_recovery
