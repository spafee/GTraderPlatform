#pragma once

#include <gtrader/execution_projection/simulated_counter_v1.hpp>

namespace gtrader::execution_projection::detail {

enum class PendingFees { OnFillOnly, ReserveWorking };

struct CounterCashV1 {
  std::uint64_t balance{},available{},used{},frozen{},commission{},frozen_commission{};
};

// Owner admission and reconciliation both debit each liability in order.
// Reject products outside uint64_t before comparing against remaining cash.
inline std::optional<CounterCashV1> counter_cash(CounterFundingV1 rates,
    std::uint64_t fills,std::uint64_t working,PendingFees policy) noexcept {
  const auto [opening,margin,fee]=rates;
  CounterCashV1 cash;
  if (!margin || __builtin_mul_overflow(fills,fee,&cash.commission) ||
      cash.commission>opening) return {};
  cash.balance=opening-cash.commission;
  if (__builtin_mul_overflow(fills,margin,&cash.used) || cash.used>cash.balance) return {};
  cash.available=cash.balance-cash.used;
  if (__builtin_mul_overflow(working,margin,&cash.frozen) || cash.frozen>cash.available) return {};
  cash.available-=cash.frozen;
  if (policy==PendingFees::ReserveWorking && fee) {
    if (__builtin_mul_overflow(working,fee,&cash.frozen_commission) ||
        cash.frozen_commission>cash.available) return {};
    cash.available-=cash.frozen_commission;
  }
  return cash;
}

} // namespace gtrader::execution_projection::detail
