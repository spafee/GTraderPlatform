#pragma once

#include <gtrader/execution_flow/source_registry.hpp>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <utility>
#include <vector>

namespace gtrader::execution_flow {

// Immutable offline generation. Later add/retire transitions need a new
// protocol; this generation cannot be silently extended.
class DurableSourceManifestV1 {
  std::filesystem::path path_;
  std::uint64_t device_{};
  std::uint64_t inode_{};
  std::uint64_t generation_{};
  std::vector<execution::IngressStreamV1> required_;
  std::vector<std::pair<std::uint64_t,std::uint64_t>> file_identities_;
  bool healthy_{};

public:
  [[nodiscard]] static std::optional<DurableSourceManifestV1> publish(
      const std::filesystem::path& path, std::uint64_t generation,
      const DurableIngressSourceRegistry& registry,
      const std::vector<execution::IngressStreamV1>& required);
  [[nodiscard]] static std::optional<DurableSourceManifestV1> recover(
      const std::filesystem::path& path);
  [[nodiscard]] bool healthy() const noexcept { return healthy_; }
  [[nodiscard]] std::uint64_t generation() const noexcept {
    return generation_;
  }
  [[nodiscard]] std::pair<std::uint64_t,std::uint64_t> file_identity()
      const noexcept { return {device_,inode_}; }
  [[nodiscard]] const std::vector<execution::IngressStreamV1>& required()
      const noexcept { return required_; }
  [[nodiscard]] bool matches(const DurableIngressSourceRegistry& registry)
      const;
};

} // namespace gtrader::execution_flow
