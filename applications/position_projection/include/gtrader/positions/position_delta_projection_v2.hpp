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

// Borrowed, already locked correction evidence for a caller-owned source cut.
struct OpenedCorrectionSourceV2 {
  execution::IngressStreamV1 stream{};
  const execution::DurableCorrectionJournalV2* journal{};
  const execution_flow::DurableCorrectionRecoveryV2* checkpoint{};
};

struct PositionSnapshotSourceV2 {
  execution::IngressStreamV1 stream{};
  std::uint64_t device{};
  std::uint64_t inode{};
  std::uint64_t durable_sequence{};
  std::uint64_t classified_sequence{};
  std::uint64_t fact_count{};
  std::uint64_t correction_id{};
  std::uint64_t correction_device{};
  std::uint64_t correction_inode{};
  bool reconciled{};
};

// Local as-of read evidence. Not a wire token, durable checkpoint, or ACK.
struct PositionSnapshotTokenV2 {
  std::uint64_t manifest_generation{};
  std::uint64_t manifest_device{};
  std::uint64_t manifest_inode{};
  std::uint64_t oms_device{};
  std::uint64_t oms_inode{};
  std::uint64_t oms_size{};
  std::vector<PositionSnapshotSourceV2> sources;
};
struct PositionCorrectionRevisionV2 {
  std::uint64_t tenant_id{},venue_id{},venue_session_id{},execution_id{};
  std::uint64_t correction_id{},predecessor_revision{},revision{};
  auto operator<=>(const PositionCorrectionRevisionV2&) const = default;
};

// Offline effective lot projection. The manifest-backed overload holds all
// registered sources and one bound correction pair per corrected stream.
// Unresolvable chains return unavailable rather than partial quantities.
class PositionDeltaProjectionV2 {
  using Key=std::tuple<std::uint64_t,std::uint64_t,std::uint64_t>;
  using FactIdentity=std::tuple<std::uint64_t,std::uint64_t,
                                std::uint64_t,std::uint64_t>;
  std::map<Key,std::int64_t> deltas_;
  std::vector<FactIdentity> executions_,corrections_;
  std::vector<PositionCorrectionRevisionV2> correction_revisions_;
  std::optional<PositionSnapshotTokenV2> snapshot_token_;

  [[nodiscard]] static std::optional<PositionDeltaProjectionV2> rebuild_checked(
      const execution::ExecutionIngressJournal& original_ingress,
      const execution::ExecutionIngressJournal& correction_ingress,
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
  [[nodiscard]] static std::optional<PositionDeltaProjectionV2> rebuild_opened(
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const oms::DurableReservationLedger& oms,
      const std::vector<CorrectionSourceLocationV2>& corrections,
      const std::vector<const execution::ExecutionIngressJournal*>& sources,
      const std::vector<OpenedCorrectionSourceV2>& opened_corrections={});
  [[nodiscard]] std::optional<std::int64_t> delta_lots(
      std::uint64_t tenant,std::uint64_t account,
      std::uint64_t instrument) const;
  [[nodiscard]] std::vector<std::pair<Key,std::int64_t>> lots_snapshot()
      const { return {deltas_.begin(),deltas_.end()}; }
  [[nodiscard]] const std::vector<FactIdentity>& execution_identities()
      const noexcept { return executions_; }
  [[nodiscard]] const std::vector<FactIdentity>& correction_identities()
      const noexcept { return corrections_; }
  [[nodiscard]] const std::vector<PositionCorrectionRevisionV2>&
  correction_revisions() const noexcept { return correction_revisions_; }
  [[nodiscard]] const std::optional<PositionSnapshotTokenV2>& snapshot_token()
      const noexcept { return snapshot_token_; }
};

} // namespace gtrader::positions
