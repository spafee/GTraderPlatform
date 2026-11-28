#include <gtrader/ems/gateway_claim_queue_v1.hpp>

#include <exception>
#include <limits>

namespace gtrader::ems {
namespace {
bool valid_plan(const RoutePlanV1& plan) noexcept {
  return plan.plan_id && plan.intent_id && plan.tenant_id &&
      plan.account_id && plan.order_id && plan.order_revision &&
      plan.reservation_id && plan.venue_id && plan.instrument_id &&
      plan.lots && plan.risk_token &&
      (plan.side==contracts::Side::Buy ||
       plan.side==contracts::Side::Sell);
}
} // namespace

GatewayClaimQueueV1::GatewayClaimQueueV1(std::size_t capacity) {
  if (!capacity || capacity>std::numeric_limits<std::uint64_t>::max()/2)
    return;
  slots_.resize(capacity);
  valid_=true;
}
bool GatewayClaimQueueV1::bind_producer() noexcept {
  if (!valid_ || producer_bound_) return false;
  producer_=std::this_thread::get_id();
  producer_bound_=true;
  return true;
}
bool GatewayClaimQueueV1::bind_consumer(
    std::uint64_t venue_session_id) noexcept {
  if (!valid_ || consumer_bound_) return false;
  consumer_=std::this_thread::get_id();
  consumer_session_id_=venue_session_id;
  consumer_bound_=true;
  return true;
}
bool GatewayClaimQueueV1::activate_consumer() noexcept {
  if (!valid_ || !consumer_bound_ ||
      consumer_!=std::this_thread::get_id() ||
      consumer_state_.load(std::memory_order_acquire)&1U)
    return false;
  consumer_active_.store(true,std::memory_order_release);
  return true;
}
void GatewayClaimQueueV1::close_for_consumer() noexcept {
  consumer_state_.fetch_or(1U,std::memory_order_acq_rel);
  while (consumer_state_.load(std::memory_order_acquire)!=1U)
    std::this_thread::yield();
  consumer_active_.store(false,std::memory_order_release);
}
GatewayReserveStatusV1 GatewayClaimQueueV1::try_reserve(
    const RoutePlanV1& plan) noexcept {
  if (!valid_) return GatewayReserveStatusV1::InvalidConfig;
  if (!producer_bound_ || producer_!=std::this_thread::get_id())
    return GatewayReserveStatusV1::WrongThread;
  if (reserved_) return GatewayReserveStatusV1::AlreadyReserved;
  if (!valid_plan(plan)) return GatewayReserveStatusV1::InvalidPlan;
  if (!consumer_active_.load(std::memory_order_acquire))
    return GatewayReserveStatusV1::ConsumerUnavailable;
  std::uint32_t state=consumer_state_.load(std::memory_order_acquire);
  for (;;) {
    if (state&1U) return GatewayReserveStatusV1::ConsumerUnavailable;
    if (consumer_state_.compare_exchange_weak(state,state+2U,
            std::memory_order_acq_rel)) break;
  }
  const auto tail=tail_.load(std::memory_order_relaxed);
  if (tail==std::numeric_limits<std::uint64_t>::max()) {
    consumer_state_.fetch_sub(2U,std::memory_order_release);
    return GatewayReserveStatusV1::SequenceExhausted;
  }
  const auto head=head_.load(std::memory_order_acquire);
  if (tail-head>=slots_.size()) {
    consumer_state_.fetch_sub(2U,std::memory_order_release);
    return GatewayReserveStatusV1::Backpressure;
  }
  slots_[tail%slots_.size()]=plan;
  reserved_tail_=tail;
  reserved_=true;
  return GatewayReserveStatusV1::Reserved;
}
void GatewayClaimQueueV1::publish_reserved() noexcept {
  if (!valid_ || !producer_bound_ ||
      producer_!=std::this_thread::get_id() || !reserved_)
    std::terminate();
  tail_.store(reserved_tail_+1,std::memory_order_release);
  reserved_=false;
  consumer_state_.fetch_sub(2U,std::memory_order_release);
}
void GatewayClaimQueueV1::cancel_reserved() noexcept {
  if (!producer_bound_ || producer_!=std::this_thread::get_id()) return;
  if (!reserved_) return;
  reserved_=false;
  consumer_state_.fetch_sub(2U,std::memory_order_release);
}
std::optional<RoutePlanV1> GatewayClaimQueueV1::try_pop() noexcept {
  if (!valid_ || !consumer_bound_ ||
      consumer_!=std::this_thread::get_id()) return std::nullopt;
  const auto head=head_.load(std::memory_order_relaxed);
  const auto tail=tail_.load(std::memory_order_acquire);
  if (head==tail) return std::nullopt;
  const auto plan=slots_[head%slots_.size()];
  if (plan.expected_venue_session_id &&
      plan.expected_venue_session_id!=consumer_session_id_)
    return std::nullopt;
  head_.store(head+1,std::memory_order_release);
  return plan;
}
std::size_t GatewayClaimQueueV1::pending() const noexcept {
  std::uint64_t first{},second{},tail{};
  do {
    first=head_.load(std::memory_order_acquire);
    tail=tail_.load(std::memory_order_acquire);
    second=head_.load(std::memory_order_acquire);
  } while (first!=second);
  const auto count=tail-first;
  return count<=slots_.size() ? static_cast<std::size_t>(count) : 0;
}

} // namespace gtrader::ems
