#pragma once

#include <gtrader/gateway_sim/simulated_fill_v1.hpp>
#include <gtrader/ems/route_planner_v1.hpp>
#include <gtrader/ems/durable_route_outbox_v1.hpp>
#include <gtrader/ems/crossing_gro2_route_outbox_v1.hpp>
#include <gtrader/execution/ingress_journal.hpp>

#include <cstdint>
#include <optional>

namespace gtrader::gateway_sim {

// Deterministic test producer. No socket, credential or venue protocol.
class SimulatedGatewayV1 {
public:
  [[nodiscard]] static std::optional<execution::TradeReportV1> fill(
      const ems::RoutePlanV1& plan,
      const execution::IngressStreamV1& stream,
      std::uint64_t producer_sequence,std::uint64_t event_id,
      std::uint64_t execution_id,std::uint64_t venue_session_id,
      std::uint64_t lots,std::int64_t price_ticks) {
    return simulated_fill_v1(plan,stream,producer_sequence,event_id,execution_id,
                             venue_session_id,lots,price_ticks);
  }
  // Offline Crossing handoff: revalidate the original OMS choice, GRO1
  // Unknown and CRO1 proof immediately before producing a simulated report.
  [[nodiscard]] static std::optional<execution::TradeReportV1> fill_crossing(
      const ems::RoutePlanV1& plan,
      const execution::IngressStreamV1& stream,
      std::uint64_t producer_sequence,std::uint64_t event_id,
      std::uint64_t execution_id,std::uint64_t venue_session_id,
      std::uint64_t lots,std::int64_t price_ticks,
      const ems::DurableRouteOutboxV1& outbox,
      const oms::DurableReservationLedger& oms,
      const risk::DurableQuantityRiskLedgerV1& risk,
      const ems::CrossingRouteOwnerV1& owner,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const execution_flow::DurableSourceManifestV1& manifest,
      const std::filesystem::path& pair_path,
      const std::filesystem::path& internal_route_path);
  [[nodiscard]] static std::optional<execution::TradeReportV1> fill_crossing(
      const ems::RoutePlanV1& plan,
      const execution::IngressStreamV1& stream,
      std::uint64_t producer_sequence,std::uint64_t event_id,
      std::uint64_t execution_id,std::uint64_t venue_session_id,
      std::uint64_t lots,std::int64_t price_ticks,
      const ems::CrossingGro2RouteOutboxV1& outbox,
      const oms::DurableReservationLedger& oms,
      const risk::DurableQuantityRiskLedgerV1& risk,
      const ems::CrossingRouteOwnerV1& owner,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const execution_flow::DurableSourceManifestV1& manifest,
      const std::filesystem::path& pair_path,
      const std::filesystem::path& internal_route_path);
};

} // namespace gtrader::gateway_sim
