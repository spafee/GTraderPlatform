#pragma once

#include <gtrader/execution/durable_correction_journal_v2.hpp>
#include <gtrader/execution/ingress_journal.hpp>
#include <gtrader/oms/durable_reservation_ledger.hpp>
#include <gtrader/execution_flow/durable_correction_recovery_v2.hpp>

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <tuple>
#include <vector>

namespace gtrader::execution_flow {
class DurableSourceManifestV1;
class DurableIngressSourceRegistry;
}

namespace gtrader::positions {

struct CorrectionSourceLocationV2 {
  execution::IngressStreamV1 stream{};
  std::filesystem::path correction_path;
  std::filesystem::path checkpoint_path;
};

// Offline effective lot projection. The manifest-backed overload holds all
// registered sources and one bound correction pair per corrected stream.
// Unresolvable chains return unavailable rather than partial quantities.
class PositionDeltaProjectionV2 {
  using Key=std::tuple<std::uint64_t,std::uint64_t,std::uint64_t>;
  std::map<Key,std::int64_t> deltas_;

  [[nodiscard]] static std::optional<PositionDeltaProjectionV2> rebuild_checked(
      const execution::ExecutionIngressJournal& ingress,
      const execution::DurableCorrectionJournalV2& corrections,
      const oms::DurableReservationLedger& oms,
      const execution_flow::DurableCorrectionRecoveryV2* checkpoint);

public:
  [[nodiscard]] static std::optional<PositionDeltaProjectionV2> rebuild(
      const execution::ExecutionIngressJournal& ingress,
      const execution::DurableCorrectionJournalV2& corrections,
      const oms::DurableReservationLedger& oms);
  [[nodiscard]] static std::optional<PositionDeltaProjectionV2> rebuild(
      const execution::ExecutionIngressJournal& ingress,
      const execution::DurableCorrectionJournalV2& corrections,
      const oms::DurableReservationLedger& oms,
      const execution_flow::DurableCorrectionRecoveryV2& checkpoint);
  [[nodiscard]] static std::optional<PositionDeltaProjectionV2> rebuild(
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const oms::DurableReservationLedger& oms,
      const std::vector<CorrectionSourceLocationV2>& corrections);
  [[nodiscard]] std::optional<std::int64_t> delta_lots(
      std::uint64_t tenant,std::uint64_t account,
      std::uint64_t instrument) const;
};

} // namespace gtrader::positions
