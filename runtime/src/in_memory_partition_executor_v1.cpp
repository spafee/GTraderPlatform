#include <gtrader/runtime/in_memory_partition_executor_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <limits>

namespace gtrader::runtime {
namespace {
bool valid_capacity(std::size_t value) noexcept {
  return value>=2 && value<=65536 && (value&(value-1))==0;
}
}
InMemoryPartitionExecutorV1::InMemoryPartitionExecutorV1(
    std::uint64_t tenant,std::uint64_t partition,std::uint64_t producer,
    std::uint64_t first_sequence,std::size_t capacity)
    :tenant_(tenant),partition_(partition),producer_(producer),
     capacity_(capacity),mask_(capacity ? capacity-1 : 0),
     next_sequence_(first_sequence),
     valid_(tenant && partition && producer && first_sequence &&
            valid_capacity(capacity)) {
  if (valid_) slots_.resize(capacity_);
}
bool InMemoryPartitionExecutorV1::bind_producer() noexcept {
  if (!valid_ || producer_bound_) return false;
  producer_thread_=std::this_thread::get_id();
  producer_bound_=true;
  return true;
}
bool InMemoryPartitionExecutorV1::bind_owner() noexcept {
  if (!valid_ || owner_bound_) return false;
  owner_thread_=std::this_thread::get_id();
  owner_bound_=true;
  return true;
}
std::size_t InMemoryPartitionExecutorV1::pending() const noexcept {
  if (!valid_) return 0;
  const auto head=head_.load(std::memory_order_acquire);
  const auto tail=tail_.load(std::memory_order_acquire);
  const auto difference=tail>=head ? tail-head : 0;
  return static_cast<std::size_t>(difference>capacity_ ? capacity_ :
                                  difference);
}
PartitionSubmitStatusV1 InMemoryPartitionExecutorV1::try_submit(
    const EventEnvelopeV1& event) noexcept {
  if (!valid_) return PartitionSubmitStatusV1::InvalidConfig;
  if (!producer_bound_ || producer_thread_!=std::this_thread::get_id())
    return PartitionSubmitStatusV1::WrongThread;
  if (faulted()) return PartitionSubmitStatusV1::Faulted;
  const auto ticket=submission_.try_enter();
  if (!ticket)
    return faulted() ? PartitionSubmitStatusV1::Faulted
                     : PartitionSubmitStatusV1::Closed;
  if (!event.valid()) return PartitionSubmitStatusV1::InvalidEnvelope;
  if (event.tenant_id!=tenant_) return PartitionSubmitStatusV1::WrongTenant;
  if (event.partition_key!=partition_)
    return PartitionSubmitStatusV1::WrongPartition;
  if (event.producer_id!=producer_)
    return PartitionSubmitStatusV1::WrongProducer;
  if (exhausted_) return PartitionSubmitStatusV1::SequenceExhausted;
  if (event.producer_sequence<next_sequence_)
    return PartitionSubmitStatusV1::Duplicate;
  if (event.producer_sequence>next_sequence_)
    return PartitionSubmitStatusV1::Gap;
  const auto tail=tail_.load(std::memory_order_relaxed);
  const auto head=head_.load(std::memory_order_acquire);
  if (tail-head>=capacity_) return PartitionSubmitStatusV1::Backpressure;
  slots_[static_cast<std::size_t>(tail)&mask_]=event;
  tail_.store(tail+1,std::memory_order_release);
  if (next_sequence_==std::numeric_limits<std::uint64_t>::max())
    exhausted_=true;
  else ++next_sequence_;
  return PartitionSubmitStatusV1::Accepted;
}
void InMemoryPartitionExecutorV1::latch_fault() noexcept {
  faulted_.store(true,std::memory_order_release);
  submission_.close();
}
PartitionDrainStatusV1 InMemoryPartitionExecutorV1::drain_one(
    PartitionTransitionV1 transition) noexcept {
  if (!valid_) return PartitionDrainStatusV1::InvalidConfig;
  if (!owner_bound_ || owner_thread_!=std::this_thread::get_id())
    return PartitionDrainStatusV1::WrongThread;
  if (faulted()) return PartitionDrainStatusV1::Faulted;
  if (!transition.prepare || !transition.commit)
    return PartitionDrainStatusV1::InvalidCallback;
  const auto head=head_.load(std::memory_order_relaxed);
  const auto tail=tail_.load(std::memory_order_acquire);
  if (head==tail) return PartitionDrainStatusV1::Empty;
  const auto& event=slots_[static_cast<std::size_t>(head)&mask_];
  HotPathIoScopeV1 scope;
  if (!transition.prepare(transition.context,event)) {
    latch_fault();
    return PartitionDrainStatusV1::PrepareFailed;
  }
  transition.commit(transition.context,event);
  head_.store(head+1,std::memory_order_release);
  return PartitionDrainStatusV1::Drained;
}
PartitionDrainStatusV1 InMemoryPartitionExecutorV1::drain_one_v2(
    PartitionTransitionV2 transition) noexcept {
  if (!valid_) return PartitionDrainStatusV1::InvalidConfig;
  if (!owner_bound_ || owner_thread_!=std::this_thread::get_id())
    return PartitionDrainStatusV1::WrongThread;
  if (faulted()) return PartitionDrainStatusV1::Faulted;
  if (!transition.prepare || !transition.commit)
    return PartitionDrainStatusV1::InvalidCallback;
  const auto head=head_.load(std::memory_order_relaxed);
  const auto tail=tail_.load(std::memory_order_acquire);
  if (head==tail) return PartitionDrainStatusV1::Empty;
  const auto& event=slots_[static_cast<std::size_t>(head)&mask_];
  HotPathIoScopeV1 scope;
  const auto prepared=transition.prepare(transition.context,event);
  if (prepared==PartitionPrepareStatusV2::RetryLater)
    return PartitionDrainStatusV1::Backpressure;
  if (prepared!=PartitionPrepareStatusV2::Ready) {
    latch_fault();
    return PartitionDrainStatusV1::PrepareFailed;
  }
  transition.commit(transition.context,event);
  head_.store(head+1,std::memory_order_release);
  return PartitionDrainStatusV1::Drained;
}
} // namespace gtrader::runtime
