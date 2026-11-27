#pragma once

#include <cstdint>

namespace gtrader::contracts {

enum class Side : std::uint8_t { Buy = 1, Sell = 2 };

// Canonical logical execution intent; it does not represent an OMS order,
// venue order, execution or trade. Ticks/lots require an Instrument master.
struct ExecutionIntentV1 {
  std::uint64_t intent_id{};
  std::uint64_t tenant_id{};
  std::uint64_t account_id{};
  std::uint64_t book_id{};
  std::uint64_t venue_id{};
  std::uint64_t instrument_id{};
  Side side{};
  std::int64_t limit_price_ticks{};
  std::uint64_t open_quantity_lots{};
  // Admission tokens are produced by trusted Risk, not self-asserted by EMS.
  std::uint64_t risk_admission_token{};
};

} // namespace gtrader::contracts
