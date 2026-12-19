#pragma once

#include <gtrader/execution_projection/simulated_counter_v1.hpp>

namespace gtrader::execution_projection::detail {

enum class PendingFees { OnFillOnly, ReserveWorking };

struct CounterCashV1 {
  std::uint64_t balance{},available{},used{},frozen{},commission{},frozen_commission{};
};

// Cold reconciliation only. Check each liability against the remaining
// balance before multiplying. No rounding, price conversion or netting.
inline std::optional<CounterCashV1> counter_cash(CounterFundingV1 rates,
    std::uint64_t fills,std::uint64_t working,PendingFees policy) noexcept {
  const auto [opening,margin,fee]=rates;
  if (!margin || (fee && fills>opening/fee)) return {};
  CounterCashV1 cash;
  cash.commission=fills*fee;
  cash.balance=opening-cash.commission;
  if (fills>cash.balance/margin) return {};
  cash.used=fills*margin;
  cash.available=cash.balance-cash.used;
  if (working>cash.available/margin) return {};
  cash.frozen=working*margin;
  cash.available-=cash.frozen;
  if (policy==PendingFees::ReserveWorking && fee) {
    if (working>cash.available/fee) return {};
    cash.frozen_commission=working*fee;
    cash.available-=cash.frozen_commission;
  }
  return cash;
}

} // namespace gtrader::execution_projection::detail
