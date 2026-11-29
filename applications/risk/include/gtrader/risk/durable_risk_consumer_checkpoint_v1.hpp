#pragma once
#include <gtrader/runtime/retirement_publication_fence.hpp>

#include <gtrader/risk/durable_quantity_risk_ledger_v1.hpp>

#include <cstdint>
#include <array>
#include <filesystem>
#include <functional>
#include <optional>
#include <utility>
#include <vector>

namespace gtrader::risk {

enum class RiskConsumerCheckpointOpenModeV1 : std::uint8_t {
  CreateIfMissing, RecoverExisting
};
enum class RiskConsumerCheckpointStatusV1 : std::uint8_t {
  Ready, WriterBusy, Missing, Corrupt, IoError
};
using RiskCorrectionCheckpointInputsV1=std::vector<std::pair<
    const execution::DurableCorrectionJournalV2*,
    const execution_flow::DurableCorrectionRecoveryV2*>>;

// A local consumer cut. It is neither a producer close nor retirement proof.
class DurableRiskConsumerCheckpointV1 : private runtime::ForkBoundOwnerV1 {
  std::filesystem::path path_;
  std::uint64_t consumer_id_{};
  int descriptor_{-1};
  bool healthy_{};
  RiskConsumerCheckpointStatusV1 status_{
      RiskConsumerCheckpointStatusV1::IoError};
  std::optional<std::vector<std::uint8_t>> current_payload_;
  std::uint16_t current_version_{};
  std::optional<std::array<std::uint64_t,4>> current_file_cut_;
  std::function<int(int)> before_sync_;

  void fail(RiskConsumerCheckpointStatusV1 status) noexcept;
  void recover(bool created);

public:
  DurableRiskConsumerCheckpointV1(std::filesystem::path path,
      std::uint64_t consumer_id,
      RiskConsumerCheckpointOpenModeV1 mode=
          RiskConsumerCheckpointOpenModeV1::CreateIfMissing,
      std::function<int(int)> before_sync={});
  ~DurableRiskConsumerCheckpointV1();
  DurableRiskConsumerCheckpointV1(const DurableRiskConsumerCheckpointV1&)=delete;
  DurableRiskConsumerCheckpointV1& operator=(
      const DurableRiskConsumerCheckpointV1&)=delete;

  [[nodiscard]] bool healthy() const noexcept { return healthy_; }
  [[nodiscard]] RiskConsumerCheckpointStatusV1 status() const noexcept {
    return status_;
  }
  [[nodiscard]] const std::filesystem::path& path() const noexcept {
    return path_;
  }
  // Validates the entire checkpoint file against the recovered/appended cut.
  // This does not verify its bound business evidence; call verify() for that.
  [[nodiscard]] std::optional<std::array<std::uint64_t,4>>
  validated_checkpoint_file_cut() const;
  [[nodiscard]] bool capture(
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const DurableQuantityRiskLedgerV1& risk,
      const oms::DurableReservationLedger& oms,
      const std::vector<const execution::ExecutionIngressJournal*>& sources,
      const RiskCorrectionCheckpointInputsV1& corrections);
  [[nodiscard]] bool verify(
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const DurableQuantityRiskLedgerV1& risk,
      const oms::DurableReservationLedger& oms,
      const std::vector<const execution::ExecutionIngressJournal*>& sources,
      const RiskCorrectionCheckpointInputsV1& corrections) const;
  [[nodiscard]] bool capture_baseline(
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const DurableQuantityRiskLedgerV1& risk,
      const oms::DurableReservationLedger& oms,
      const execution_flow::HistoricalBaselineReferenceV1& reference,
      const std::vector<const execution::ExecutionIngressJournal*>&
          active_sources,
      const RiskCorrectionCheckpointInputsV1& corrections);
  [[nodiscard]] bool verify_baseline(
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const DurableQuantityRiskLedgerV1& risk,
      const oms::DurableReservationLedger& oms,
      const execution_flow::HistoricalBaselineReferenceV1& reference,
      const std::vector<const execution::ExecutionIngressJournal*>&
          active_sources,
      const RiskCorrectionCheckpointInputsV1& corrections) const;
  [[nodiscard]] bool capture_cumulative_baseline(
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const DurableQuantityRiskLedgerV1& risk,
      const oms::DurableReservationLedger& oms,
      const execution_flow::HistoricalBaselineReferenceV2& reference,
      const std::vector<const execution::ExecutionIngressJournal*>&
          active_sources,
      const RiskCorrectionCheckpointInputsV1& corrections);
  [[nodiscard]] bool verify_cumulative_baseline(
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const DurableQuantityRiskLedgerV1& risk,
      const oms::DurableReservationLedger& oms,
      const execution_flow::HistoricalBaselineReferenceV2& reference,
      const std::vector<const execution::ExecutionIngressJournal*>&
          active_sources,
      const RiskCorrectionCheckpointInputsV1& corrections) const;
};

} // namespace gtrader::risk
