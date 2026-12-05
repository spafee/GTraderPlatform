#pragma once

#include <gtrader/runtime/in_memory_partition_event_loop_v1.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <thread>

namespace gtrader::runtime {

enum class PartitionSchedulerStatusV1 : std::uint8_t {
  Ready,InvalidConfig,WrongThread,Busy,Sealed,InvalidLoop,AlreadyAttached,
  Duplicate,Full,UnknownPartition,StopRefused
};

struct PartitionVisitV1 {
  PartitionKeyV1 key{};
  EventLoopTickResultV1 tick{};
};

struct PartitionSchedulerRunV1 {
  PartitionSchedulerStatusV1 status{PartitionSchedulerStatusV1::InvalidConfig};
  std::size_t visited{};
};

// Fixed registry for one owner. Complete loop binding before registration.
// Registered loops must outlive the scheduler, which is destroyed by its
// construction thread. Callbacks may not drive or destroy this scheduler.
class InMemoryPartitionSchedulerV1 {
  static constexpr std::size_t kCapacity=16;
  const std::thread::id owner_{std::this_thread::get_id()};
  const std::size_t visit_budget_;
  std::array<InMemoryPartitionEventLoopV1*,kCapacity> loops_{};
  std::size_t size_{},next_{};
  bool sealed_{},running_{};

  [[nodiscard]] PartitionSchedulerStatusV1 operation_status() const noexcept;

public:
  explicit InMemoryPartitionSchedulerV1(std::size_t visit_budget) noexcept
      :visit_budget_(visit_budget) {}
  ~InMemoryPartitionSchedulerV1();
  InMemoryPartitionSchedulerV1(const InMemoryPartitionSchedulerV1&)=delete;
  InMemoryPartitionSchedulerV1& operator=(const InMemoryPartitionSchedulerV1&)=delete;

  [[nodiscard]] PartitionSchedulerStatusV1 register_loop(
      InMemoryPartitionEventLoopV1& loop) noexcept;
  // The first visited slot seals registration. Slots that cannot progress
  // still count against the budget and advance the round-robin cursor.
  [[nodiscard]] PartitionSchedulerRunV1 run(
      std::span<PartitionVisitV1> samples) noexcept;
  [[nodiscard]] PartitionSchedulerStatusV1 request_stop(
      PartitionKeyV1 key) noexcept;
};

} // namespace gtrader::runtime
