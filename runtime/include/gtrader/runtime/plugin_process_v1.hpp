#pragma once

#include <gtrader/runtime/plugin_abi_v1.hpp>

#include <chrono>
#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>
#include <sys/types.h>

namespace gtrader::runtime {

// Preview worker-only helper driver. The helper and module are trusted local
// files; digest approval and rollout authority are not provided here.
class PluginProcessV1 {
  pid_t pending_child_{};
public:
  PluginProcessV1()=default;
  ~PluginProcessV1() noexcept;
  PluginProcessV1(const PluginProcessV1&)=delete;
  PluginProcessV1& operator=(const PluginProcessV1&)=delete;

  [[nodiscard]] std::optional<std::vector<std::uint8_t>> run(
      const char* helper_path,const char* module_path,
      PluginCapabilityV1 capability,
      const std::array<std::uint8_t,32>& expected_digest,
      std::span<const std::uint8_t> input,
      std::uint32_t output_capacity,std::chrono::milliseconds timeout) noexcept;

  // Preflight helper digest check for offline callers. A mismatch or missing
  // digest backend rejects before spawn. The path may still change between
  // the check and posix_spawn, so this is not an authoritative approval gate.
  [[nodiscard]] std::optional<std::vector<std::uint8_t>> run_pinned(
      const char* helper_path,const char* module_path,
      PluginCapabilityV1 capability,
      const std::array<std::uint8_t,32>& expected_helper_digest,
      const std::array<std::uint8_t,32>& expected_module_digest,
      std::span<const std::uint8_t> input,
      std::uint32_t output_capacity,std::chrono::milliseconds timeout) noexcept;
};

} // namespace gtrader::runtime
