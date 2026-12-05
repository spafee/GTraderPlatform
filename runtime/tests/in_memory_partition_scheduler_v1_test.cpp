#include <gtrader/runtime/in_memory_partition_scheduler_v1.hpp>

#include <array>
#include <cassert>
#include <memory>
#include <thread>
#include <type_traits>

using namespace gtrader::runtime;

namespace {
using Status=PartitionSchedulerStatusV1;
using Tick=EventLoopTickStatusV1;
using Submit=PartitionSubmitStatusV1;

struct Partition {
  InMemoryPartitionExecutorV1 executor;
  std::array<std::uint64_t,4> order{};
  std::size_t polls{},committed{};
  bool blocked{},pending_completion{},completion_ready{},fatal{},prepare_fails{};
  InMemoryPartitionSchedulerV1* nested{};
  InMemoryPartitionEventLoopV1 loop;

  explicit Partition(std::uint64_t key)
      :executor(1,key,9,1,2),
       loop(executor,{this,&prepare,&commit},
            std::array{CompletionPortV1{this,&poll,&drained}}) {}

  void bind() {
    assert(executor.bind_producer());
    assert(loop.bind_owner());
  }

  Submit submit(std::uint64_t key,std::uint64_t sequence) {
    return executor.try_submit({sequence,1,key,9,sequence});
  }

  static PartitionPrepareStatusV2 prepare(
      void* state,const EventEnvelopeV1&) noexcept {
    assert(HotPathIoScopeV1::active());
    const auto& partition=*static_cast<Partition*>(state);
    if (partition.prepare_fails) return PartitionPrepareStatusV2::Fatal;
    return partition.blocked
        ? PartitionPrepareStatusV2::RetryLater : PartitionPrepareStatusV2::Ready;
  }

  static void commit(void* state,const EventEnvelopeV1& event) noexcept {
    assert(HotPathIoScopeV1::active());
    auto& partition=*static_cast<Partition*>(state);
    partition.order[partition.committed++]=event.producer_sequence;
  }

  static CompletionPollStatusV1 poll(void* state) noexcept {
    assert(HotPathIoScopeV1::active());
    auto& partition=*static_cast<Partition*>(state);
    ++partition.polls;
    if (auto* scheduler=partition.nested) {
      std::array<PartitionVisitV1,1> result{};
      assert(scheduler->run(result).status==Status::Busy);
      assert(scheduler->request_stop({1,7})==Status::Busy);
      assert(scheduler->register_loop(partition.loop)==Status::Busy);
    }
    if (partition.fatal) return CompletionPollStatusV1::Fatal;
    if (!partition.pending_completion) return CompletionPollStatusV1::Empty;
    if (!partition.completion_ready) return CompletionPollStatusV1::RetryLater;
    partition.pending_completion=false;
    return CompletionPollStatusV1::Consumed;
  }

