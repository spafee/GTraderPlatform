#pragma once

#include <gtrader/contracts/execution_v1.hpp>

#include <cstdint>

namespace gtrader::contracts {

// Complete effective trade after a simulated venue Replace. This is a
// logical value contract; its C++ layout is not a disk or network format.
struct ReplacementTradeV2 {
  std::uint64_t account_id{};
  std::uint64_t instrument_id{};
  Side side{};
  std::uint64_t order_id{};
  std::uint64_t order_revision{};
  std::uint64_t quantity_lots{};
  std::int64_t price_ticks{};
  bool operator==(const ReplacementTradeV2&) const = default;
};

} // namespace gtrader::contracts
