#pragma once

#include <gtrader/execution/ingress_journal.hpp>

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <tuple>

namespace gtrader::positions {

// Rebuilt from one healthy Ingress journal's BusinessApplied economic facts.
// Deltas are signed execution lots, not authoritative settled positions.
class PositionDeltaProjectionV1 {
  using Key = std::tuple<std::uint64_t,std::uint64_t,std::uint64_t>;
  std::map<Key,std::int64_t> deltas_;
  std::size_t source_fact_count_{};
  std::uint64_t source_sequence_{};

public:
  [[nodiscard]] static std::optional<PositionDeltaProjectionV1> rebuild(
      const execution::ExecutionIngressJournal& ingress);
  [[nodiscard]] std::optional<std::int64_t> delta_lots(
      std::uint64_t tenant_id, std::uint64_t account_id,
      std::uint64_t instrument_id) const;
  [[nodiscard]] std::size_t source_fact_count() const noexcept {
    return source_fact_count_;
  }
  [[nodiscard]] std::uint64_t source_sequence() const noexcept {
    return source_sequence_;
  }
};

} // namespace gtrader::positions
