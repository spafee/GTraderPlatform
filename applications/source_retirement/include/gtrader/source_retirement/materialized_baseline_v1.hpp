#pragma once

#include <gtrader/source_retirement/current_retirement_view_v1.hpp>
#include <gtrader/execution_flow/materialized_baseline_format_v1.hpp>

#include <filesystem>
#include <functional>
#include <optional>

namespace gtrader::source_retirement {

// Coordinates an offline origin rebuild and publishes a neutral GHB1 frame.
// This object does not authorize old WAL removal or live trading.
class MaterializedBaselineV1 {
  execution_flow::MaterializedBaselineFormatV1 format_;

public:
  [[nodiscard]] static std::optional<MaterializedBaselineV1> publish(
      const std::filesystem::path& path,
      const DurableSuccessorManifestV1& retired,
      const DurableCurrentLineageAnchorV1& anchor,
      const DurableRetirementTransitionV1& transition,
      const RetirementHistoryInputsV1& history,
      const RetirementReadinessInputsV1& current,
      const execution_flow::HistoricalFactArchiveV1& archive,
      std::function<int(int)> before_sync={});
  [[nodiscard]] static std::optional<MaterializedBaselineV1> recover(
      const std::filesystem::path& path,
      const execution_flow::MaterializedCutV1& expected_cut,
      const execution_flow::RetiredLineageProofV1& proof,
      const execution_flow::HistoricalFactArchiveV1& archive,
      const RetirementReadinessInputsV1& current);
  [[nodiscard]] const execution_flow::HistoricalBaselineReferenceV1&
  reference() const noexcept { return format_.reference(); }
};

} // namespace gtrader::source_retirement
