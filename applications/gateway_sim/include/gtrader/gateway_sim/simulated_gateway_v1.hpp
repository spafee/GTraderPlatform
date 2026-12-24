#pragma once

#include <gtrader/gateway_sim/simulated_fill_v1.hpp>
#include <gtrader/ems/route_planner_v1.hpp>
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
};

} // namespace gtrader::gateway_sim
