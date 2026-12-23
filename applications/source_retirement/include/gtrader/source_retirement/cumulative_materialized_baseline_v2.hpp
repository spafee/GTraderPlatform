#pragma once

#include <gtrader/source_retirement/materialized_baseline_v1.hpp>
#include <gtrader/execution_flow/cumulative_baseline_format_v2.hpp>

#include <filesystem>
#include <functional>
#include <optional>

namespace gtrader::source_retirement {

struct CumulativePublicationPathsV2 {
  std::filesystem::path archive,baseline,cumulative;
  // Required by Refresh when the current manifest differs from the supplied
  // GTM5 anchor's manifest. The coordinator publishes a fresh anchor here.
  std::filesystem::path anchor;
};
enum class BaselineRefreshAdmissionV2 { Unavailable, TradingActive, Admitted };
struct CumulativePublicationHooksV2 {
  std::function<int(int)> archive_before_sync;
  std::function<int(int)> baseline_before_sync;
  std::function<int(int)> cumulative_before_sync;
  // Refresh only. Admitted does not imply successful publication.
  BaselineRefreshAdmissionV2* refresh_admission{};
};

// Coordinates an origin-derived GHA1/GHB1 pair and its GHB2 endorsement
// under one local publication fence. Every output path must be new.
class CumulativeMaterializedBaselineV2 {
  execution_flow::CumulativeBaselineFormatV2 cumulative_;
  execution_flow::HistoricalBaselineReferenceV1 latest_;
public:
  [[nodiscard]] static std::optional<CumulativeMaterializedBaselineV2>
  publish_extend(const CumulativePublicationPathsV2& paths,
      const execution_flow::HistoricalBaselineReferenceV1& predecessor,
      const DurableSuccessorManifestV1& retired,
      const DurableCurrentLineageAnchorV1& anchor,
      const DurableRetirementTransitionV1& transition,
      const RetirementHistoryInputsV1& history,
      const RetirementReadinessInputsV1& current,
      CumulativePublicationHooksV2 hooks={});
  [[nodiscard]] static std::optional<CumulativeMaterializedBaselineV2>
  publish_extend(const CumulativePublicationPathsV2& paths,
      const execution_flow::HistoricalBaselineReferenceV2& predecessor,
      const DurableSuccessorManifestV1& retired,
      const DurableCurrentLineageAnchorV1& anchor,
      const DurableRetirementTransitionV1& transition,
      const RetirementHistoryInputsV1& history,
      const RetirementReadinessInputsV1& current,
      CumulativePublicationHooksV2 hooks={});
  [[nodiscard]] static std::optional<CumulativeMaterializedBaselineV2>
  publish_refresh(const CumulativePublicationPathsV2& paths,
      const execution_flow::HistoricalBaselineReferenceV2& predecessor,
      const DurableSuccessorManifestV1& retired,
      const DurableCurrentLineageAnchorV1& anchor,
      const DurableRetirementTransitionV1& transition,
      const RetirementHistoryInputsV1& history,
      const RetirementReadinessInputsV1& current,
      CumulativePublicationHooksV2 hooks={});
  [[nodiscard]] const execution_flow::HistoricalBaselineReferenceV2&
  reference() const noexcept { return cumulative_.reference(); }
  [[nodiscard]] const execution_flow::HistoricalBaselineReferenceV1&
  latest_reference() const noexcept { return latest_; }
  [[nodiscard]] const std::vector<execution_flow::RetiredRoleFrameV1>&
  retired_sources() const noexcept { return cumulative_.retired_sources(); }
};

} // namespace gtrader::source_retirement
