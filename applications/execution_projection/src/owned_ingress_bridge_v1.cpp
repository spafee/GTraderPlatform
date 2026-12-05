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
  while (setup_lock_.test_and_set(std::memory_order_acquire))
    std::this_thread::yield();
  const auto release_setup=[this] {
    setup_lock_.clear(std::memory_order_release);
  };
  const auto state=producer_state_.load(std::memory_order_acquire);
  if (state!=ProducerState::Unbound) {
    const auto result=state==ProducerState::Bound && producer_==current ?
        BridgeBindStatusV1::Bound : BridgeBindStatusV1::WrongThread;
    release_setup();
    return result;
  }
  auto unbound=ProducerState::Unbound;
  if (producer_state_.compare_exchange_strong(
          unbound,ProducerState::Binding,
          std::memory_order_acq_rel,std::memory_order_acquire)) {
    producer_=current;
    if (queue_.bind_producer()!=runtime::QueueStatusV1::Ok)
      std::terminate();
    producer_state_.store(ProducerState::Bound,std::memory_order_release);
    release_setup();
    return BridgeBindStatusV1::Bound;
  }
  release_setup();
  return BridgeBindStatusV1::WrongThread;
}

BridgeBindStatusV1 OwnedIngressBridgeV1::bind_authority(
    AppliedIngressProjectionV1& projection) noexcept {
  if (!valid_ || std::this_thread::get_id()!=owner_)
    return BridgeBindStatusV1::Invalid;
  while (setup_lock_.test_and_set(std::memory_order_acquire))
    std::this_thread::yield();
  if (producer_state_.load(std::memory_order_acquire)!=ProducerState::Unbound ||
      (authority_ && authority_!=&projection)) {
    setup_lock_.clear(std::memory_order_release);
    return BridgeBindStatusV1::Invalid;
  }
  authority_=&projection;
  setup_lock_.clear(std::memory_order_release);
  return BridgeBindStatusV1::Bound;
}

std::uint64_t OwnedIngressBridgeV1::capture_authority_generation() const noexcept {
  return authority_ ? authority_->authority_generation() : 1;
}

BridgePublishStatusV1 OwnedIngressBridgeV1::try_publish(
    const ResolveIngressResultV1& resolved,
    std::uint64_t authority_generation) noexcept {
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
  if (!authority_generation ||
      (authority_ && authority_generation!=capture_authority_generation()))
    return BridgePublishStatusV1::Closed;
  Message message{resolved.event,std::nullopt,authority_generation};
  const auto status=queue_.try_emplace(std::move(message));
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

BridgePublishStatusV1 OwnedIngressBridgeV1::try_publish_revocation(
    execution::IngressStreamV1 stream,
    execution::IngressFileIdentityV1 file,
    std::uint64_t authority_generation) noexcept {
  if (!valid_ || !authority_generation || !file.device || !file.inode)
    return BridgePublishStatusV1::Invalid;
  const auto current=std::this_thread::get_id();
  const auto state=producer_state_.load(std::memory_order_acquire);
  if (state<ProducerState::Bound || producer_!=current || current==owner_)
    return BridgePublishStatusV1::WrongThread;
  if (state!=ProducerState::Bound) return BridgePublishStatusV1::Closed;
  Message message{std::nullopt,
      IngressAuthorityRevocationV1{stream,file,authority_generation},
      authority_generation};
  const auto status=queue_.try_emplace(std::move(message));
  if (status==runtime::QueueStatusV1::Ok)
    return BridgePublishStatusV1::Accepted;
  if (status==runtime::QueueStatusV1::Full ||
      status==runtime::QueueStatusV1::SequenceExhausted) {
    // Preserve the revocation edge after the already-published queue prefix.
    terminal_revocation_=IngressAuthorityRevocationV1{
        stream,file,authority_generation};
    (void)end_production(ProducerState::Failed);
    return BridgePublishStatusV1::Full;
  }
  return status==runtime::QueueStatusV1::WrongThread ?
      BridgePublishStatusV1::WrongThread : BridgePublishStatusV1::Invalid;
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
  if (!valid_) return {BridgeTakeStatusV1::Invalid,{},{},1};
  if (std::this_thread::get_id()!=owner_)
    return {BridgeTakeStatusV1::WrongThread,{},{},1};
  auto taken=queue_.try_take();
  if (taken.status==runtime::QueueStatusV1::Empty) {
    // After acquiring Failed, check publications that raced the empty poll.
    if (producer_state_.load(std::memory_order_acquire)==ProducerState::Failed &&
        queue_.pending()==0 && terminal_revocation_) {
      auto revocation=std::move(terminal_revocation_);
      const auto generation=revocation->authority_generation;
      terminal_revocation_.reset();
      return {BridgeTakeStatusV1::Taken,{},std::move(revocation),generation};
    }
    if (producer_state_.load(std::memory_order_acquire)==ProducerState::Failed &&
        queue_.pending()==0)
      return {BridgeTakeStatusV1::ProducerFaulted,{},{},1};
    return {BridgeTakeStatusV1::Empty,{},{},1};
  }
  if (taken.status!=runtime::QueueStatusV1::Ok)
    return {BridgeTakeStatusV1::Invalid,{},{},1};
  return {BridgeTakeStatusV1::Taken,std::move(taken.value->event),
          std::move(taken.value->revocation),
          taken.value->authority_generation};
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
