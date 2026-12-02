#pragma once

#include <gtrader/runtime/in_memory_partition_executor_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <thread>

namespace gtrader::runtime {

enum class CompletionPollStatusV1 : std::uint8_t {
  Empty,Consumed,RetryLater,Fatal
};

struct CompletionPortV1 {
  void* context{};
  CompletionPollStatusV1 (*poll)(void*) noexcept{};
};

enum class EventLoopTickStatusV1 : std::uint8_t {
  Progress,Idle,Backpressure,Faulted,WrongThread,InvalidConfig
};

struct EventLoopTickResultV1 {
  EventLoopTickStatusV1 status{EventLoopTickStatusV1::InvalidConfig};
  PartitionDrainStatusV1 command{PartitionDrainStatusV1::Empty};
  std::size_t completions{};
};

// One partition owner. Each tick polls every fixed completion port at most
// once, then attempts exactly one ordinary command. No callback may block.
class InMemoryPartitionEventLoopV1 {
  static constexpr std::size_t kMaxPorts=8;
  InMemoryPartitionExecutorV1& executor_;
  PartitionTransitionV2 command_{};
  std::array<CompletionPortV1,kMaxPorts> ports_{};
  std::size_t port_count_{},next_first_{};
  std::thread::id owner_{};
  bool valid_{},bound_{},faulted_{};
public:
  InMemoryPartitionEventLoopV1(InMemoryPartitionExecutorV1& executor,
      PartitionTransitionV2 command,
      std::span<const CompletionPortV1> ports) noexcept;
  [[nodiscard]] bool bind_owner() noexcept;
  [[nodiscard]] bool healthy() const noexcept;
  [[nodiscard]] EventLoopTickResultV1 tick() noexcept;
};

} // namespace gtrader::runtime
