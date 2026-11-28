#pragma once

#include <gtrader/ems/route_planner_v1.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <thread>
#include <vector>

namespace gtrader::ems {
class DurableGrc1RouteOutboxV1;

enum class GatewayReserveStatusV1 : std::uint8_t {
  Reserved,Backpressure,AlreadyReserved,WrongThread,InvalidPlan,
  SequenceExhausted,
  InvalidConfig
};

// One Outbox producer, one simulated Gateway consumer. A reserved slot is
// invisible to the consumer until the Outbox has durably written Unknown.
class GatewayClaimQueueV1 {
  friend class DurableGrc1RouteOutboxV1;
  std::vector<RoutePlanV1> slots_;
  alignas(64) std::atomic<std::uint64_t> head_{};
  alignas(64) std::atomic<std::uint64_t> tail_{};
  std::thread::id producer_{},consumer_{};
  bool producer_bound_{},consumer_bound_{},reserved_{},valid_{};
  std::uint64_t reserved_tail_{};
  [[nodiscard]] GatewayReserveStatusV1 try_reserve(
      const RoutePlanV1& plan) noexcept;
  void publish_reserved() noexcept;
  void cancel_reserved() noexcept;
public:
  explicit GatewayClaimQueueV1(std::size_t capacity);
  GatewayClaimQueueV1(const GatewayClaimQueueV1&)=delete;
  GatewayClaimQueueV1& operator=(const GatewayClaimQueueV1&)=delete;
  [[nodiscard]] bool bind_producer() noexcept;
  [[nodiscard]] bool bind_consumer() noexcept;
  [[nodiscard]] std::optional<RoutePlanV1> try_pop() noexcept;
  [[nodiscard]] std::size_t pending() const noexcept;
};

} // namespace gtrader::ems
