#pragma once

#include <gtrader/contracts/execution_v1.hpp>

#include <compare>
#include <cstdint>

namespace gtrader::risk {

struct QuantityRiskScopeV1 {
  std::uint64_t tenant_id{},account_id{},instrument_id{};
  auto operator<=>(const QuantityRiskScopeV1&) const = default;
};

struct AdmissionV1 {
  std::uint64_t token{};
  std::uint64_t command_id{};
  contracts::ExecutionIntentV1 intent{};
};

} // namespace gtrader::risk
