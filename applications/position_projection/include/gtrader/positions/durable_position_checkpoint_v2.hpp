#pragma once
#include <gtrader/runtime/retirement_publication_fence.hpp>

#include <gtrader/positions/position_delta_projection_v2.hpp>

#include <cstdint>
#include <array>
#include <filesystem>
#include <functional>
#include <optional>
#include <vector>

namespace gtrader::positions {

enum class PositionCheckpointOpenModeV2 : std::uint8_t {
  CreateIfMissing, RecoverExisting
};
enum class PositionCheckpointStatusV2 : std::uint8_t {
  Ready, WriterBusy, Missing, Corrupt, IoError
};

// Offline durable lot projection and exact evidence cut. It is neither an
// upstream ACK nor a source-retirement authorization.
class DurablePositionCheckpointV2 : private runtime::ForkBoundOwnerV1 {
  std::filesystem::path path_;
  std::uint64_t consumer_id_{};
  int descriptor_{-1};
  bool healthy_{};
  PositionCheckpointStatusV2 status_{PositionCheckpointStatusV2::IoError};
  std::optional<std::vector<std::uint8_t>> current_payload_;
  std::uint16_t current_version_{};
  std::vector<std::vector<std::uint8_t>> history_;
  std::optional<std::array<std::uint64_t,4>> current_file_cut_;
  std::function<int(int)> before_sync_;
  execution::IngressReconciliationVerifierV1 verify_reconciliation_;
  std::function<bool(const execution::TradeReportV1&)> recovery_admission_;

  void fail(PositionCheckpointStatusV2 status) noexcept;
  void recover(bool created);

public:
  // Recovery callbacks apply when capture or verify opens the sources.
  DurablePositionCheckpointV2(std::filesystem::path path,
      std::uint64_t consumer_id,
      PositionCheckpointOpenModeV2 mode=
          PositionCheckpointOpenModeV2::CreateIfMissing,
      std::function<int(int)> before_sync={},
      execution::IngressReconciliationVerifierV1 verify_reconciliation={},
      std::function<bool(const execution::TradeReportV1&)> recovery_admission={});
  ~DurablePositionCheckpointV2();
  DurablePositionCheckpointV2(const DurablePositionCheckpointV2&)=delete;
  DurablePositionCheckpointV2& operator=(
      const DurablePositionCheckpointV2&)=delete;

  [[nodiscard]] bool healthy() const noexcept { return healthy_; }
  [[nodiscard]] PositionCheckpointStatusV2 status() const noexcept {
    return status_;
  }
  [[nodiscard]] const std::filesystem::path& path() const noexcept {
    return path_;
  }
  // Validates the entire checkpoint file against the recovered/appended cut.
  // This does not verify its bound business evidence; call verify() for that.
  [[nodiscard]] std::optional<std::array<std::uint64_t,4>>
  validated_checkpoint_file_cut() const;
  [[nodiscard]] bool capture(std::uint64_t projection_version,
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const oms::DurableReservationLedger& oms,
      const std::vector<CorrectionSourceLocationV2>& corrections,
      const std::vector<const execution::ExecutionIngressJournal*>& sources={},
      const std::vector<OpenedCorrectionSourceV2>& opened_corrections={});
  [[nodiscard]] bool verify(
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const oms::DurableReservationLedger& oms,
      const std::vector<CorrectionSourceLocationV2>& corrections,
      const std::vector<const execution::ExecutionIngressJournal*>& sources={},
      const std::vector<OpenedCorrectionSourceV2>& opened_corrections={}) const;
  [[nodiscard]] bool capture_baseline(
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const oms::DurableReservationLedger& oms,
      const execution_flow::HistoricalFactArchiveV1& archive,
      const execution_flow::HistoricalBaselineReferenceV1& reference,
      const execution_flow::RetiredLineageProofV1& proof,
      const std::vector<const execution::ExecutionIngressJournal*>&
          active_sources);
  [[nodiscard]] bool verify_baseline(
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const oms::DurableReservationLedger& oms,
      const execution_flow::HistoricalFactArchiveV1& archive,
      const execution_flow::HistoricalBaselineReferenceV1& reference,
      const execution_flow::RetiredLineageProofV1& proof,
      const std::vector<const execution::ExecutionIngressJournal*>&
          active_sources) const;
  [[nodiscard]] bool capture_cumulative_baseline(
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const oms::DurableReservationLedger& oms,
      const execution_flow::HistoricalBaselineReferenceV2& reference,
      const std::vector<const execution::ExecutionIngressJournal*>&
          active_sources);
  [[nodiscard]] bool verify_cumulative_baseline(
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const oms::DurableReservationLedger& oms,
      const execution_flow::HistoricalBaselineReferenceV2& reference,
      const std::vector<const execution::ExecutionIngressJournal*>&
          active_sources) const;
};

} // namespace gtrader::positions
