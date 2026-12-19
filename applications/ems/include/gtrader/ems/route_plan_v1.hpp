#pragma once

#include <gtrader/contracts/execution_v1.hpp>

#include <cstdint>

namespace gtrader::ems {

// Pure simulation plan. No venue send capability or Gateway session state.
struct RoutePlanV1 {
  std::uint64_t plan_id{},intent_id{},tenant_id{},account_id{};
  std::uint64_t order_id{},order_revision{},reservation_id{};
  std::uint64_t venue_id{},instrument_id{},lots{},risk_token{};
  contracts::Side side{};
  std::int64_t limit_price_ticks{};
  std::uint64_t expected_venue_session_id{};
  bool operator==(const RoutePlanV1&) const = default;
};

} // namespace gtrader::ems
