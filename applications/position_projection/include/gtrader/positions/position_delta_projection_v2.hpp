#pragma once

#include <gtrader/execution/durable_correction_journal_v2.hpp>
#include <gtrader/execution/ingress_journal.hpp>
#include <gtrader/oms/durable_reservation_ledger.hpp>
#include <gtrader/execution_flow/durable_correction_recovery_v2.hpp>
#include <gtrader/execution_flow/materialized_baseline_format_v1.hpp>
#include <gtrader/execution_flow/cumulative_baseline_format_v2.hpp>

#include <array>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <tuple>
#include <utility>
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
  // Observation used to bind a new checkpoint to this exact rebuild.
  std::optional<std::pair<std::uint64_t,std::uint32_t>> observed_wal_cut{};
  std::optional<std::array<std::uint64_t,4>> observed_correction_cut{};
  std::optional<std::array<std::uint64_t,4>> observed_recovery_cut{};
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
  std::optional<std::array<std::uint64_t,4>> observed_registry_cut{},observed_oms_cut{};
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
  struct BaselineState {
    execution_flow::HistoricalBaselineReferenceV1 reference;
    std::optional<execution_flow::RetiredLineageProofV1> proof;
    std::optional<execution_flow::HistoricalBaselineReferenceV2> cumulative;
    std::set<std::size_t> retired_indices;
    execution_flow::HistoricalFactArchiveV1 archive;
    const execution_flow::DurableSourceManifestV1* manifest{};
    const execution_flow::DurableIngressSourceRegistry* registry{};
    const oms::DurableReservationLedger* oms{};
    std::vector<const execution::ExecutionIngressJournal*> active_sources;
    std::vector<std::pair<std::uint64_t,std::uint32_t>> wal_cuts;
    std::array<std::uint64_t,3> oms_cut{};
  };
  std::optional<BaselineState> baseline_;
  [[nodiscard]] bool baseline_matches() const;
  [[nodiscard]] static std::optional<PositionDeltaProjectionV2>
  rebuild_verified(BaselineState state,
      const execution_flow::MaterializedBaselinePayloadV1& payload,
      const std::vector<const execution::ExecutionIngressJournal*>&
          active_sources);

  [[nodiscard]] static std::optional<PositionDeltaProjectionV2> rebuild_checked(
      const execution::ExecutionIngressJournal& original_ingress,
      const execution::ExecutionIngressJournal& correction_ingress,
      const execution::DurableCorrectionJournalV2& corrections,
      const oms::DurableReservationLedger& oms,
      const execution_flow::DurableCorrectionRecoveryV2* checkpoint);

public:
  [[nodiscard]] static std::optional<PositionDeltaProjectionV2>
  rebuild_from_baseline(
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const oms::DurableReservationLedger& oms,
      const execution_flow::HistoricalFactArchiveV1& archive,
      const execution_flow::HistoricalBaselineReferenceV1& reference,
      const execution_flow::RetiredLineageProofV1& proof,
      const std::vector<const execution::ExecutionIngressJournal*>&
          active_sources,
      const std::vector<CorrectionSourceLocationV2>& corrections={},
      const std::vector<OpenedCorrectionSourceV2>& opened_corrections={});
  [[nodiscard]] static std::optional<PositionDeltaProjectionV2>
  rebuild_from_cumulative_baseline(
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const oms::DurableReservationLedger& oms,
      const execution_flow::HistoricalBaselineReferenceV2& reference,
      const std::vector<const execution::ExecutionIngressJournal*>&
          active_sources);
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
      const std::vector<CorrectionSourceLocationV2>& corrections,
      execution::IngressReconciliationVerifierV1 verify_reconciliation={},
      std::function<bool(const execution::TradeReportV1&)> recovery_admission={});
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
  [[nodiscard]] std::optional<std::vector<std::pair<Key,std::int64_t>>>
  lots_snapshot() const {
    if (!baseline_matches()) return std::nullopt;
    return std::vector<std::pair<Key,std::int64_t>>{
        deltas_.begin(),deltas_.end()};
  }
  [[nodiscard]] std::optional<std::vector<FactIdentity>>
  execution_identities() const {
    if (!baseline_matches()) return std::nullopt;
    return executions_;
  }
  [[nodiscard]] std::optional<std::vector<FactIdentity>>
  correction_identities() const {
    if (!baseline_matches()) return std::nullopt;
    return corrections_;
  }
  [[nodiscard]] std::optional<std::vector<PositionCorrectionRevisionV2>>
  correction_revisions() const {
    if (!baseline_matches()) return std::nullopt;
    return correction_revisions_;
  }
  [[nodiscard]] std::optional<PositionSnapshotTokenV2> snapshot_token()
      const {
    if (!baseline_matches()) return std::nullopt;
    return snapshot_token_;
  }
};

} // namespace gtrader::positions
