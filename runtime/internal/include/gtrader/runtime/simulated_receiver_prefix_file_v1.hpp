#pragma once

#include <gtrader/runtime/simulated_epoch_fence_v1.hpp>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace gtrader::runtime {

struct SimulatedReceiverPrefixV1 {
  SimulatedFenceScopeV1 scope;
  std::uint64_t term{};
  // Exact effect append order, not operation-ID order.
  std::vector<std::pair<std::uint64_t,std::string>> effects;
  bool operator==(const SimulatedReceiverPrefixV1&) const = default;
};

// Local, immutable offline candidate evidence. It is not a remote quorum or
// proof that a separate external-effect sink has applied these operations.
class SimulatedReceiverPrefixFileV1 {
public:
  [[nodiscard]] static bool publish(const std::filesystem::path& path,
      const SimulatedReceiverPrefixV1& prefix);
  [[nodiscard]] static std::optional<SimulatedReceiverPrefixV1> read(
      const std::filesystem::path& path);
};

} // namespace gtrader::runtime
