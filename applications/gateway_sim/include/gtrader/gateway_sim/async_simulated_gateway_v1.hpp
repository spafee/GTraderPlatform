#pragma once

#include <gtrader/ems/gateway_claim_queue_v1.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <thread>
#include <vector>

namespace gtrader::gateway_sim {

enum class AsyncGatewayStartStatusV1 : std::uint8_t {
  Ready,InvalidConfig,AlreadyStarted,Stopped,ThreadError
};
enum class AsyncGatewayResponseStatusV1 : std::uint8_t {
  HandoffObserved
};
struct AsyncGatewayResponseV1 {
  AsyncGatewayResponseStatusV1 status{
      AsyncGatewayResponseStatusV1::HandoffObserved};
  ems::RoutePlanV1 plan{};
};

// Optional offline fixture hook around the Gateway thread's claim take.
struct AsyncGatewayTraceHookV1 {
  void (*before)(void*) noexcept{};
  void (*after)(void*,bool) noexcept{};
  void* context{};
};

// Offline handoff observer. A response means only that the simulated
// Gateway consumed a durably published claim; it is not a venue ACK.
class AsyncSimulatedGatewayV1 {
  ems::GatewayClaimQueueV1& claims_;
  std::vector<AsyncGatewayResponseV1> responses_;
  alignas(64) std::atomic<std::uint64_t> response_head_{};
  alignas(64) std::atomic<std::uint64_t> response_tail_{};
  std::atomic<bool> stop_requested_{},startup_done_{},ready_{};
  std::atomic<bool>* pause_before_pop_{};
  std::atomic<bool>* pause_before_bind_{};
  std::atomic<bool>* entered_before_bind_{};
  std::uint64_t venue_session_id_{};
  AsyncGatewayTraceHookV1 trace_hook_{};
  std::thread worker_;
  std::thread::id response_owner_{};
  bool response_owner_bound_{},ever_started_{},valid_{};
  void run() noexcept;
public:
  AsyncSimulatedGatewayV1(ems::GatewayClaimQueueV1& claims,
                          std::size_t response_capacity,
                          std::atomic<bool>* pause_before_pop=nullptr,
                          std::atomic<bool>* pause_before_bind=nullptr,
                          std::atomic<bool>* entered_before_bind=nullptr,
                          std::uint64_t venue_session_id=0,
                          AsyncGatewayTraceHookV1 trace_hook={});
  ~AsyncSimulatedGatewayV1();
  AsyncSimulatedGatewayV1(const AsyncSimulatedGatewayV1&)=delete;
  AsyncSimulatedGatewayV1& operator=(const AsyncSimulatedGatewayV1&)=delete;
  [[nodiscard]] AsyncGatewayStartStatusV1 start() noexcept;
  [[nodiscard]] bool bind_response_owner() noexcept;
  [[nodiscard]] bool response_owner_ready() const noexcept {
    return ready_.load(std::memory_order_acquire) &&
        response_owner_bound_ && response_owner_==std::this_thread::get_id();
  }
  [[nodiscard]] const ems::GatewayClaimQueueV1& claim_queue() const noexcept {
    return claims_;
  }
  [[nodiscard]] bool stopping() const noexcept {
    return stop_requested_.load(std::memory_order_acquire);
  }
  [[nodiscard]] std::optional<AsyncGatewayResponseV1> try_poll() noexcept;
  void stop() noexcept;
};

} // namespace gtrader::gateway_sim
