#pragma once

#include <gtrader/ems/route_planner_v1.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <thread>
#include <vector>

namespace gtrader::gateway_sim { class AsyncSimulatedGatewayV1; }
namespace gtrader::execution_projection { class Grc2RouteOutboxV1; }

namespace gtrader::ems {
class DurableGrc1RouteOutboxV1;

enum class GatewayReserveStatusV1 : std::uint8_t {
  Reserved,Backpressure,AlreadyReserved,WrongThread,InvalidPlan,
  SequenceExhausted,ConsumerUnavailable,
  InvalidConfig
};

// One Outbox producer, one simulated Gateway consumer. A reserved slot is
// invisible to the consumer until the Outbox has durably written Unknown.
class GatewayClaimQueueV1 {
  friend class DurableGrc1RouteOutboxV1;
  friend class execution_projection::Grc2RouteOutboxV1;
  friend class gateway_sim::AsyncSimulatedGatewayV1;
  std::vector<RoutePlanV1> slots_;
  alignas(64) std::atomic<std::uint64_t> head_{};
  alignas(64) std::atomic<std::uint64_t> tail_{};
  // Bit 0 closes admission; bit 1 counts the one in-flight reservation.
  std::atomic<std::uint32_t> consumer_state_{};
  std::atomic<bool> consumer_active_{};
  std::thread::id producer_{},consumer_{};
  std::uint64_t consumer_session_id_{};
  bool producer_bound_{},consumer_bound_{},reserved_{},valid_{};
  std::uint64_t reserved_tail_{};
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
  // Control-plane stop closes admission and waits for the current Outbox
  // reservation to publish or cancel. The consumer must then drain pending.
  void close_for_consumer() noexcept;
  [[nodiscard]] bool admission_closed() const noexcept {
    return (consumer_state_.load(std::memory_order_acquire)&1U)!=0;
  }
  [[nodiscard]] std::optional<RoutePlanV1> try_pop() noexcept;
  [[nodiscard]] std::size_t pending() const noexcept;
};

} // namespace gtrader::ems
