#pragma once

#include <gtrader/execution/ingress_journal.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <tuple>
#include <vector>

namespace gtrader::execution_flow {
class DurableIngressSourceRegistry;
class DurableSourceManifestV1;
}

namespace gtrader::positions {

struct PositionSourceCursorV1 {
  execution::IngressStreamV1 stream{};
  std::uint64_t last_classified_sequence{};
  std::size_t fact_count{};
};

// Rebuilt from healthy Ingress journals' BusinessApplied economic facts.
// Deltas are signed execution lots, not authoritative settled positions.
class PositionDeltaProjectionV1 {
  using Key = std::tuple<std::uint64_t,std::uint64_t,std::uint64_t>;
  std::map<Key,std::int64_t> deltas_;
  std::size_t source_fact_count_{};
  std::optional<std::uint64_t> source_sequence_;
  std::vector<PositionSourceCursorV1> source_cursors_;

public:
  [[nodiscard]] static std::optional<PositionDeltaProjectionV1> rebuild(
      const execution::ExecutionIngressJournal& ingress);
  [[nodiscard]] static std::optional<PositionDeltaProjectionV1> rebuild(
      const std::vector<std::reference_wrapper<
          const execution::ExecutionIngressJournal>>& sources);
  [[nodiscard]] static std::optional<PositionDeltaProjectionV1> rebuild(
      const execution_flow::DurableIngressSourceRegistry& registry);
  // Caller-supplied required streams constrain this local scan. This is not
  // a durable manifest or an atomic cross-stream SnapshotToken.
  [[nodiscard]] static std::optional<PositionDeltaProjectionV1>
  rebuild_for_required_sources(
      const execution_flow::DurableIngressSourceRegistry& registry,
      const std::vector<execution::IngressStreamV1>& required);
  [[nodiscard]] static std::optional<PositionDeltaProjectionV1> rebuild(
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry);
  [[nodiscard]] std::optional<std::int64_t> delta_lots(
      std::uint64_t tenant_id, std::uint64_t account_id,
      std::uint64_t instrument_id) const;
  [[nodiscard]] std::size_t source_fact_count() const noexcept {
    return source_fact_count_;
  }
  [[nodiscard]] std::optional<std::uint64_t> source_sequence() const noexcept {
    return source_sequence_;
  }
  [[nodiscard]] const std::vector<PositionSourceCursorV1>& source_cursors()
      const noexcept { return source_cursors_; }
};

} // namespace gtrader::positions
