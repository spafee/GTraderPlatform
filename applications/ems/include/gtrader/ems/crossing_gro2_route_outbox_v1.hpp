#pragma once

#include <gtrader/ems/crossing_hold_handoff_v1.hpp>
#include <gtrader/ems/crossing_route_owner_v1.hpp>
#include <gtrader/ems/durable_grc1_route_outbox_v1.hpp>
#include <gtrader/ems/route_planner_v1.hpp>

#include <filesystem>
#include <optional>

namespace gtrader::ems {

struct CrossingGro2RouteInputV1 {
  std::uint64_t plan_id{},order_id{},order_revision{},reservation_id{};
  std::uint64_t expected_venue_session_id{};
  contracts::ExecutionIntentV1 intent{};
  risk::AdmissionV1 admission{};
  execution::IngressStreamV1 external_stream{};
  CrossingRouteWitnessV1 route_witness{};
  std::filesystem::path pair_path,internal_route_path;
};

// Offline only. Owns the V7 GRO2 Ready/Unknown transition for an original
// Crossing OMS hold; it never creates a second OMS reservation.
class CrossingGro2RouteOutboxV1 {
  std::filesystem::path path_;
  Gro2WalV1 wal_;
  [[nodiscard]] std::optional<CrossingHoldHandoffPayloadV1> capture_payload(
      const CrossingGro2RouteInputV1& input,
      const RoutePlanV1& plan,
      const oms::DurableReservationLedger& oms,
      const risk::DurableQuantityRiskLedgerV1& risk,
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const execution_flow::OpenedIngressSourcesV1& sources,
      const CrossingRouteOwnerV1& owner) const;
  [[nodiscard]] bool verifies_ready(
      const CrossingGro2RouteInputV1& input,
      const oms::DurableReservationLedger& oms,
      const risk::DurableQuantityRiskLedgerV1& risk,
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const execution_flow::OpenedIngressSourcesV1& sources,
      const CrossingRouteOwnerV1& owner) const;
public:
  explicit CrossingGro2RouteOutboxV1(std::filesystem::path path,
      Gro2WalOpenModeV1 mode=Gro2WalOpenModeV1::CreateIfMissing,
      std::function<int(int)> sync={})
      :path_(path),wal_(std::move(path),mode,std::move(sync)) {}
  [[nodiscard]] bool healthy() const noexcept { return wal_.healthy(); }
  [[nodiscard]] std::optional<bool> unknown(std::uint64_t plan_id) const {
    return wal_.unknown(plan_id);
  }
  [[nodiscard]] Gro2ReadyStatusV1 enqueue_ready(
      const CrossingGro2RouteInputV1& input,
      risk::DurableQuantityRiskLedgerV1& risk,
      const oms::DurableReservationLedger& oms,
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const execution_flow::OpenedIngressSourcesV1& sources,
      const CrossingRouteOwnerV1& owner);
  [[nodiscard]] Gro2ClaimStatusV1 claim_fresh(
      const CrossingGro2RouteInputV1& input,
      risk::DurableQuantityRiskLedgerV1& risk,
      const oms::DurableReservationLedger& oms,
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const execution_flow::OpenedIngressSourcesV1& sources,
      const CrossingRouteOwnerV1& owner,
      GatewayClaimQueueV1& queue);
  [[nodiscard]] Gro2ClaimStatusV1 claim_recovered(
      const CrossingGro2RouteInputV1& input,
      const risk::DurableQuantityRiskLedgerV1& risk,
      const oms::DurableReservationLedger& oms,
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const execution_flow::OpenedIngressSourcesV1& sources,
      const CrossingRouteOwnerV1& owner,
      GatewayClaimQueueV1& queue);
  // Ingress-only historical proof. A caller granting Gateway or economic
  // authority must use the Risk-aware overload below.
  [[nodiscard]] bool verifies_unknown(std::uint64_t plan_id,
      const oms::DurableReservationLedger& oms,
      const std::filesystem::path& risk_path,
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const CrossingRouteOwnerV1& owner,
      const std::filesystem::path& pair_path,
      const std::filesystem::path& internal_route_path) const;
  [[nodiscard]] bool verifies_unknown(std::uint64_t plan_id,
      const oms::DurableReservationLedger& oms,
      const risk::DurableQuantityRiskLedgerV1& risk,
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const CrossingRouteOwnerV1& owner,
      const std::filesystem::path& pair_path,
      const std::filesystem::path& internal_route_path) const;
  [[nodiscard]] bool verifies_report(std::uint64_t plan_id,
      const execution::TradeReportV1& report,
      const execution::IngressStreamV1& source,
      const oms::DurableReservationLedger& oms,
      const std::filesystem::path& risk_path,
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const CrossingRouteOwnerV1& owner,
      const std::filesystem::path& pair_path,
      const std::filesystem::path& internal_route_path) const;
};

} // namespace gtrader::ems
