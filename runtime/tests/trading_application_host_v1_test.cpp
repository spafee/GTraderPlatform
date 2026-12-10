#include <gtrader/runtime/trading_application_host_v1.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <latch>
#include <memory>
#include <string_view>
#include <thread>
#include <vector>

using namespace gtrader::runtime;

namespace {
using Status=TradingApplicationStatusV1;
using State=TradingApplicationStateV1;
using Exit=TradingApplicationExitV1;
using Tick=EventLoopTickStatusV1;
using Submit=PartitionSubmitStatusV1;

struct LifecycleRecord {
  std::array<int,4> events{};
  std::size_t size{};
};

struct Partition {
  LifecycleRecord& record;
  const std::uint64_t key;
  InMemoryPartitionExecutorV1 executor;
  InMemoryPartitionEventLoopV1 loop;
  bool ready{true},fatal{};
  std::atomic<bool> producer_quiesced{true};
  TradingApplicationHostV1* nested{};
  bool pending{},can_complete{};
  std::size_t committed{},completed{};
  Exit exit{};

  Partition(LifecycleRecord& observations,std::uint64_t partition)
      :record(observations),key(partition),executor(1,key,9,1,2),
       loop(executor,{this,&prepare_command,&commit},
            std::array{CompletionPortV1{this,&poll,&drained}}) {}

  TradingApplicationLifecycleV1 lifecycle() noexcept {
    return {this,&prepare,&producer_stopped,&cleanup};
  }

  Submit submit(std::uint64_t sequence) noexcept {
    return executor.try_submit({sequence,1,key,9,sequence});
  }

  static bool prepare(void* context) noexcept {
    auto& self=*static_cast<Partition*>(context);
    assert(!HotPathIoScopeV1::active());
    self.record.events[self.record.size++]=static_cast<int>(self.key);
    if (self.nested) {
      assert(self.nested->start()==Status::Busy);
      assert(self.nested->request_stop()==Status::Busy);
    }
    return self.ready && self.loop.bind_owner();
  }

  static bool producer_stopped(void* context) noexcept {
    return static_cast<Partition*>(context)->producer_quiesced.load(std::memory_order_acquire);
  }

  static void cleanup(void* context,Exit exit) noexcept {
    auto& self=*static_cast<Partition*>(context);
    assert(!HotPathIoScopeV1::active());
    self.exit=exit;
    self.record.events[self.record.size++]=-static_cast<int>(self.key);
  }

  static PartitionPrepareStatusV2 prepare_command(
      void*,const EventEnvelopeV1&) noexcept {
    assert(HotPathIoScopeV1::active());
    return PartitionPrepareStatusV2::Ready;
  }

  static void commit(void* context,const EventEnvelopeV1&) noexcept {
    assert(HotPathIoScopeV1::active());
    auto& self=*static_cast<Partition*>(context);
    ++self.committed;
    self.pending=true;
  }

  static CompletionPollStatusV1 poll(void* context) noexcept {
    assert(HotPathIoScopeV1::active());
    auto& self=*static_cast<Partition*>(context);
    if (self.fatal) return CompletionPollStatusV1::Fatal;
    if (!self.pending) return CompletionPollStatusV1::Empty;
    if (!self.can_complete) return CompletionPollStatusV1::RetryLater;
    self.pending=false;
    ++self.completed;
    return CompletionPollStatusV1::Consumed;
  }

