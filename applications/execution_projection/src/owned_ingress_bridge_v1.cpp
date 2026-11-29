#include <gtrader/execution_projection/owned_ingress_bridge_v1.hpp>

#include <limits>
#include <type_traits>

namespace gtrader::execution_projection {
namespace {
constexpr std::size_t kMaximumCapacity=65536;
static_assert(std::is_nothrow_copy_constructible_v<ResolvedIngressEventV1>);
static_assert(std::is_nothrow_move_constructible_v<ResolvedIngressEventV1>);
}

OwnedIngressBridgeV1::OwnedIngressBridgeV1(std::size_t capacity)
    :slots_(capacity>=2 && capacity<=kMaximumCapacity ? capacity : 0),
     owner_(std::this_thread::get_id()),
     valid_(capacity>=2 && capacity<=kMaximumCapacity) {}

BridgeBindStatusV1 OwnedIngressBridgeV1::bind_producer() noexcept {
  if (!valid_) return BridgeBindStatusV1::Invalid;
  const auto current=std::this_thread::get_id();
  if (current==owner_) return BridgeBindStatusV1::WrongThread;
  std::uint8_t unbound=0;
  if (producer_state_.compare_exchange_strong(
          unbound,1,std::memory_order_acq_rel,std::memory_order_acquire)) {
    producer_=current;
    producer_state_.store(2,std::memory_order_release);
    return BridgeBindStatusV1::Bound;
  }
  while (producer_state_.load(std::memory_order_acquire)==1)
    std::this_thread::yield();
  return producer_==current ? BridgeBindStatusV1::Bound :
                              BridgeBindStatusV1::WrongThread;
}

BridgePublishStatusV1 OwnedIngressBridgeV1::try_publish(
    const ResolveIngressResultV1& resolved) noexcept {
  if (!valid_) return BridgePublishStatusV1::Invalid;
  const auto current=std::this_thread::get_id();
  if (producer_state_.load(std::memory_order_acquire)!=2 ||
      producer_!=current || current==owner_ ||
      (resolved.event && resolved.event->resolver_thread_!=current))
    return BridgePublishStatusV1::WrongThread;
  if (resolved.status!=ResolveStatusV1::Resolved || !resolved.event)
    return BridgePublishStatusV1::NotResolved;
  const auto tail=tail_.load(std::memory_order_relaxed);
  const auto head=head_.load(std::memory_order_acquire);
  if (tail-head>=slots_.size() ||
      tail==std::numeric_limits<std::uint64_t>::max())
    return BridgePublishStatusV1::Full;
  slots_[static_cast<std::size_t>(tail%slots_.size())].emplace(
      *resolved.event);
  tail_.store(tail+1,std::memory_order_release);
  return BridgePublishStatusV1::Accepted;
}

BridgeTakeResultV1 OwnedIngressBridgeV1::try_take() noexcept {
  if (!valid_) return {BridgeTakeStatusV1::Invalid,{}};
  if (std::this_thread::get_id()!=owner_)
    return {BridgeTakeStatusV1::WrongThread,{}};
  const auto head=head_.load(std::memory_order_relaxed);
  const auto tail=tail_.load(std::memory_order_acquire);
  if (head==tail) return {BridgeTakeStatusV1::Empty,{}};
  auto& slot=slots_[static_cast<std::size_t>(head%slots_.size())];
  if (!slot) return {BridgeTakeStatusV1::Invalid,{}};
  BridgeTakeResultV1 taken{BridgeTakeStatusV1::Taken,
                           std::move(*slot)};
  slot.reset();
  head_.store(head+1,std::memory_order_release);
  return taken;
}

std::size_t OwnedIngressBridgeV1::pending() const noexcept {
  if (!valid_) return 0;
  std::uint64_t head{},tail{};
  do {
    head=head_.load(std::memory_order_acquire);
    tail=tail_.load(std::memory_order_acquire);
  } while (head!=head_.load(std::memory_order_acquire));
  return static_cast<std::size_t>(tail-head);
}

} // namespace gtrader::execution_projection
