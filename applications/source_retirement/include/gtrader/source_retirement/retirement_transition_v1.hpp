#pragma once

#include <gtrader/source_retirement/retirement_readiness_v1.hpp>

#include <cstdint>
#include <array>
#include <filesystem>
#include <functional>
#include <optional>
#include <utility>
#include <vector>

namespace gtrader::source_retirement {

// Immutable local transition evidence. V1 recovery requires an exact current
// readiness cut. Historical-prefix validation and active/retired manifests are
// separate steps; this object alone cannot authorize omitting a source.
class DurableRetirementTransitionV1 {
  std::filesystem::path path_;
  std::uint64_t device_{},inode_{},size_{};
  std::uint32_t checksum_{};
  std::vector<std::uint8_t> evidence_;

public:
  [[nodiscard]] static std::optional<DurableRetirementTransitionV1> publish(
      const std::filesystem::path& path,
      const RetirementReadinessV1& readiness,
      const RetirementReadinessInputsV1& inputs,
      std::function<int(int)> before_sync={});
  // Supply the previously bound full file cut from a successor manifest when
  // one exists. Without it, recovery is for an uncertain first publication only.
  [[nodiscard]] static std::optional<DurableRetirementTransitionV1> recover(
      const std::filesystem::path& path,
      const RetirementReadinessInputsV1& inputs,
      std::optional<std::array<std::uint64_t,4>> expected={},
      std::function<int(int)> before_sync={});
  // Reopen the exact immutable frame after later source/consumer appends.
  // This only validates the frame; callers must validate its historical
  // evidence and a current complete consumer cut separately.
  [[nodiscard]] static std::optional<DurableRetirementTransitionV1>
  recover_bound(const std::filesystem::path& path,
                const std::array<std::uint64_t,4>& expected);
  [[nodiscard]] bool matches_exact(
      const RetirementReadinessInputsV1& inputs) const;
  [[nodiscard]] std::pair<std::uint64_t,std::uint64_t> file_identity()
      const noexcept { return {device_,inode_}; }
  [[nodiscard]] std::array<std::uint64_t,4> bound_cut() const noexcept {
    return {device_,inode_,size_,checksum_};
  }
  [[nodiscard]] const std::vector<std::uint8_t>& evidence() const noexcept {
    return evidence_;
  }
  [[nodiscard]] const std::filesystem::path& path() const noexcept {
    return path_;
  }
};

} // namespace gtrader::source_retirement
