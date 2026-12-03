#include <gtrader/execution_projection/owned_ingress_bridge_v1.hpp>

#include <exception>
#include <type_traits>
#include <utility>

namespace gtrader::execution_projection {
namespace {
constexpr std::size_t kMaximumCapacity=65536;
static_assert(std::is_nothrow_copy_constructible_v<ResolvedIngressEventV1>);
static_assert(std::is_nothrow_move_constructible_v<ResolvedIngressEventV1>);
}

OwnedIngressBridgeV1::OwnedIngressBridgeV1(std::size_t capacity)
    :queue_(capacity>=2 && capacity<=kMaximumCapacity ? capacity : 0),
     owner_(std::this_thread::get_id()),
     valid_(capacity>=2 && capacity<=kMaximumCapacity) {
  if (valid_ && queue_.bind_consumer()!=runtime::QueueStatusV1::Ok)
    std::terminate();
}

BridgeBindStatusV1 OwnedIngressBridgeV1::bind_producer() noexcept {
  if (!valid_) return BridgeBindStatusV1::Invalid;
  const auto current=std::this_thread::get_id();
  if (current==owner_) return BridgeBindStatusV1::WrongThread;
  auto unbound=ProducerState::Unbound;
  if (producer_state_.compare_exchange_strong(
          unbound,ProducerState::Binding,
          std::memory_order_acq_rel,std::memory_order_acquire)) {
    producer_=current;
    if (queue_.bind_producer()!=runtime::QueueStatusV1::Ok)
      std::terminate();
    producer_state_.store(ProducerState::Bound,std::memory_order_release);
    return BridgeBindStatusV1::Bound;
  }
  while (producer_state_.load(std::memory_order_acquire)==ProducerState::Binding)
    std::this_thread::yield();
  return producer_==current ? BridgeBindStatusV1::Bound :
                              BridgeBindStatusV1::WrongThread;
}

BridgePublishStatusV1 OwnedIngressBridgeV1::try_publish(
    const ResolveIngressResultV1& resolved) noexcept {
  if (!valid_) return BridgePublishStatusV1::Invalid;
  const auto current=std::this_thread::get_id();
  const auto state=producer_state_.load(std::memory_order_acquire);
  if (state<ProducerState::Bound ||
      producer_!=current || current==owner_ ||
      (resolved.event && resolved.event->resolver_thread_!=current))
    return BridgePublishStatusV1::WrongThread;
  if (state!=ProducerState::Bound) return BridgePublishStatusV1::Closed;
  if (resolved.status!=ResolveStatusV1::Resolved || !resolved.event)
    return BridgePublishStatusV1::NotResolved;
  const auto status=queue_.try_emplace(*resolved.event);
  switch (status) {
    case runtime::QueueStatusV1::Ok:
      return BridgePublishStatusV1::Accepted;
    case runtime::QueueStatusV1::Full:
    case runtime::QueueStatusV1::SequenceExhausted:
      return BridgePublishStatusV1::Full;
    case runtime::QueueStatusV1::WrongThread:
      return BridgePublishStatusV1::WrongThread;
    default:
      return BridgePublishStatusV1::Invalid;
  }
}

bool OwnedIngressBridgeV1::end_production(ProducerState final_state) noexcept {
  const auto state=producer_state_.load(std::memory_order_acquire);
  if ((state!=ProducerState::Bound && state!=final_state) ||
      producer_!=std::this_thread::get_id()) return false;
  producer_state_.store(final_state,std::memory_order_release);
  return true;
}

bool OwnedIngressBridgeV1::finish_producing() noexcept {
  return end_production(ProducerState::Finished);
}

bool OwnedIngressBridgeV1::fail_producing() noexcept {
  return end_production(ProducerState::Failed);
}

BridgeTakeResultV1 OwnedIngressBridgeV1::try_take() noexcept {
  if (!valid_) return {BridgeTakeStatusV1::Invalid,{}};
  if (std::this_thread::get_id()!=owner_)
    return {BridgeTakeStatusV1::WrongThread,{}};
  auto taken=queue_.try_take();
  if (taken.status==runtime::QueueStatusV1::Empty) {
    // After acquiring Failed, check publications that raced the empty poll.
    if (producer_state_.load(std::memory_order_acquire)==ProducerState::Failed &&
        queue_.pending()==0)
      return {BridgeTakeStatusV1::ProducerFaulted,{}};
    return {BridgeTakeStatusV1::Empty,{}};
  }
  if (taken.status!=runtime::QueueStatusV1::Ok)
    return {BridgeTakeStatusV1::Invalid,{}};
  return {BridgeTakeStatusV1::Taken,std::move(taken.value)};
}

std::size_t OwnedIngressBridgeV1::pending() const noexcept {
  return valid_ ? queue_.pending() : 0;
}

bool OwnedIngressBridgeV1::drained() const noexcept {
  return std::this_thread::get_id()==owner_ &&
      producer_state_.load(std::memory_order_acquire)==ProducerState::Finished &&
      queue_.pending()==0;
}

} // namespace gtrader::execution_projection
