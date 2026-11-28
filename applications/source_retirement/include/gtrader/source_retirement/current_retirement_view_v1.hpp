#pragma once

#include <gtrader/source_retirement/successor_manifest_v1.hpp>

namespace gtrader::source_retirement {

// A local current read combining an older immutable retirement cut with a
// later complete additive GTM3 generation. Old history stays in the input.
struct CurrentRetirementReadV1 {
  RetirementCombinedReadV1 combined;
  std::vector<std::uint8_t> current_readiness_evidence;
  // Source roles at the same fenced cut as the returned quantities.
  std::vector<RetirementSourceObservationV1> source_states;
};

class CurrentRetirementViewV1 {
public:
  [[nodiscard]] static RetirementSourceObservationV1 inspect(
      const DurableSuccessorManifestV1& retired,
      const DurableRetirementTransitionV1& transition,
      const RetirementHistoryInputsV1& history,
      const RetirementReadinessInputsV1& current,
      const execution::IngressStreamV1& source);
  [[nodiscard]] static std::optional<CurrentRetirementReadV1> read_combined(
      const DurableSuccessorManifestV1& retired,
      const DurableRetirementTransitionV1& transition,
      const RetirementHistoryInputsV1& history,
      const RetirementReadinessInputsV1& current,
      risk::QuantityRiskScopeV1 scope,
      const std::vector<positions::OpenedCorrectionSourceV2>&
          opened_corrections={});
};

// GTM5 binds the immutable GTM4 file identity to one current GTM3 generation.
// Recovery without expected_self_cut is first discovery only; callers that
// persist its cut can also reject an identical-content GTM5 inode replacement.
class DurableCurrentLineageAnchorV1 {
  std::filesystem::path path_,retired_path_,manifest_path_;
  std::array<std::uint64_t,4> self_{},retired_{},manifest_{};
public:
  [[nodiscard]] static std::optional<DurableCurrentLineageAnchorV1> publish(
      const std::filesystem::path& path,
      const DurableSuccessorManifestV1& retired,
      const DurableRetirementTransitionV1& transition,
      const RetirementHistoryInputsV1& history,
      const RetirementReadinessInputsV1& current,
      std::function<int(int,bool)> before_sync={});
  [[nodiscard]] static std::optional<DurableCurrentLineageAnchorV1> recover(
      const std::filesystem::path& path,
      const DurableRetirementTransitionV1& transition,
      const RetirementHistoryInputsV1& history,
      const RetirementReadinessInputsV1& current,
      std::optional<std::array<std::uint64_t,4>> expected_self_cut={});
  [[nodiscard]] std::optional<CurrentRetirementReadV1> read_combined(
      const DurableRetirementTransitionV1& transition,
      const RetirementHistoryInputsV1& history,
      const RetirementReadinessInputsV1& current,
      risk::QuantityRiskScopeV1 scope,
      const std::vector<positions::OpenedCorrectionSourceV2>&
          opened_corrections={}) const;
  [[nodiscard]] std::array<std::uint64_t,4> bound_cut() const noexcept {
    return self_;
  }
  [[nodiscard]] const std::filesystem::path& path() const noexcept {
    return path_;
  }
  [[nodiscard]] std::array<std::uint64_t,4> retired_cut() const noexcept {
    return retired_;
  }
};

} // namespace gtrader::source_retirement
