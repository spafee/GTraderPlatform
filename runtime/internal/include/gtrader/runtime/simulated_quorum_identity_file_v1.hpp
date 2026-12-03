#pragma once

#include <gtrader/runtime/simulated_quorum_fence_v1.hpp>

#include <filesystem>
#include <optional>

namespace gtrader::runtime {

// Append-only local rollback witness for one simulated quorum actor.
// A missing or corrupt witness must never be silently replaced on recovery.
class SimulatedQuorumIdentityFileV1 {
public:
  [[nodiscard]] static bool append(const std::filesystem::path& path,
                                   const SimulatedQuorumIdentityV1& identity);
  [[nodiscard]] static std::optional<SimulatedQuorumIdentityV1> read(
      const std::filesystem::path& path);
};

} // namespace gtrader::runtime