  static bool drained(void* context) noexcept {
    assert(HotPathIoScopeV1::active());
    return !static_cast<Partition*>(context)->pending;
  }
};

void preparation_failure_rolls_back_all_attempts() {
  LifecycleRecord record;
  Partition first(record,7),second(record,8),duplicate(record,7);
  second.ready=false;
  TradingApplicationHostV1 host(1),invalid(0);
  assert(invalid.add(first.loop,first.lifecycle())==Status::InvalidConfig);
  assert(host.add(first.loop,first.lifecycle())==Status::Ok);
  assert(host.add(duplicate.loop,duplicate.lifecycle())==Status::Duplicate);
  assert(host.add(second.loop,second.lifecycle())==Status::Ok);
  assert(host.start()==Status::StartFailed);
  assert(host.state()==State::Failed);
  assert((record.events==std::array{7,8,-8,-7}));
  assert(first.exit==Exit::StartupRollback && second.exit==Exit::StartupRollback);
  assert(first.loop.tick().status==Tick::Faulted);
  assert(first.executor.submissions_closed() && second.executor.submissions_closed());
  assert(host.start()==Status::WrongState);
}

void drain_preserves_completion_and_waits_for_faulted_producer() {
  LifecycleRecord record;
  Partition healthy(record,7),faulted(record,8);
  faulted.fatal=true;
  faulted.producer_quiesced.store(false,std::memory_order_relaxed);
  TradingApplicationHostV1 host(1);
  healthy.nested=&host;
  assert(host.add(healthy.loop,healthy.lifecycle())==Status::Ok);
  assert(host.add(faulted.loop,faulted.lifecycle())==Status::Ok);
  std::thread outsider([&] {
    std::array<PartitionVisitV1,1> visits{};
    assert(host.start()==Status::WrongThread);
    assert(host.run(visits).status==Status::WrongThread);
    assert(!host.state());
  });
  outsider.join();

  assert(host.start()==Status::Ok && host.state()==State::Running);
  assert(healthy.executor.bind_producer());
  std::latch producer_submitted(1),release_producer(1);
  std::thread producer([&] {
    assert(faulted.executor.bind_producer() && faulted.submit(1)==Submit::Accepted);
    producer_submitted.count_down();
    release_producer.wait();
    faulted.producer_quiesced.store(true,std::memory_order_release);
  });
  producer_submitted.wait();
  assert(healthy.submit(1)==Submit::Accepted);
  std::array<PartitionVisitV1,1> visits{};
  assert(host.run({}).status==Status::InvalidConfig);
  assert(host.run(visits).visited==1 && healthy.committed==1);
  assert(host.run(visits).visited==1 && visits[0].tick.status==Tick::Faulted);
  assert(host.request_stop()==Status::Ok);
  assert(healthy.submit(2)==Submit::Closed);
  assert(host.run(visits).visited==1 && healthy.pending);
  assert(host.finish()==Status::Pending && record.size==2);
  healthy.can_complete=true;
  for (unsigned step=0;step<4;++step)
    assert(host.run(visits).visited==1);
  assert(host.state()==State::Drained && healthy.completed==1);
  assert(host.finish()==Status::Pending && record.size==2);
  assert(faulted.committed==0);
  release_producer.count_down();
  producer.join();
  assert(host.finish()==Status::PartitionFaulted && host.state()==State::Failed);
  assert((record.events==std::array{7,8,-8,-7}));
  assert(healthy.exit==Exit::Drained && faulted.exit==Exit::Faulted);
}

void benchmark() {
  using Clock=std::chrono::steady_clock;
  using ns=std::chrono::nanoseconds;
  constexpr std::size_t partitions=8,events_per_partition=8192,budget=3;
  struct Measurements {
    std::vector<Clock::time_point> submitted;
    std::vector<ns::rep> waited;
    std::size_t high_water{},backpressure{},previous_round{},max_round_gap{};
    Measurements():submitted(events_per_partition),waited(events_per_partition) {}
  };
  std::array<LifecycleRecord,partitions> records{};
  std::array<std::unique_ptr<Partition>,partitions> fixture;
  std::array<Measurements,partitions> measurements;
  std::array<std::size_t,partitions> accepted{};
  TradingApplicationHostV1 host(budget);
  for (std::size_t i=0;i<partitions;++i) {
    fixture[i]=std::make_unique<Partition>(records[i],i+1);
    auto& partition=*fixture[i];
    partition.can_complete=true;
    assert(host.add(partition.loop,partition.lifecycle())==Status::Ok);
  }
  assert(host.start()==Status::Ok);
  for (auto& partition:fixture) assert(partition->executor.bind_producer());

  const auto start=Clock::now();
  std::array<PartitionVisitV1,budget> visits{};
  std::size_t committed{},round{};
  while (committed<partitions*events_per_partition) {
    for (std::size_t i=0;i<partitions;++i) {
      auto& partition=*fixture[i];
      auto& measure=measurements[i];
      while (accepted[i]<events_per_partition) {
        const auto timestamp=Clock::now();
        const auto status=partition.submit(accepted[i]+1);
        if (status==Submit::Backpressure) {
          ++measure.backpressure;
          break;
        }
        assert(status==Submit::Accepted);
        measure.submitted[accepted[i]++]=timestamp;
        measure.high_water=std::max(measure.high_water,partition.executor.pending());
      }
    }
    const auto result=host.run(visits);
    const auto polled_at=Clock::now();
    ++round;
    assert(result.status==Status::Ok && result.visited==budget);
    for (const auto& visit:visits) {
      const auto index=visit.key.partition-1;
      auto& measure=measurements[index];
      if (measure.previous_round)
        measure.max_round_gap=std::max(measure.max_round_gap,round-measure.previous_round);
      measure.previous_round=round;
      if (visit.tick.command==PartitionDrainStatusV1::Drained) {
        const auto sequence=fixture[index]->committed-1;
        measure.waited[sequence]=
            std::chrono::duration_cast<ns>(polled_at-measure.submitted[sequence]).count();
        ++committed;
      }
    }
  }
  const double seconds=std::chrono::duration<double>(Clock::now()-start).count();
  assert(host.request_stop()==Status::Ok);
  while (host.state()!=State::Drained) assert(host.run(visits).status==Status::Ok);
  assert(host.finish()==Status::Ok);
  for (std::size_t i=0;i<partitions;++i) {
    auto& measure=measurements[i];
    assert(fixture[i]->completed==events_per_partition &&
           measure.max_round_gap==3 && measure.high_water==2 && measure.backpressure>0);
    std::sort(measure.waited.begin(),measure.waited.end());
    const auto delay=[&](std::size_t rank) {
      return static_cast<long long>(measure.waited[(rank*measure.waited.size()-1)/1000]);
    };
    std::printf("partition=%zu commands=%zu throughput_per_s=%.0f "
                "submit_to_poll_ns_p50=%lld p99=%lld p999=%lld max=%lld "
                "max_round_gap=%zu queue_high_water=%zu backpressure=%zu\n",
                i+1,events_per_partition,events_per_partition/seconds,
                delay(500),delay(990),delay(999),delay(1000),
                measure.max_round_gap,measure.high_water,measure.backpressure);
  }
}
} // namespace

int main(int argc,char** argv) {
  if (argc==2 && std::string_view(argv[1])=="--benchmark") {
    benchmark();
    return 0;
  }
  assert(argc==1);
  preparation_failure_rolls_back_all_attempts();
  drain_preserves_completion_and_waits_for_faulted_producer();
}
