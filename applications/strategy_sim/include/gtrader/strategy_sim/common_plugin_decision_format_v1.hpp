#pragma once

#include <gtrader/contracts/execution_v1.hpp>
#include <gtrader/runtime/durable_plugin_approval_v1.hpp>

#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <vector>

namespace gtrader::strategy_sim {

// GQP2 has a separate wire identity from the historical GQP1 journal.
// Decoding a frame does not establish durable QD1 or approval authority.
struct CommonPluginDecisionHeaderV1 {
  std::filesystem::path qd_path;
  std::uint64_t qd_device{},qd_inode{};
  std::array<std::uint8_t,276> qd_header{};
  std::array<std::uint8_t,32> scope_digest{},configuration_digest{};
  std::array<std::uint8_t,32> prior_approval_digest{};
  gtrader::runtime::PluginApprovalTipV1 selected;
  bool operator==(const CommonPluginDecisionHeaderV1&) const = default;
};

struct CommonPluginDecisionOutcomeV1 {
  std::uint64_t qd_index{};
  std::uint32_t qd_frame_crc{};
  std::uint64_t quote_sequence{},evaluation_time_ns{};
  bool signal{};
  std::optional<contracts::ExecutionIntentV1> intent;
};

[[nodiscard]] std::vector<std::uint8_t> encode_common_plugin_header_v1(
    const CommonPluginDecisionHeaderV1& header);
[[nodiscard]] std::optional<CommonPluginDecisionHeaderV1>
decode_common_plugin_header_v1(std::span<const std::uint8_t> frame);
[[nodiscard]] std::vector<std::uint8_t> encode_common_plugin_outcome_v1(
    const CommonPluginDecisionOutcomeV1& outcome);
[[nodiscard]] std::optional<CommonPluginDecisionOutcomeV1>
decode_common_plugin_outcome_v1(std::span<const std::uint8_t> frame);

} // namespace gtrader::strategy_sim
