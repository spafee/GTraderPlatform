#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string_view>

namespace gtrader::runtime {

struct SimulatedLeaseAnchorV1 {
  std::uint64_t device{},inode{};
  bool operator==(const SimulatedLeaseAnchorV1&) const=default;
};

// Single-threaded cold control for cooperating processes on one local host.
// Provision once and retain the returned identity independently. Binding
// includes the complete scope and a unique external instance identifier.
class SimulatedReceiverLeaseV1 {
  int descriptor_{-1};
public:
  SimulatedReceiverLeaseV1()=default;
  ~SimulatedReceiverLeaseV1();
  SimulatedReceiverLeaseV1(const SimulatedReceiverLeaseV1&)=delete;
  SimulatedReceiverLeaseV1& operator=(const SimulatedReceiverLeaseV1&)=delete;
  [[nodiscard]] static std::optional<SimulatedLeaseAnchorV1> provision(
      const std::filesystem::path& path,std::string_view binding) noexcept;
  // Success holds the journal lock and consumes expected_term+1. A failed
  // sync can also consume a term, but never gives the caller authority.
  [[nodiscard]] bool acquire(const std::filesystem::path& path,SimulatedLeaseAnchorV1 anchor,
      std::string_view binding,std::uint64_t expected_term,std::uint64_t owner,
      std::uint64_t last_quote,std::function<int(int)> sync_hook={}) noexcept;
  // Stop and drain the bound receiver first. A forked child may close its
  // copy but must never use an inherited receiver or grant.
  void release() noexcept;
};

} // namespace gtrader::runtime
