#pragma once

#include <gtrader/ems/route_plan_v1.hpp>
#include <gtrader/execution/fact_ledger.hpp>
#include <gtrader/execution/ingress_stream_v1.hpp>

#include <cstdint>
#include <optional>

namespace gtrader::gateway_sim {

// Deterministic in-memory fill for a simulated route.
[[nodiscard]] std::optional<execution::TradeReportV1> simulated_fill_v1(
    const ems::RoutePlanV1& plan,
    const execution::IngressStreamV1& stream,
    std::uint64_t producer_sequence,std::uint64_t event_id,
    std::uint64_t execution_id,std::uint64_t venue_session_id,
    std::uint64_t lots,std::int64_t price_ticks) noexcept;

} // namespace gtrader::gateway_sim
