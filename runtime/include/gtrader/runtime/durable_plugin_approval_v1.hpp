#pragma once

#include <gtrader/runtime/plugin_approval_record_v1.hpp>

#include <array>
#include <filesystem>
#include <optional>
#include <span>

namespace gtrader::runtime {

struct PluginApprovalTipV1 {
  PluginRolloutManifestV1 manifest{};
  std::array<std::uint8_t,32> approval_digest{};
  bool operator==(const PluginApprovalTipV1&) const = default;
};

// Paths are supplied in generation order at controlled restart. This store
// does not activate a stage or grant domain authority by itself.
class DurablePluginApprovalV1 {
public:
  [[nodiscard]] static bool publish(
      const std::filesystem::path& new_path,
      const PluginApprovalRecordV1& record,
      std::span<const std::filesystem::path> prior_paths);
  [[nodiscard]] static std::optional<PluginApprovalTipV1> recover(
      std::span<const std::filesystem::path> ordered_paths,
      const std::array<std::uint8_t,32>& expected_scope,
      PluginCapabilityV1 expected_capability);
};

} // namespace gtrader::runtime
