#ifdef NDEBUG
#undef NDEBUG
#endif
#include "in_memory_execution_fixture.hpp"
#include <gtrader/execution_projection/memory_sidecar_v1.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <semaphore>
#include <string>
#include <string_view>
#include <sys/resource.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace gtrader::test {
extern thread_local bool count_owner_allocations;
extern thread_local std::size_t owner_allocations,owner_deallocations;
}

namespace {
using namespace gtrader;
using namespace execution_projection;
using Fact=MemoryRouteFactV1;
using Status=InMemoryExecutionStatusV1;
using Mode=MemorySidecarOpenModeV1;
using Step=MemorySidecarStepV1;
using Clock=std::chrono::steady_clock;
using Ns=unsigned long long;
constexpr MemoryScopeV1 scope{1,10,7,99,31,90,7,42,20241128,300,20,3,7};
constexpr CounterQueryScopeV1 account{1,10,7,99,20241128,31,90,7,42};

Ns elapsed(Clock::time_point start,Clock::time_point end) {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(end-start).count();
}

void wait(std::binary_semaphore& signal) {
  assert(signal.try_acquire_for(std::chrono::seconds(60)));
}

// All three runs use the same storage implementation and actual sync. The
// harness coordinates phase changes outside the timed owner and venue calls.
struct Control {
  std::string_view mode;
  std::size_t prefix,low;
  std::binary_semaphore stopped{0},resume{0};
  std::size_t syncs{},prior_acks{};
  void stop() {
    stopped.release();
    wait(resume);
  }
  static int sync(void* context,int fd) noexcept {
    auto& c=*static_cast<Control*>(context);
    ++c.syncs;
    if ((c.mode=="paused" && c.prior_acks==c.prefix-1) ||
        (c.mode=="resuming" && (!c.prior_acks || c.prior_acks==c.prefix-c.low-1))) c.stop();
    return ::fsync(fd);
  }
};

struct Sample {
  Ns route{},venue{},apply{},roundtrip{};
  Clock::time_point start{},sent{},received{},done{};
};

void exercise(const std::filesystem::path& path,const char* mode,std::size_t width,
              std::size_t limit,bool polling,bool report) {
  const auto prior=7*width, count=prior+width, prefix=2*prior, low=2*width;
  Control control{mode,prefix,low};
  const bool resuming=control.mode=="resuming",paused=control.mode=="paused";
  test::MemoryFixture f;
  f.strategy.lots=1;
  f.strategy.max_sequence=count+1;
  std::vector<oms::Order> orders(count);
  std::vector<InMemoryExecutionSlotV1> slots(count);
  std::vector<Sample> samples(count);
  for (std::size_t i=0;i<count;++i) {
    orders[i]={1,902+i,1,10,7,99,8,contracts::Side::Buy};
    slots[i]={301+i,0,0,902+i,1,802+i,86+i};
  }
  // The last prefill request can trip high water. Its fill still has credit.
  InMemoryExecutionV1 owner(f.scope,count,f.stream,31,f.initial,orders,slots,2*count+5,
      f.strategy,f.reference,MemoryProtectionV1{20241128,prefix-1,low});
  SimulatedCounterV1 empty(scope,count,1,1),venue(scope,count,count,count*5);
  assert(empty.fence_and_close({0,0,1,0,account}));
  assert(owner.start_empty(empty,99)==MemoryRecoveryV1::Ready);
  const auto permit=owner.bind_gateway(venue);
  assert(permit);

  std::binary_semaphore ready{0},measure{0};
  Clock::time_point drained{};
  std::thread storage([&] {
    MemorySidecarV1 writer(path,scope,Mode::CreateNew,{&control,nullptr,Control::sync});
    assert(writer.healthy() && writer.consume_one(owner)==Step::Empty);
    ready.release();
    // Cut batches at the same landmarks for both policies. Mid-sync
    // pauses always affect one record. All other batches use available work.
    std::size_t n=0;
    while (n<2*count) {
      auto end=2*count;
      if (resuming && !n) end=1;
      else if (resuming && n<prefix-low-1) end=prefix-low-1;
      else if (resuming && n==prefix-low-1) end=prefix-low;
      else if (paused && n<prefix-1) end=prefix-1;
      else if (!resuming && n<prefix) end=prefix;
      control.prior_acks=n;
      const auto batch=std::min(limit,end-n);
      const auto step=limit==1 ? writer.consume_one(owner) : writer.consume_batch(owner,batch);
      if (step==Step::Empty) {
        std::this_thread::yield();
        continue;
      }
      assert(step==Step::Stored && owner.delivered()>n && owner.delivered()-n<=batch);
      n=owner.delivered();
      if ((!paused && !resuming && n==prefix) || (resuming && n==prefix-low))
        control.stop();
    }
    drained=Clock::now();
    assert(writer.healthy() && writer.facts().size()==2*count);
  });
  wait(ready);
  std::atomic<std::size_t> offered{},reported{};
  Fact order{},fill{};
  std::thread receiver([&] {
    assert(venue.bind_receiver(permit));
    for (std::size_t i=1;i<=count;++i) {
      if (!polling && i==prior+1) wait(measure);
      while (offered.load(std::memory_order_acquire)!=i) {}
      Fact request{};
      test::count_owner_allocations=true;
      const auto start=Clock::now();
      assert(venue.try_receive(request) && request==order);
      samples[i-1].received=Clock::now();
      fill={0,MemoryRouteKindV1::Fill,request.plan,i,i+1,50000+i,80000+i,0,1,99};
      assert(venue.record(scope,fill));
      samples[i-1].venue=elapsed(start,Clock::now());
      test::count_owner_allocations=false;
      reported.store(i,std::memory_order_release);
    }
    assert(!test::owner_allocations && !test::owner_deallocations);
  });

  auto exchange=[&](std::size_t i) {
    auto quote=f.quote(i);
    // Only fresh books enter the second burst. Never replay a denied decision.
    if (i>prior) {
      quote.exchange_time_ns+=1000;
      quote.receive_time_ns+=1000;
    }
    auto& s=samples[i-1];
    test::count_owner_allocations=true;
    s.start=Clock::now();
    assert(owner.try_route(quote,quote.receive_time_ns+4,order)==Status::HandedOff);
    s.sent=Clock::now();
    if (resuming && i==prior)
      assert(owner.throttled() && owner.pending()==prefix-1 && owner.protected_slots()==4);
    offered.store(i,std::memory_order_release);
    while (reported.load(std::memory_order_acquire)!=i) {}
    const auto received=Clock::now();
    assert(owner.try_report(scope,fill)==Status::ReportApplied);
    s.done=Clock::now();
    test::count_owner_allocations=false;
    s.route=elapsed(s.start,s.sent);
    s.apply=elapsed(received,s.done);
    s.roundtrip=elapsed(s.start,s.done);
    assert(order.plan.order_id==901+i && owner.completed_commands()==i);
  };
  for (std::size_t i=1;i<=prior;++i) exchange(i);
  wait(control.stopped);
  const auto backlog=owner.pending();
  assert(backlog==(resuming ? prefix : paused ? 1U : 0U));
  assert(owner.delivered()==prefix-backlog);
  Ns high_reject{},low_reject{};
  Clock::time_point released{};
  if (resuming) {
    const auto denied=[&] {
      Fact refused{};
      assert(owner.throttled() && !owner.protected_slots() && !owner.reserved_lots().value());
      const auto quote=f.quote(prior+1);
      const auto start=Clock::now();
      assert(owner.try_route(quote,quote.receive_time_ns+4,refused)==Status::Backpressure);
      assert(refused==Fact{} && owner.completed_commands()==prior);
      return elapsed(start,Clock::now());
    };
    high_reject=denied();
    released=Clock::now();
    control.resume.release();
    wait(control.stopped);
    assert(owner.pending()==low+1);
    low_reject=denied();
    control.resume.release();
    wait(control.stopped);
    assert(owner.pending()==low && owner.delivered()==prefix-low);
  }
  assert(!owner.throttled() && !owner.sidecar_failed());
  const auto before=owner.delivered();
  if (!polling) measure.release();
  if (!paused) control.resume.release();
  for (auto i=prior+1;i<=count;++i) exchange(i);
  const auto after=owner.delivered();
  if (paused) {
    assert(before==after && owner.pending()==2*width+1);
    control.resume.release();
  }
  receiver.join();
  storage.join();
  assert(!test::owner_allocations && !test::owner_deallocations);
  assert(owner.retire_gateway() && owner.healthy() && !owner.throttled() &&
         owner.delivered()==2*count && control.syncs>0 && control.syncs<=2*count && !owner.pending() &&
         !owner.sidecar_failed() && !owner.protected_slots() && !owner.reserved_lots().value() &&
         owner.position_lots()==static_cast<std::int64_t>(count) &&
         venue.position_lots()==owner.position_lots() && venue.facts().size()==2*count);
  if (limit==1) assert(control.syncs==2*count);
  if (resuming && limit>1) assert(control.syncs<2*count);
  rusage usage{};
  assert(::getrusage(RUSAGE_SELF,&usage)==0);
  auto peak=static_cast<Ns>(usage.ru_maxrss);
#if defined(__linux__)
  peak*=1024;
#endif
  // Compare every actual gateway record to its reopened data and witness.
  MemorySidecarV1 reopened(path,scope,Mode::RecoverExisting);
  const auto saved=reopened.facts();
  assert(reopened.healthy() && saved.size()==2*count);
  for (std::size_t i=0;i<saved.size();++i) {
    auto expected=venue.facts()[i];
    expected.delivery_sequence=i+1;
    assert(saved[i]==expected);
  }
  if (!report) return;
  const auto& first=samples[prior];
  const auto last=samples.back().done;
  std::printf("mode,limit,receiver,syncs,prior,samples,backlog_before_drain,delivered_start,delivered_end,"
              "reject_high_ns,reject_above_low_ns,release_to_handoff_ns,release_to_receive_ns,burst_ns,"
              "tail_drain_ns,process_peak_rss_bytes,verified_facts\n");
  std::printf("%s,%zu,%s,%zu,%zu,%zu,%zu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%zu\n",
      mode,limit,polling ? "poll" : "wake",control.syncs,prior,width,backlog,
      static_cast<Ns>(before),static_cast<Ns>(after),high_reject,
      low_reject,resuming ? elapsed(released,first.sent) : 0,
      resuming ? elapsed(released,first.received) : 0,elapsed(first.start,last),
      drained>last ? elapsed(last,drained) : 0,peak,saved.size());
  std::puts("quote,route_ns,venue_ns,apply_ns,roundtrip_ns");
  for (std::size_t i=prior;i<count;++i) {
    const auto& s=samples[i];
    std::printf("%zu,%llu,%llu,%llu,%llu\n",i+1,s.route,s.venue,s.apply,s.roundtrip);
  }
}
} // namespace

int main(int argc,char** argv) {
  const bool benchmark=argc==5 && std::string_view(argv[1])=="--benchmark";
  if (!benchmark && argc!=1) return 2;
  char directory[]="/tmp/gtrader-sidecar-flow-XXXXXX";
  assert(::mkdtemp(directory));
  bool ran=false;
  for (auto mode:{"normal","paused","resuming"}) {
    if (benchmark && std::string_view(argv[2])!=mode) continue;
    for (auto limit:{1U,32U}) {
      const auto label=std::to_string(limit);
      if (benchmark && std::string_view(argv[3])!=label) continue;
      for (auto receiver:{"poll","wake"}) {
        if (benchmark && std::string_view(argv[4])!=receiver) continue;
        exercise(std::filesystem::path(directory)/(mode+label+receiver),mode,
                 benchmark ? 2048 : 8,limit,std::string_view(receiver)=="poll",benchmark);
        ran=true;
      }
    }
  }
  std::filesystem::remove_all(directory);
  return ran ? 0 : 2;
}
