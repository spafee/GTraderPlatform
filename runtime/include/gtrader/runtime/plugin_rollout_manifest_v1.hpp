#pragma once

#include <gtrader/runtime/plugin_abi_v1.hpp>

#include <array>
#include <cstdint>
#include <optional>

namespace gtrader::runtime {

// Domain owners supply a scope digest over their exact source identity. This
// record selects an offline worker candidate; it grants no economic authority.
enum class PluginRolloutStageV1 : std::uint32_t {
  Shadow=1,CanaryVetoOnly=2,PromotionCandidate=3,Rollback=4
};

struct PluginRolloutManifestV1 {
  std::uint64_t generation{},effective_sequence{};
  PluginRolloutStageV1 stage{PluginRolloutStageV1::Shadow};
  PluginCapabilityV1 capability{};
  std::uint32_t abi_version{},input_schema_version{},output_schema_version{};
  std::uint32_t input_bytes{},output_bytes{};
  std::array<std::uint8_t,32> scope_digest{},module_digest{},helper_digest{},
      configuration_digest{};
  std::uint64_t first_sequence{},last_sequence{},every_nth{};
  bool operator==(const PluginRolloutManifestV1&) const = default;
};

[[nodiscard]] bool valid_plugin_rollout_next_v1(
    const PluginRolloutManifestV1& candidate,
    const std::optional<PluginRolloutManifestV1>& previous) noexcept;
[[nodiscard]] bool plugin_rollout_selects_v1(
    const PluginRolloutManifestV1& manifest,
    std::uint64_t source_sequence) noexcept;

} // namespace gtrader::runtime
