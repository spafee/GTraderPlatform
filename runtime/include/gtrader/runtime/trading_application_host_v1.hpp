#pragma once

#include <gtrader/runtime/in_memory_partition_scheduler_v1.hpp>

#include <optional>

namespace gtrader::runtime {

enum class TradingApplicationStateV1 : std::uint8_t {
  Configuring,Running,Quiescing,
  // Drained means all partition loops are terminal. Faults still affect
  // finish's status and remain visible to their application callbacks.
  Drained,Stopped,Failed
};

enum class TradingApplicationStatusV1 : std::uint8_t {
  Ok,WrongThread,Busy,WrongState,InvalidConfig,InvalidPartition,Duplicate,
  Full,StartFailed,Pending,PartitionFaulted,Cancelled
};

enum class TradingApplicationExitV1 : std::uint8_t {
  StartupRollback,Drained,Faulted
};

struct TradingApplicationLifecycleV1 {
  void* context{};
  // Start and recover workers, then bind the loop owner. Publish producer
  // access only after the host has started successfully.
  bool (*prepare)(void*) noexcept{};
  // Certify that the producer is detached and any complete application
  // submit sequence has returned, including after an owner fault.
  bool (*producer_quiesced)(void*) noexcept{};
  // Release every resource acquired by prepare, even after partial failure.
  void (*cleanup)(void*,TradingApplicationExitV1) noexcept{};
};

struct TradingApplicationPollV1 {
  TradingApplicationStatusV1 status{TradingApplicationStatusV1::InvalidConfig};
  std::size_t visited{};
};

// One construction thread owns the lifecycle and poll. Keep the event loops
// and callback contexts alive through host destruction. Startup and finish
// can wait on application workers. Call finish before destroying a live host.
class TradingApplicationHostV1 {
  friend class TradingApplicationHostGroupV1;
  struct Partition {
    InMemoryPartitionEventLoopV1* loop{};
    TradingApplicationLifecycleV1 lifecycle{};
  };
  static constexpr std::size_t kCapacity=16;
  const std::thread::id owner_{std::this_thread::get_id()};
  const std::size_t visit_budget_;
  std::array<Partition,kCapacity> partitions_{};
  std::size_t size_{};
  std::optional<InMemoryPartitionSchedulerV1> scheduler_;
  TradingApplicationStateV1 state_{TradingApplicationStateV1::Configuring};
  bool busy_{},startup_held_{};

  [[nodiscard]] TradingApplicationStatusV1 operation_status() const noexcept;
  [[nodiscard]] TradingApplicationStatusV1 startup_status() const noexcept;
  [[nodiscard]] bool all_terminal() const noexcept;
  void abort_unreleased_start() noexcept;
  void rollback(std::size_t attempted) noexcept;

public:
  explicit TradingApplicationHostV1(std::size_t visit_budget) noexcept
      :visit_budget_(visit_budget) {}
  ~TradingApplicationHostV1();
  TradingApplicationHostV1(const TradingApplicationHostV1&)=delete;
  TradingApplicationHostV1& operator=(const TradingApplicationHostV1&)=delete;

  [[nodiscard]] TradingApplicationStatusV1 add(InMemoryPartitionEventLoopV1& loop,
      TradingApplicationLifecycleV1 lifecycle) noexcept;
  [[nodiscard]] TradingApplicationStatusV1 start() noexcept;
  [[nodiscard]] std::optional<TradingApplicationStateV1> state() const noexcept;
  // Supply at least one sample slot. A faulted visit preserves the scheduler
  // cursor and permits other partitions to advance.
  [[nodiscard]] TradingApplicationPollV1 run(
      std::span<PartitionVisitV1> samples) noexcept;
  [[nodiscard]] TradingApplicationStatusV1 request_stop() noexcept;
  // While Quiescing, keep polling and consuming results. While Drained, wait
  // for the producer-quiescence confirmation and then retry finish.
  [[nodiscard]] TradingApplicationStatusV1 finish() noexcept;
};

} // namespace gtrader::runtime