  static bool drained(void* state) noexcept {
    assert(HotPathIoScopeV1::active());
    return !static_cast<Partition*>(state)->pending_completion;
  }
};

void round_robin_and_lifecycle() {
  constexpr PartitionKeyV1 hot_key{1,7},cold_key{1,8};
  Partition hot(7),cold(8),duplicate(7),unbound(9);
  hot.bind();
  cold.bind();
  duplicate.bind();

  InMemoryPartitionSchedulerV1 scheduler(2),other(1),invalid(0);
  std::array<PartitionVisitV1,4> visits{};
  const auto single=std::span{visits}.first(1);
  assert(invalid.register_loop(hot.loop)==Status::InvalidConfig);
  assert(invalid.run(visits).status==Status::InvalidConfig);
  assert(scheduler.register_loop(hot.loop)==Status::Ready);
  assert(scheduler.run({}).visited==0);
  assert(scheduler.register_loop(cold.loop)==Status::Ready);
  assert(scheduler.register_loop(duplicate.loop)==Status::Duplicate);
  assert(scheduler.register_loop(unbound.loop)==Status::InvalidLoop);
  assert(other.register_loop(hot.loop)==Status::AlreadyAttached);
  assert(hot.loop.tick().status==Tick::Scheduled && !hot.loop.request_stop());

  std::thread outsider([&] {
    assert(scheduler.run(visits).status==Status::WrongThread);
    assert(scheduler.register_loop(unbound.loop)==Status::WrongThread);
    assert(scheduler.request_stop(hot_key)==Status::WrongThread);
    assert(hot.loop.tick().status==Tick::WrongThread);
  });
  outsider.join();

  hot.blocked=true;
  hot.pending_completion=true;
  hot.nested=&scheduler;
  assert(hot.submit(7,1)==Submit::Accepted);
  assert(hot.submit(7,2)==Submit::Accepted);
  assert(hot.submit(7,3)==Submit::Backpressure);
  assert(cold.submit(8,1)==Submit::Accepted);
  auto round=scheduler.run(single);
  assert(round.status==Status::Ready && round.visited==1);
  assert(visits[0].key==hot_key && visits[0].tick.status==Tick::Backpressure);
  assert(scheduler.run({}).visited==0 && hot.polls==1);
  assert(scheduler.run(single).visited==1);
  assert(visits[0].key==cold_key && cold.committed==1);
  assert(scheduler.register_loop(duplicate.loop)==Status::Sealed);

  hot.blocked=false;
  assert(scheduler.run(visits).visited==2);
  assert(visits[0].key==hot_key && visits[1].key==cold_key);
  assert(hot.committed==1 && hot.order[0]==1 && hot.polls==2 && cold.polls==2);
  assert(scheduler.request_stop(hot_key)==Status::Ready);
  assert(scheduler.request_stop({1,99})==Status::UnknownPartition);
  assert(hot.submit(7,3)==Submit::Closed);
  assert(scheduler.run(visits).visited==2);
  assert(hot.committed==2 && hot.order[1]==2);
  assert(visits[0].tick.status==Tick::Progress);
  assert(scheduler.run(visits).visited==2 && visits[0].tick.status==Tick::Idle);
  hot.completion_ready=true;
  assert(scheduler.run(visits).visited==2 && visits[0].tick.completions==1);
  assert(scheduler.run(visits).visited==2 && visits[0].tick.status==Tick::Stopped);

  const auto hot_polls=hot.polls;
  cold.fatal=true;
  assert(scheduler.run(visits).visited==2 && visits[1].tick.status==Tick::Faulted);
  const auto cold_polls=cold.polls;
  assert(scheduler.run(visits).visited==2 && visits[1].tick.status==Tick::Faulted);
  assert(hot.polls==hot_polls && cold.polls==cold_polls);
  assert(scheduler.request_stop(cold_key)==Status::StopRefused);
}

void registries_and_budget() {
  Partition first(1),second(2),foreign(3);
  first.bind();
  second.bind();
  std::thread other_owner([&] { foreign.bind(); });
  other_owner.join();
  {
    InMemoryPartitionSchedulerV1 scheduler(1);
    assert(scheduler.register_loop(foreign.loop)==Status::InvalidLoop);
    assert(scheduler.register_loop(first.loop)==Status::Ready);
    assert(scheduler.register_loop(second.loop)==Status::Ready);
    std::array<PartitionVisitV1,3> visits{};
    assert(scheduler.run(visits).visited==1 && visits[0].key.partition==1);
    assert(scheduler.run(visits).visited==1 && visits[0].key.partition==2);
  }
  assert(first.loop.tick().status==Tick::Idle);
  std::array<std::unique_ptr<Partition>,17> partitions;
  InMemoryPartitionSchedulerV1 fixed(1);
  for (std::size_t index=0;index<partitions.size();++index) {
    auto& partition=partitions[index]=std::make_unique<Partition>(index+1);
    partition->bind();
    assert(fixed.register_loop(partition->loop)==(index<16 ? Status::Ready : Status::Full));
  }
}

void fault_preserves_result_and_isolates_partition() {
  Partition faulted(7),healthy(8);
  faulted.bind();
  healthy.bind();
  InMemoryPartitionSchedulerV1 scheduler(2);
  assert(scheduler.register_loop(faulted.loop)==Status::Ready);
  assert(scheduler.register_loop(healthy.loop)==Status::Ready);
  assert(faulted.submit(7,1)==Submit::Accepted);
  assert(healthy.submit(8,1)==Submit::Accepted);
  faulted.pending_completion=true;
  faulted.completion_ready=true;
  faulted.prepare_fails=true;

  std::array<PartitionVisitV1,2> visits{};
  assert(scheduler.run(visits).visited==2);
  assert(visits[0].tick.status==Tick::Faulted &&
         visits[0].tick.command==PartitionDrainStatusV1::PrepareFailed &&
         visits[0].tick.completions==1 && faulted.committed==0);
  assert(visits[1].tick.status==Tick::Progress && healthy.committed==1);
  assert(healthy.submit(8,2)==Submit::Accepted);
  assert(scheduler.run(visits).visited==2);
  assert(visits[0].tick.status==Tick::Faulted &&
         visits[0].tick.command==PartitionDrainStatusV1::Empty &&
         visits[0].tick.completions==0 && faulted.polls==1);
  assert(visits[1].tick.status==Tick::Progress && healthy.committed==2);
}
}

int main() {
  static_assert(!std::is_copy_constructible_v<InMemoryPartitionEventLoopV1>);
  static_assert(!std::is_move_constructible_v<InMemoryPartitionSchedulerV1>);
  round_robin_and_lifecycle();
  registries_and_budget();
  fault_preserves_result_and_isolates_partition();
}
