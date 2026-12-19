#include <gtrader/gateway_sim/async_simulated_gateway_v1.hpp>

#include <chrono>
#include <limits>

namespace gtrader::gateway_sim {

AsyncSimulatedGatewayV1::AsyncSimulatedGatewayV1(
    ems::GatewayClaimQueueV1& claims,std::size_t response_capacity,
    std::atomic<bool>* pause_before_pop,
    std::atomic<bool>* pause_before_bind,
    std::atomic<bool>* entered_before_bind,
    std::uint64_t venue_session_id,AsyncGatewayTraceHookV1 trace_hook)
    :claims_(claims),pause_before_pop_(pause_before_pop),
     pause_before_bind_(pause_before_bind),
     entered_before_bind_(entered_before_bind),
     venue_session_id_(venue_session_id),trace_hook_(trace_hook) {
  if (!response_capacity ||
      response_capacity>std::numeric_limits<std::uint64_t>::max()/2)
    return;
  responses_.resize(response_capacity);
  valid_=true;
}
AsyncSimulatedGatewayV1::~AsyncSimulatedGatewayV1() { stop(); }

void AsyncSimulatedGatewayV1::run() noexcept {
  if (entered_before_bind_)
    entered_before_bind_->store(true,std::memory_order_release);
  while (pause_before_bind_ &&
         pause_before_bind_->load(std::memory_order_acquire) &&
         !stop_requested_.load(std::memory_order_acquire))
    std::this_thread::yield();
  const bool bound=claims_.bind_consumer(venue_session_id_) &&
                   claims_.activate_consumer();
  ready_.store(bound,std::memory_order_release);
  startup_done_.store(true,std::memory_order_release);
  if (!bound) return;
  unsigned empty_polls=0;
  while (!stop_requested_.load(std::memory_order_acquire) ||
         claims_.pending()!=0) {
    const auto tail=response_tail_.load(std::memory_order_relaxed);
    const auto head=response_head_.load(std::memory_order_acquire);
    if (tail==std::numeric_limits<std::uint64_t>::max() ||
        tail-head>=responses_.size()) {
      // Shutdown cannot wait for an owner that has stopped polling. Leave
      // any unobserved Unknown claims queued for reconciliation.
      if (stop_requested_.load(std::memory_order_acquire)) break;
      std::this_thread::yield();
      continue;
    }
    if (pause_before_pop_ &&
        pause_before_pop_->load(std::memory_order_acquire) &&
        !stop_requested_.load(std::memory_order_acquire)) {
      std::this_thread::yield();
      continue;
    }
    if (trace_hook_.before) trace_hook_.before(trace_hook_.context);
    const auto claim=claims_.try_pop();
    if (trace_hook_.after)
      trace_hook_.after(trace_hook_.context,claim.has_value());
    if (!claim) {
      // A different session's claim remains queued for reconciliation.
      if (stop_requested_.load(std::memory_order_acquire) &&
          claims_.pending()!=0) break;
      // Back off only outside the traced pop and only after an idle burst.
      if (empty_polls<32) {
        ++empty_polls;
        std::this_thread::yield();
      } else {
        std::this_thread::sleep_for(std::chrono::microseconds(50));
      }
      continue;
    }
    empty_polls=0;
    responses_[tail%responses_.size()]={
        AsyncGatewayResponseStatusV1::HandoffObserved,*claim};
    response_tail_.store(tail+1,std::memory_order_release);
  }
}

AsyncGatewayStartStatusV1 AsyncSimulatedGatewayV1::start() noexcept {
  if (!valid_) return AsyncGatewayStartStatusV1::InvalidConfig;
  if (stop_requested_.load(std::memory_order_acquire))
    return AsyncGatewayStartStatusV1::Stopped;
  if (ever_started_) return AsyncGatewayStartStatusV1::AlreadyStarted;
  ever_started_=true;
  try {
    worker_=std::thread([this] { run(); });
  } catch (...) {
    return AsyncGatewayStartStatusV1::ThreadError;
  }
  while (!startup_done_.load(std::memory_order_acquire))
    std::this_thread::yield();
  return ready_.load(std::memory_order_acquire) ?
      AsyncGatewayStartStatusV1::Ready :
      AsyncGatewayStartStatusV1::InvalidConfig;
}

bool AsyncSimulatedGatewayV1::bind_response_owner() noexcept {
  if (!valid_ || response_owner_bound_) return false;
  response_owner_=std::this_thread::get_id();
  response_owner_bound_=true;
  return true;
}

std::optional<AsyncGatewayResponseV1>
AsyncSimulatedGatewayV1::try_poll() noexcept {
  if (!response_owner_bound_ ||
      response_owner_!=std::this_thread::get_id()) return std::nullopt;
  const auto head=response_head_.load(std::memory_order_relaxed);
  const auto tail=response_tail_.load(std::memory_order_acquire);
  if (head==tail) return std::nullopt;
  const auto result=responses_[head%responses_.size()];
  response_head_.store(head+1,std::memory_order_release);
  return result;
}

void AsyncSimulatedGatewayV1::stop() noexcept {
  claims_.close_for_consumer();
  stop_requested_.store(true,std::memory_order_release);
  if (worker_.joinable()) worker_.join();
}

} // namespace gtrader::gateway_sim
