#pragma once

#include <gtrader/runtime/in_memory_partition_executor_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <thread>

namespace gtrader::runtime {

struct PartitionKeyV1 {
  std::uint64_t tenant{};
  std::uint64_t partition{};
  constexpr bool operator==(const PartitionKeyV1&) const noexcept = default;
};

enum class CompletionPollStatusV1 : std::uint8_t {
  Empty,Consumed,RetryLater,Fatal
};

struct CompletionPortV1 {
  void* context{};
  CompletionPollStatusV1 (*poll)(void*) noexcept{};
  // Called only after submissions have closed, commands are drained and all
  // polls report Empty. True certifies that no work or result remains in this
  // port and no future completion can arrive from already dispatched work.
  bool (*drained)(void*) noexcept{};
};

enum class EventLoopTickStatusV1 : std::uint8_t {
  Progress,Idle,Backpressure,Faulted,WrongThread,InvalidConfig,Stopped,
  Scheduled,Busy
};

enum class EventLoopStateV1 : std::uint8_t {
  NotStarted,Running,Quiescing,Draining,Stopped,Faulted
};

struct EventLoopTickResultV1 {
  EventLoopTickStatusV1 status{EventLoopTickStatusV1::InvalidConfig};
  PartitionDrainStatusV1 command{PartitionDrainStatusV1::Empty};
  std::size_t completions{};
};

// One partition owner. Each tick polls every fixed completion port at most
// once, then attempts exactly one ordinary command. No callback may block.
class InMemoryPartitionEventLoopV1 {
  friend class InMemoryPartitionSchedulerV1;
  friend class TradingApplicationHostV1;
  static constexpr std::size_t kMaxPorts=8;
  InMemoryPartitionExecutorV1& executor_;
  PartitionTransitionV2 command_{};
  std::array<CompletionPortV1,kMaxPorts> ports_{};
  std::size_t port_count_{},next_first_{};
  std::thread::id owner_{};
  bool valid_{};
  bool scheduled_{},ticking_{};
  EventLoopStateV1 state_{EventLoopStateV1::NotStarted};
  [[nodiscard]] bool host_registration_ready(bool prepared) const noexcept;
  void abandon_host_start() noexcept;
  [[nodiscard]] bool ports_drained() const noexcept;
  [[nodiscard]] bool request_stop_owned() noexcept;
  [[nodiscard]] EventLoopTickResultV1 tick_owned() noexcept;
  [[nodiscard]] EventLoopTickResultV1 tick_impl() noexcept;
public:
  InMemoryPartitionEventLoopV1(InMemoryPartitionExecutorV1& executor,
      PartitionTransitionV2 command,
      std::span<const CompletionPortV1> ports) noexcept;
  InMemoryPartitionEventLoopV1(const InMemoryPartitionEventLoopV1&)=delete;
  InMemoryPartitionEventLoopV1& operator=(const InMemoryPartitionEventLoopV1&)=delete;
  [[nodiscard]] PartitionKeyV1 partition_key() const noexcept {
    return {executor_.tenant_,executor_.partition_};
  }
  [[nodiscard]] bool bind_owner() noexcept;
  // After binding, lifecycle observation and stop requests belong to the owner.
  [[nodiscard]] EventLoopStateV1 state() const noexcept;
  // Graceful stop requires a drain predicate on every completion port.
  [[nodiscard]] bool request_stop() noexcept;
  [[nodiscard]] bool healthy() const noexcept;
  [[nodiscard]] EventLoopTickResultV1 tick() noexcept;
};

} // namespace gtrader::runtime
