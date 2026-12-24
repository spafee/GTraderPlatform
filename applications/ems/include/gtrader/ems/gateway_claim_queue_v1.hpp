#pragma once

#include <gtrader/ems/route_planner_v1.hpp>
#include <gtrader/runtime/bounded_spsc_queue_v1.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <thread>

namespace gtrader::gateway_sim { class AsyncSimulatedGatewayV1; }

namespace gtrader::ems {

enum class GatewayReserveStatusV1 : std::uint8_t {
  Reserved,Backpressure,AlreadyReserved,WrongThread,InvalidPlan,
  SequenceExhausted,ConsumerUnavailable,
  InvalidConfig
};

// Offline queue fixture. No durable route producer has publication authority.
class GatewayClaimQueueV1 {
  friend class gateway_sim::AsyncSimulatedGatewayV1;
  runtime::BoundedSpscQueueV1<RoutePlanV1> queue_;
  // Bit 0 closes admission; bit 1 counts the one in-flight reservation.
  std::atomic<std::uint32_t> consumer_state_{};
  std::atomic<bool> consumer_active_{};
  std::thread::id producer_{},consumer_{};
  std::uint64_t consumer_session_id_{};
  bool producer_bound_{},consumer_bound_{},reserved_{},valid_{};
  [[nodiscard]] GatewayReserveStatusV1 try_reserve(
      const RoutePlanV1& plan) noexcept;
  [[nodiscard]] bool active_session_matches(
      std::uint64_t expected) const noexcept {
    return expected &&
        consumer_active_.load(std::memory_order_acquire) &&
        consumer_session_id_==expected;
  }
  [[nodiscard]] bool activate_consumer() noexcept;
  void publish_reserved() noexcept;
  void cancel_reserved() noexcept;
public:
  explicit GatewayClaimQueueV1(std::size_t capacity);
  GatewayClaimQueueV1(const GatewayClaimQueueV1&)=delete;
  GatewayClaimQueueV1& operator=(const GatewayClaimQueueV1&)=delete;
  [[nodiscard]] bool bind_producer() noexcept;
  [[nodiscard]] bool bind_consumer(
      std::uint64_t venue_session_id=0) noexcept;
  // Control-plane stop closes admission and waits for the current producer
  // reservation to publish or cancel. The consumer must then drain pending.
  void close_for_consumer() noexcept;
  [[nodiscard]] bool admission_closed() const noexcept {
    return (consumer_state_.load(std::memory_order_acquire)&1U)!=0;
  }
  [[nodiscard]] std::optional<RoutePlanV1> try_pop() noexcept;
  [[nodiscard]] std::size_t pending() const noexcept;
};

} // namespace gtrader::ems
