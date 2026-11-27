#pragma once

#include <gtrader/execution/durable_correction_journal_v2.hpp>
#include <gtrader/execution/ingress_journal.hpp>
#include <gtrader/oms/durable_reservation_ledger.hpp>

#include <cstdint>
#include <map>
#include <optional>
#include <tuple>

namespace gtrader::positions {

// Offline single-source effective lot projection. Unresolvable correction
// chains return unavailable rather than presenting a partial quantity.
class PositionDeltaProjectionV2 {
  using Key=std::tuple<std::uint64_t,std::uint64_t,std::uint64_t>;
  std::map<Key,std::int64_t> deltas_;

public:
  [[nodiscard]] static std::optional<PositionDeltaProjectionV2> rebuild(
      const execution::ExecutionIngressJournal& ingress,
      const execution::DurableCorrectionJournalV2& corrections,
      const oms::DurableReservationLedger& oms);
  [[nodiscard]] std::optional<std::int64_t> delta_lots(
      std::uint64_t tenant,std::uint64_t account,
      std::uint64_t instrument) const;
};

} // namespace gtrader::positions
