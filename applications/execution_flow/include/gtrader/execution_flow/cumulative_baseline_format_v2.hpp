#pragma once

#include <gtrader/execution_flow/materialized_baseline_format_v1.hpp>

#include <filesystem>
#include <functional>
#include <optional>
#include <vector>

namespace gtrader::execution_flow {

struct HistoricalBaselineReferenceV2 {
  MaterializedBoundFileV1 archive,baseline,cumulative;
  std::uint16_t archive_version{2};
  std::uint16_t baseline_version{1};
  std::uint16_t cumulative_version{2};
};

// Compact cumulative role endorsement. Its verified result permits offline
// callers to omit the named retired Ingress WALs; no live send is authorized.
class CumulativeBaselineFormatV2 {
  HistoricalBaselineReferenceV2 reference_;
  std::vector<RetiredRoleFrameV1> retired_;
public:
  [[nodiscard]] static std::optional<CumulativeBaselineFormatV2>
  publish_extend(const std::filesystem::path& path,
      const HistoricalBaselineReferenceV1& predecessor,
      const HistoricalBaselineReferenceV1& latest,
      const DurableIngressSourceRegistry& registry,
      const DurableSourceManifestV1& manifest,
      const std::vector<const execution::ExecutionIngressJournal*>& sources,
      std::function<int(int)> before_sync={},
      std::function<bool()> post_seal_check={});
  [[nodiscard]] static std::optional<CumulativeBaselineFormatV2>
  publish_extend(const std::filesystem::path& path,
      const HistoricalBaselineReferenceV2& predecessor,
      const HistoricalBaselineReferenceV1& latest,
      const DurableIngressSourceRegistry& registry,
      const DurableSourceManifestV1& manifest,
      const std::vector<const execution::ExecutionIngressJournal*>& sources,
      std::function<int(int)> before_sync={},
      std::function<bool()> post_seal_check={});
  [[nodiscard]] static std::optional<CumulativeBaselineFormatV2>
  publish_refresh(const std::filesystem::path& path,
      const HistoricalBaselineReferenceV2& predecessor,
      const HistoricalBaselineReferenceV1& latest,
      const DurableIngressSourceRegistry& registry,
      const DurableSourceManifestV1& manifest,
      const std::vector<const execution::ExecutionIngressJournal*>& sources,
      std::function<int(int)> before_sync={},
      std::function<bool()> post_seal_check={});
  [[nodiscard]] static std::optional<CumulativeBaselineFormatV2>
  recover(const HistoricalBaselineReferenceV2& reference,
      const DurableIngressSourceRegistry& registry,
      const DurableSourceManifestV1& manifest,
      const std::vector<const execution::ExecutionIngressJournal*>&
          active_sources);
  [[nodiscard]] const HistoricalBaselineReferenceV2& reference()
      const noexcept { return reference_; }
  [[nodiscard]] const std::vector<RetiredRoleFrameV1>& retired_sources()
      const noexcept { return retired_; }
};

} // namespace gtrader::execution_flow
