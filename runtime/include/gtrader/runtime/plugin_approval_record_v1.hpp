#pragma once

#include <gtrader/runtime/plugin_rollout_manifest_v1.hpp>

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace gtrader::runtime {

// GPA2 is separate from the historical Strategy GPA1/GPR1 formats. The prior
// digest binds the preceding approval file; chain validation is a separate
// step before any stage may be activated.
struct PluginApprovalRecordV1 {
  PluginRolloutManifestV1 manifest{};
  std::array<std::uint8_t,32> prior_approval_digest{};
  bool operator==(const PluginApprovalRecordV1&) const = default;
};

inline constexpr std::size_t kPluginApprovalRecordSizeV1=268;
[[nodiscard]] std::vector<std::uint8_t> encode_plugin_approval_record_v1(
    const PluginApprovalRecordV1& record);
[[nodiscard]] std::optional<PluginApprovalRecordV1>
decode_plugin_approval_record_v1(std::span<const std::uint8_t> bytes) noexcept;

} // namespace gtrader::runtime
