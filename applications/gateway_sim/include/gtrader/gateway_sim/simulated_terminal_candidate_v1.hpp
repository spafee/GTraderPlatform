#pragma once

#include <gtrader/execution_flow/source_registry.hpp>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <utility>

namespace gtrader::gateway_sim {

// A durable local caught-up candidate at one raw sequence. Later appends
// invalidate it. This is not producer finality and cannot authorize source
// retirement, even in a simulation, without a separate durable close record.
class SimulatedTerminalCandidateV1 {
  std::filesystem::path path_;
  execution::IngressStreamV1 stream_{};
  std::uint64_t wal_device_{},wal_inode_{},terminal_sequence_{};
  std::uint64_t file_device_{},file_inode_{};
  std::uint32_t checksum_{};

public:
  [[nodiscard]] static std::optional<SimulatedTerminalCandidateV1> publish(
      const std::filesystem::path& path,
      const execution::ExecutionIngressJournal& source,
      const execution_flow::DurableIngressSourceRegistry& registry,
      std::uint64_t terminal_sequence,
      std::function<int(int)> sync={});
  [[nodiscard]] static std::optional<SimulatedTerminalCandidateV1> recover(
      const std::filesystem::path& path);
  [[nodiscard]] bool matches(
      const execution::ExecutionIngressJournal& source,
      const execution_flow::DurableIngressSourceRegistry& registry) const;
  [[nodiscard]] std::uint64_t terminal_sequence() const noexcept {
    return terminal_sequence_;
  }
  [[nodiscard]] const execution::IngressStreamV1& stream() const noexcept {
    return stream_;
  }
  [[nodiscard]] const std::filesystem::path& path() const noexcept {
    return path_;
  }
  [[nodiscard]] std::pair<std::uint64_t,std::uint64_t> wal_identity()
      const noexcept { return {wal_device_,wal_inode_}; }
  [[nodiscard]] std::pair<std::uint64_t,std::uint64_t> file_identity()
      const noexcept { return {file_device_,file_inode_}; }
};

} // namespace gtrader::gateway_sim
