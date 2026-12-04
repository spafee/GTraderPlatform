#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>

namespace gtrader::strategy_sim {

struct CommonPluginRollbackFenceRecordV1 {
  std::array<std::uint8_t,32> prior_approval_digest{};
  std::array<std::uint8_t,32> rollback_approval_digest{};
  std::uint64_t gqp_device{},gqp_inode{},gqp_bytes{};
  std::array<std::uint8_t,32> prefix_sha256{};
  bool operator==(const CommonPluginRollbackFenceRecordV1&) const = default;
};

// The operator publishes this after the GQP2 writer has quiesced. The route
// must also verify the current GPA2 chain and exact QD1/GQP2 candidate pair.
class CommonPluginRollbackFenceV1 {
public:
  [[nodiscard]] static bool publish(const std::filesystem::path& fence_path,
      const std::filesystem::path& gqp_path,
      const std::array<std::uint8_t,32>& prior_approval_digest,
      const std::array<std::uint8_t,32>& rollback_approval_digest);
  [[nodiscard]] static std::optional<CommonPluginRollbackFenceRecordV1> verify(
      const std::filesystem::path& fence_path,
      const std::filesystem::path& gqp_path,
      const std::array<std::uint8_t,32>& prior_approval_digest,
      const std::array<std::uint8_t,32>& rollback_approval_digest,
      std::size_t candidate_prefix_bytes);
};

} // namespace gtrader::strategy_sim
