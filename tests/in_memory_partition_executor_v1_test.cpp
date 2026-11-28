#include <gtrader/runtime/in_memory_partition_executor_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <atomic>
#include <cstdlib>
#include <new>
#include <thread>

namespace {
thread_local bool no_allocation{};
thread_local std::size_t allocation_attempts{};
}
void* operator new(std::size_t size) {
  if (no_allocation) ++allocation_attempts;
  if (void* result=std::malloc(size)) return result;
  throw std::bad_alloc();
}
void operator delete(void* ptr) noexcept { std::free(ptr); }
void operator delete(void* ptr,std::size_t) noexcept { std::free(ptr); }

int main() {
  using namespace gtrader::runtime;
  auto event=[](std::uint64_t id,std::uint64_t sequence) {
    return EventEnvelopeV1{id,1,7,9,sequence,1,1,1};
  };
  InMemoryPartitionExecutorV1 invalid(1,7,9,1,3);
  assert(!invalid.healthy());
  assert(!InMemoryPartitionExecutorV1(1,7,9,1,1).healthy());
  assert(!InMemoryPartitionExecutorV1(1,7,9,1,65537).healthy());
  assert(InMemoryPartitionExecutorV1(1,7,9,1,65536).healthy());
  InMemoryPartitionExecutorV1 queue(1,7,9,1,2);
  assert(queue.healthy() && queue.bind_producer() && queue.bind_owner());
  assert(!queue.bind_producer() && !queue.bind_owner());
  assert(queue.try_submit(event(1,1))==PartitionSubmitStatusV1::Accepted);
  assert(queue.try_submit(event(2,2))==PartitionSubmitStatusV1::Accepted);
  assert(queue.try_submit(event(3,3))==PartitionSubmitStatusV1::Backpressure);
  std::uint64_t seen[3]{};
  PartitionTransitionV1 transition{
      &seen,
      [](void*,const EventEnvelopeV1&) noexcept { return true; },
      [](void* context,const EventEnvelopeV1& value) noexcept {
        auto* output=static_cast<std::uint64_t*>(context);
        output[value.producer_sequence-1]=value.event_id;
      }};
  no_allocation=true;
  assert(queue.drain_one(transition)==PartitionDrainStatusV1::Drained);
  assert(queue.try_submit(event(3,3))==PartitionSubmitStatusV1::Accepted);
  assert(queue.drain_one(transition)==PartitionDrainStatusV1::Drained);
  assert(queue.drain_one(transition)==PartitionDrainStatusV1::Drained);
  assert(queue.drain_one(transition)==PartitionDrainStatusV1::Empty);
  no_allocation=false;
  assert(allocation_attempts==0 && seen[0]==1 && seen[1]==2 && seen[2]==3);
  assert(queue.try_submit(event(3,3))==PartitionSubmitStatusV1::Duplicate);
  assert(queue.try_submit(event(5,5))==PartitionSubmitStatusV1::Gap);
  auto wrong=event(4,4);
  wrong.partition_key=8;
  assert(queue.try_submit(wrong)==PartitionSubmitStatusV1::WrongPartition);
  wrong=event(4,4);
  wrong.tenant_id=2;
  assert(queue.try_submit(wrong)==PartitionSubmitStatusV1::WrongTenant);
  wrong=event(4,4);
  wrong.producer_id=10;
  assert(queue.try_submit(wrong)==PartitionSubmitStatusV1::WrongProducer);
  wrong=event(4,4);
  wrong.event_id=0;
  assert(queue.try_submit(wrong)==PartitionSubmitStatusV1::InvalidEnvelope);
  std::atomic<PartitionSubmitStatusV1> other_status{};
  std::atomic<PartitionDrainStatusV1> other_drain_status{};
  std::thread other([&] { other_status.store(queue.try_submit(event(4,4))); });
  other.join();
  assert(other_status.load()==PartitionSubmitStatusV1::WrongThread);
  std::thread other_owner([&] {
    other_drain_status.store(queue.drain_one(transition));
  });
  other_owner.join();
  assert(other_drain_status.load()==PartitionDrainStatusV1::WrongThread);
  assert(queue.try_submit(event(4,4))==PartitionSubmitStatusV1::Accepted);

  InMemoryPartitionExecutorV1 exhausted(1,7,9,UINT64_MAX,2);
  assert(exhausted.bind_producer() && exhausted.bind_owner());
  assert(exhausted.try_submit(event(1,UINT64_MAX))==
         PartitionSubmitStatusV1::Accepted);
  assert(exhausted.try_submit(event(2,UINT64_MAX))==
         PartitionSubmitStatusV1::SequenceExhausted);

  InMemoryPartitionExecutorV1 faulted(1,7,9,1,2);
  assert(faulted.bind_producer() && faulted.bind_owner());
  assert(faulted.try_submit(event(1,1))==PartitionSubmitStatusV1::Accepted);
  PartitionTransitionV1 fail{
      nullptr,
      [](void*,const EventEnvelopeV1&) noexcept { return false; },
      [](void*,const EventEnvelopeV1&) noexcept {}};
  assert(faulted.drain_one(fail)==PartitionDrainStatusV1::PrepareFailed);
  assert(faulted.pending()==1 && faulted.faulted());
  assert(faulted.try_submit(event(2,2))==PartitionSubmitStatusV1::Faulted);
  assert(faulted.drain_one(transition)==PartitionDrainStatusV1::Faulted);

  std::atomic<std::uint64_t> storage_calls{};
  GuardedStoragePortV1 storage(&storage_calls,
      [](void* context) noexcept {
        static_cast<std::atomic<std::uint64_t>*>(context)->fetch_add(1);
        return true;
      });
  InMemoryPartitionExecutorV1 guarded(1,7,9,1,2);
  assert(guarded.bind_producer() && guarded.bind_owner());
  assert(guarded.try_submit(event(1,1))==PartitionSubmitStatusV1::Accepted);
  PartitionTransitionV1 attempt{
      &storage,
      [](void* context,const EventEnvelopeV1&) noexcept {
        return static_cast<GuardedStoragePortV1*>(context)->try_perform();
      },
      [](void*,const EventEnvelopeV1&) noexcept {}};
  assert(guarded.drain_one(attempt)==PartitionDrainStatusV1::PrepareFailed);
  assert(storage.denied_attempts()==1 && storage_calls.load()==0);
  std::thread background([&] { assert(storage.try_perform()); });
  background.join();
  assert(storage_calls.load()==1);

  constexpr std::uint64_t concurrent_count=1000;
  InMemoryPartitionExecutorV1 concurrent(1,7,9,1,64);
  assert(concurrent.bind_owner());
  std::uint64_t ordered[concurrent_count]{};
  struct Collector {
    std::uint64_t* output;
    std::uint64_t count;
  } collector{ordered,0};
  PartitionTransitionV1 collect{
      &collector,
      [](void*,const EventEnvelopeV1&) noexcept { return true; },
      [](void* context,const EventEnvelopeV1& value) noexcept {
        auto& state=*static_cast<Collector*>(context);
        state.output[state.count++]=value.event_id;
      }};
  std::atomic<bool> observation_done{};
  std::atomic<bool> occupancy_invalid{};
  std::thread observer([&] {
    while (!observation_done.load(std::memory_order_acquire)) {
      if (concurrent.pending()>64)
        occupancy_invalid.store(true,std::memory_order_relaxed);
    }
  });
  std::thread producer([&] {
    assert(concurrent.bind_producer());
    for (std::uint64_t sequence=1;sequence<=concurrent_count;) {
      const auto status=concurrent.try_submit(event(sequence,sequence));
      if (status==PartitionSubmitStatusV1::Accepted) ++sequence;
      else {
        assert(status==PartitionSubmitStatusV1::Backpressure);
        std::this_thread::yield();
      }
    }
  });
  while (collector.count<concurrent_count) {
    const auto status=concurrent.drain_one(collect);
    if (status==PartitionDrainStatusV1::Empty) std::this_thread::yield();
    else assert(status==PartitionDrainStatusV1::Drained);
  }
  producer.join();
  observation_done.store(true,std::memory_order_release);
  observer.join();
  assert(!occupancy_invalid.load(std::memory_order_relaxed));
  assert(concurrent.pending()==0);
  for (std::uint64_t index=0;index<concurrent_count;++index)
    assert(ordered[index]==index+1);
}
