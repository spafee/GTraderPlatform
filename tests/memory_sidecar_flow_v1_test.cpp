#ifdef NDEBUG
#undef NDEBUG
#endif
#include "in_memory_execution_fixture.hpp"
#include <gtrader/execution_projection/async_memory_writer_v1.hpp>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <sys/wait.h>
#include <type_traits>
#include <charconv>
#ifdef __APPLE__
#include <pthread/qos.h>
#endif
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
using Receive=SimulatedCounterV1::Receive;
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

InMemoryExecutionV1 make_owner(test::MemoryFixture& f,std::size_t count,
    std::size_t capacity,std::size_t high,std::size_t low,bool continuous=false) {
  f.strategy.lots=1;
  f.strategy.max_sequence=count+1;
  std::vector<oms::Order> orders(count);
  std::vector<InMemoryExecutionSlotV1> slots(count);
  for (std::size_t i=0;i<count;++i) {
    orders[i]={1,902+i,1,10,7,99,8,contracts::Side::Buy};
    slots[i]={301+i,0,0,902+i,1,802+i,86+i};
  }
  MemoryProtectionV1 policy{20241128,high,low};
  policy.storage_control=!continuous;
  policy.consume_throttled_quotes=continuous;
  return InMemoryExecutionV1(f.scope,count,f.stream,31,f.initial,orders,slots,capacity,
      f.strategy,f.reference,policy);
}

void verify(const std::filesystem::path& path,const SimulatedCounterV1& venue,std::size_t count) {
  MemorySidecarV1 reopened(path,scope,Mode::RecoverExisting);
  const auto saved=reopened.facts();
  assert(reopened.healthy() && saved.size()==2*count && venue.facts().size()==saved.size());
  for (std::size_t i=0;i<saved.size();++i) {
    auto expected=venue.facts()[i];
    expected.delivery_sequence=i+1;
    assert(saved[i]==expected);
  }
}

void exercise(const std::filesystem::path& path,const char* mode,std::size_t width,
              std::size_t limit,bool polling,bool report) {
  const auto prior=7*width, count=prior+width, prefix=2*prior, low=2*width;
  Control control{mode,prefix,low};
  const bool resuming=control.mode=="resuming",paused=control.mode=="paused";
  test::MemoryFixture f;
  std::vector<Sample> samples(count);
  // The last prefill request can trip high water. Its fill still has credit.
  auto owner=make_owner(f,count,2*count+5,prefix-1,low);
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
    test::count_owner_allocations=true;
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
    test::count_owner_allocations=false;
    assert(!test::owner_allocations);
    assert(!test::owner_deallocations);
    assert(writer.healthy() && owner.delivered()==2*count);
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
      const auto received=105+i+(i>prior ? 1000 : 0);
      assert(venue.try_receive(received,request)==Receive::Accepted && request==order);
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
  verify(path,venue,count);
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
      drained>last ? elapsed(last,drained) : 0,peak,2*count);
  std::puts("quote,route_ns,venue_ns,apply_ns,roundtrip_ns");
  for (std::size_t i=prior;i<count;++i) {
    const auto& s=samples[i];
    std::printf("%zu,%llu,%llu,%llu,%llu\n",i+1,s.route,s.venue,s.apply,s.roundtrip);
  }
}

// The test executable alone wraps the two real syncs. No callback or clock
// is added to the owner, receiver, sidecar library or installed Runtime.
struct Batch {
  std::size_t first{},last{};
  Clock::time_point begin{},end{};
  struct Sync {
    int fd{-1};
    Clock::time_point begin{},end{};
  } head,data;
};
thread_local Batch* observing{};

#ifdef GTRADER_TRACE_SIDECAR_SYNC
extern "C" int __real_fsync(int);
extern "C" int __wrap_fsync(int fd) {
  if (!observing) return __real_fsync(fd);
  auto& call=observing->head.fd<0 ? observing->head : observing->data;
  assert(call.fd<0);
  call.fd=fd;
  call.begin=Clock::now();
  const int result=__real_fsync(fd);
  call.end=Clock::now();
  return result;
}
#endif

// Inject a single interruption on the storage thread before the data sync.
// The schedule on the independent driver never waits for a storage phase.
struct Interval {
  Clock::time_point begin{},sync{},returned{},end{};
};
struct Interruption {
  unsigned milliseconds{};
  std::size_t after{24000};
  std::size_t syncs{},prior{};
  Clock::time_point begin{},end{},drained{};
  // The test driver brackets its samples using the writer's phase. Odd
  // means data sync returned, even means all acknowledgements are visible.
  // Comparing clocks across cores cannot establish this ordering.
  std::atomic<std::size_t> phase{};
  Interval* timing{};
  static int sync(void* context,int fd) noexcept {
    auto& c=*static_cast<Interruption*>(context);
    ++c.syncs;
    if (observing) assert(observing->head.fd>=0 && observing->head.fd!=fd && observing->data.fd<0);
    if (c.milliseconds && c.prior>=c.after && c.begin==Clock::time_point{}) {
      c.begin=Clock::now();
      std::this_thread::sleep_for(std::chrono::milliseconds(c.milliseconds));
      c.end=Clock::now();
    }
    if (c.timing) c.timing->sync=Clock::now();
    const int result=::fsync(fd);
    if (c.timing) c.timing->returned=Clock::now();
    if (observing) {
      assert(observing->data.fd==fd && result==0);
      c.phase.store(2*c.syncs-1,std::memory_order_release);
    }
    return result;
  }
};

struct Pulse {
  Ns due{},start{},done{},oldest{};
  std::size_t accepted{},delivered{},pending{},credits{},free{};
  Ns route_end{},report_begin{},report_end{};
  std::size_t free_before{},free_after{},ack_before{},ack_after{};
};

constexpr std::size_t crash_orders=65536;
enum class Schedule { Immediate, Default, Utility };
// An opt-in capacity measurement. No elapsed-time threshold in unit tests.
void paced(const std::filesystem::path& path,std::string_view mode,bool trace,
           std::size_t high,Ns interval,bool extended,bool pressure,int crash_fd=-1,Schedule schedule=Schedule::Immediate,
           std::size_t missing_tail=1024) {
  const bool tail=mode=="tail";
  const std::size_t count=tail ? 512 : extended ? crash_orders : 48000,low=1024;
  assert(crash_fd<0 || (missing_tail && missing_tail<=2*count));
  Interruption pause{mode=="second" ? 1000U : mode=="overload" ? 600U :
                     mode=="pause" || tail ? 100U : 0U,tail ? 2*count-1 : 24000};
  test::MemoryFixture f;
  auto owner=make_owner(f,count,high+4,high,low,true);
  const auto capacity=owner.storage_capacity();
  assert(capacity==std::max<std::size_t>(high+4,5*count));
  SimulatedCounterV1 empty(scope,count,1,1),venue(scope,count,count,count*5);
  assert(empty.fence_and_close({0,0,1,0,account}));
  assert(owner.start_empty(empty,99)==MemoryRecoveryV1::Ready);
  const auto permit=owner.bind_gateway(venue);
  assert(permit);
  std::vector<Pulse> samples(count);
  std::counting_semaphore<2> release{0};
  // One scratch slot for empty polls after the final acknowledgement.
  std::vector<Batch> batches(trace ? 2*count+1 : 0);
  std::vector<Interval> timings(schedule!=Schedule::Immediate ? 2*count+1 : 0);
  std::vector<Ns> starts(count);
  std::binary_semaphore ready{0},bound{0};
  std::atomic<bool> finished{};
  std::thread storage([&] {
#ifdef __APPLE__
    if (schedule==Schedule::Utility) {
      assert(::pthread_set_qos_class_self_np(QOS_CLASS_UTILITY,0)==0);
      assert(::qos_class_self()==QOS_CLASS_UTILITY);
    }
#endif
    MemorySidecarV1 writer(path,scope,Mode::CreateNew,{&pause,nullptr,Interruption::sync});
    assert(writer.healthy() && writer.consume_one(owner)==Step::Empty);
    ready.release();
    if (schedule!=Schedule::Immediate) release.acquire();
    test::count_owner_allocations=true;
    while (!finished.load() || owner.pending()) {
      // In the short control, put the last fact in a batch of its own.
      auto limit=MemorySidecarV1::max_batch;
      if (crash_fd>=0) {
        const auto stop=2*count-missing_tail;
        if (pause.prior==stop) for (;;) ::pause();
        limit=std::min(limit,stop-pause.prior);
      }
      if (tail && pause.prior<pause.after) limit=std::min(limit,pause.after-pause.prior);
      if (trace) {
        observing=&batches[pause.syncs];
        observing->begin=Clock::now();
      }
      if (!timings.empty()) {
        pause.timing=&timings[pause.syncs];
        pause.timing->begin=Clock::now();
      }
      const auto step=writer.consume_batch(owner,limit);
      if (pause.timing && step==Step::Stored) pause.timing->end=Clock::now();
      if (trace) {
        if (step==Step::Stored) {
          pause.phase.store(2*pause.syncs,std::memory_order_release);
          observing->end=Clock::now();
          observing->first=pause.prior+1;
          observing->last=owner.delivered();
          assert(observing->head.fd>=0 && observing->data.fd>=0 &&
                 observing->head.fd==batches.front().head.fd &&
                 observing->data.fd==batches.front().data.fd);
        } else assert(observing->head.fd<0);
        observing=nullptr;
      }
      if (step==Step::Empty) {
        std::this_thread::yield();
        continue;
      }
      assert(step==Step::Stored && owner.delivered()>pause.prior);
      pause.prior=owner.delivered();
      pause.drained=trace ? batches[pause.syncs-1].end : Clock::now();
    }
    test::count_owner_allocations=false;
    assert(!test::owner_allocations && !test::owner_deallocations && writer.healthy());
  });
  Fact order{},fill{};
  std::atomic<std::size_t> offered{},reported{};
  Ns receive_ns{}; // Published with offered. Only requests advance the order sequence.
  std::thread receiver([&] {
    assert(venue.bind_receiver(permit));
    bound.release();
    if (schedule!=Schedule::Immediate) release.acquire();
    test::count_owner_allocations=true;
    for (std::size_t i=1;;++i) {
      while (offered.load()<i) {}
      if (offered.load()>count) break;
      Fact request{};
      assert(venue.try_receive(receive_ns,request)==Receive::Accepted && request==order);
      fill={0,MemoryRouteKindV1::Fill,request.plan,request.quote_sequence,i+1,1000000+i,2000000+i,0,1,99};
      assert(venue.record(scope,fill));
      reported.store(i);
    }
    test::count_owner_allocations=false;
    assert(!test::owner_allocations && !test::owner_deallocations);
  });
  wait(ready);
  wait(bound);
  std::size_t accepted=0;
  if (schedule!=Schedule::Immediate) {
    std::fputs("ready\n",stderr);
    std::fflush(stderr);
    assert(std::getchar()=='G');
    release.release(2);
  }
  const auto start=Clock::now();
  Ns due=0;
  for (std::size_t i=0;i<count;++i) {
    auto& p=samples[i];
    if (i) due+=mode=="burst" && i>=12000 && i<16000 ? interval/10 : interval;
    p.due=due;
    std::this_thread::sleep_until(start+std::chrono::nanoseconds(due));
    // Every pulse must be admitted even when the writer is stalled.
    auto quote=f.quote(i+1);
    quote.exchange_time_ns=100+10*i;
    quote.receive_time_ns=quote.exchange_time_ns+1;
    p.start=elapsed(start,Clock::now());
    test::count_owner_allocations=true;
    const auto status=owner.try_route(quote,quote.receive_time_ns+4,order);
    if (trace) p.route_end=elapsed(start,Clock::now());
    p.credits=owner.protected_slots();
    if (trace) p.free_before=pause.phase.load(std::memory_order_acquire);
    const auto depth=owner.queued();
    if (trace) p.free_after=pause.phase.load(std::memory_order_acquire);
    assert(depth+p.credits<=capacity);
    p.free=capacity-depth-p.credits;
    assert(status==Status::HandedOff && !owner.throttled());
    assert(p.credits==4 && order.quote_sequence==i+1 && order.plan.order_id==902+accepted);
    starts[accepted++]=p.start;
    receive_ns=quote.receive_time_ns+5;
    offered.store(accepted);
    while (reported.load()!=accepted) {}
    if (trace) p.report_begin=elapsed(start,Clock::now());
    assert(owner.try_report(scope,fill)==Status::ReportApplied);
    if (trace) p.report_end=elapsed(start,Clock::now());
    test::count_owner_allocations=false;
    assert(!owner.protected_slots() && owner.completed_commands()==accepted &&
           owner.remaining_quote_capacity()==count-i);
    p.accepted=accepted;
    if (trace) p.ack_before=pause.phase.load(std::memory_order_acquire);
    p.delivered=owner.delivered();
    if (trace) p.ack_after=pause.phase.load(std::memory_order_acquire);
    p.done=elapsed(start,Clock::now());
    assert(p.delivered<=2*accepted);
    p.pending=2*accepted-p.delivered;
    if (p.pending) p.oldest=p.done-starts[p.delivered/2];
  }
  finished.store(true);
  offered.store(count+1);
  receiver.join();
  if (crash_fd>=0) {
    assert(accepted==count && venue.facts().size()==2*count);
    std::fprintf(stderr,"slot_load start_ns=%llu last_ns=%llu pending=%zu\n",
                 elapsed(Clock::time_point{},start),samples.back().done,owner.pending());
    auto next=f.quote(count+1);
    next.exchange_time_ns=100+10*count;
    next.receive_time_ns=next.exchange_time_ns+1;
    assert(owner.try_route(next,next.receive_time_ns+4,order)==Status::SlotsExhausted && order==Fact{});
    while (owner.delivered()<2*count-missing_tail) std::this_thread::yield();
    assert(owner.pending()==missing_tail && owner.position_lots()==static_cast<std::int64_t>(count));
    static_assert(std::is_trivially_copyable_v<Fact>);
    auto* data=reinterpret_cast<const char*>(venue.facts().data());
    auto left=venue.facts().size_bytes();
    while (left) {
      const auto n=::write(crash_fd,data,left);
      if (n<0 && errno==EINTR) continue;
      assert(n>0);
      data+=n;
      left-=n;
    }
    for (;;) ::pause();
  }
  storage.join();
  const auto joined=Clock::now();
  assert(!trace || pause.phase.load()==2*pause.syncs);
  assert(!test::owner_allocations && !test::owner_deallocations);
  assert(!pause.milliseconds || pause.begin!=Clock::time_point{});
  assert(owner.retire_gateway() && owner.healthy() && !owner.sidecar_failed() &&
         !owner.pending() && !owner.throttled() && !owner.reserved_lots().value() &&
         owner.delivered()==2*accepted && pause.prior==2*accepted && pause.syncs &&
         owner.position_lots()==static_cast<std::int64_t>(accepted) &&
         venue.position_lots()==owner.position_lots());
  const auto reopen_start=Clock::now();
  verify(path,venue,accepted);
  if (pressure) {
    std::fprintf(stderr,"reopen_and_compare_ns=%llu\n",elapsed(reopen_start,Clock::now()));
    std::fprintf(stderr,"pressure_start_ns=%llu\n",elapsed(Clock::time_point{},start));
  }
  if (!timings.empty()) {
    // Attribute samples by observed wall clock only. Pre-sync includes
    // witness writes, verification and any scheduling delay within the call.
    Ns max_pre=0,max_sync=0,max_post=0,max_gap=0,slow_pre=0,slow_sync=0,slow_post=0;
    for (std::size_t i=0;i<pause.syncs;++i) {
      const auto& b=timings[i];
      assert(b.begin<=b.sync && b.sync<=b.returned && b.returned<=b.end);
      const auto pre=elapsed(b.begin,b.sync),sync=elapsed(b.sync,b.returned),
                 post=elapsed(b.returned,b.end);
      max_pre=std::max(max_pre,pre);
      max_sync=std::max(max_sync,sync);
      max_post=std::max(max_post,post);
      if (pre>=2000000) slow_pre+=pre;
      if (sync>=2000000) slow_sync+=sync;
      if (post>=2000000) slow_post+=post;
      if (i) max_gap=std::max(max_gap,elapsed(timings[i-1].end,b.begin));
    }
    std::size_t i=0;
    Ns pre=0,sync=0,post=0,gap=0,max_lag=0;
    for (const auto& p:samples) {
      if (p.start>p.due) max_lag=std::max(max_lag,p.start-p.due);
      if (p.credits) continue;
      const auto at=start+std::chrono::nanoseconds(p.start);
      while (i<pause.syncs && timings[i].end<=at) ++i;
      if (i==pause.syncs || at<timings[i].begin) ++gap;
      else if (at<timings[i].sync) ++pre;
      else if (at<timings[i].returned) ++sync;
      else ++post;
    }
    assert(pre+sync+post+gap==count-accepted);
    std::fprintf(stderr,"max_pre=%llu\nmax_sync=%llu\nmax_post=%llu\nmax_gap=%llu\n"
        "slow_pre=%llu\nslow_sync=%llu\nslow_post=%llu\nmax_lag=%llu\n"
        "reject_pre=%llu\nreject_sync=%llu\nreject_post=%llu\nreject_gap=%llu\n",
        max_pre,max_sync,max_post,max_gap,slow_pre,slow_sync,slow_post,max_lag,pre,sync,post,gap);
  }
  const auto bytes=std::filesystem::file_size(path)+std::filesystem::file_size(path.string()+".head");
  assert(bytes==324+236*2*accepted);
  std::printf("mode,interval_ns,pause_begin_ns,pause_end_ns,capacity,high,low,syncs,verified_facts,bytes,drained_ns%s\n",
              trace ? ",joined_ns" : "");
  std::printf("%s,%llu,%llu,%llu,%zu,%zu,%zu,%zu,%zu,%llu,%llu",mode.data(),interval,
      pause.milliseconds ? elapsed(start,pause.begin) : 0,
      pause.milliseconds ? elapsed(start,pause.end) : 0,capacity,high,low,pause.syncs,
      2*accepted,static_cast<Ns>(bytes),elapsed(start,pause.drained));
  if (trace) std::printf(",%llu",elapsed(start,joined));
  std::putchar('\n');
  std::printf("tick,due_ns,start_ns,done_ns,accepted,delivered,pending,credits,free,oldest_ns%s\n",
              trace ? ",route_end_ns,report_begin_ns,report_end_ns,free_before,free_after,ack_before,ack_after" : "");
  for (std::size_t i=0;i<count;++i) {
    const auto& p=samples[i];
    std::printf("%zu,%llu,%llu,%llu,%zu,%zu,%zu,%zu,%zu,%llu",i+1,p.due,p.start,p.done,
        p.accepted,p.delivered,p.pending,p.credits,p.free,p.oldest);
    if (trace) std::printf(",%llu,%llu,%llu,%zu,%zu,%zu,%zu",p.route_end,p.report_begin,p.report_end,
                           p.free_before,p.free_after,p.ack_before,p.ack_after);
    std::putchar('\n');
  }
  if (!trace) return;
  std::puts("first,last,begin_ns,head_begin_ns,head_end_ns,data_begin_ns,data_end_ns,end_ns");
  for (std::size_t i=0;i<pause.syncs;++i) {
    const auto& b=batches[i];
    // An empty poll can enter just before the test driver starts.
    std::printf("%zu,%zu,%llu,%llu,%llu,%llu,%llu,%llu\n",b.first,b.last,
        elapsed(start,std::max(start,b.begin)),elapsed(start,b.head.begin),elapsed(start,b.head.end),
        elapsed(start,b.data.begin),elapsed(start,b.data.end),elapsed(start,b.end));
  }
}
// Same-binary offline control. The parent keeps a separate copy of the
// simulated venue stream before killing the sender. No production authority.
void slot_crash(const std::filesystem::path& path,std::size_t missing_tail,bool twice) {
  // Isolate slot exhaustion from backlog rejection, even if the host
  // suspends the writer for the entire offer window.
  constexpr std::size_t count=crash_orders,high=2*count;
  int channel[2]{};
  assert(::pipe(channel)==0);
  const auto pid=::fork();
  assert(pid>=0);
  if (!pid) {
    ::close(channel[0]);
    ::alarm(60);
    paced(path,"normal",false,high,20000,true,false,channel[1],Schedule::Immediate,missing_tail);
    ::_exit(1);
  }
  ::close(channel[1]);
  std::vector<Fact> history(2*count);
  auto* bytes=reinterpret_cast<char*>(history.data());
  std::size_t left=history.size()*sizeof(Fact);
  while (left) {
    const auto n=::read(channel[0],bytes,left);
    if (n<0 && errno==EINTR) continue;
    if (n<=0) break;
    bytes+=n;
    left-=n;
  }
  ::close(channel[0]);
  const auto start=Clock::now();
  const int killed=::kill(pid,SIGKILL);
  int status{};
  pid_t reaped{};
  do { reaped=::waitpid(pid,&status,0); } while (reaped<0 && errno==EINTR);
  assert(reaped==pid);
  assert(!left && !killed && WIFSIGNALED(status) && WTERMSIG(status)==SIGKILL);
  const auto stopped=Clock::now();
  // Start each recovery from the independent venue copy. The first restorer
  // dies after committing an order but before its fill, without closing the log.
  constexpr std::size_t first_prefix=count-1;
  bool interrupt=false;
  if (twice) {
    assert(missing_tail==2*count);
    const auto restorer=::fork();
    assert(restorer>=0);
    if (!restorer) {
      ::alarm(60);
      interrupt=true;
    } else {
      do { reaped=::waitpid(restorer,&status,0); } while (reaped<0 && errno==EINTR);
      assert(reaped==restorer && WIFSIGNALED(status) && WTERMSIG(status)==SIGKILL);
      missing_tail-=first_prefix;
    }
  }
  test::MemoryFixture f;
  auto next=make_owner(f,count,high+4,high,1024,true);
  SimulatedCounterV1 evidence(scope,count,count,2*count);
  std::vector<CounterOrderQueryV1> rows;
  rows.reserve(count);
  for (std::size_t i=0;i<count;++i) {
    assert(evidence.record(scope,history[2*i]));
    assert(evidence.record(scope,history[2*i+1]));
    rows.push_back({902+i,contracts::Side::Buy,100,1,1,0,CounterOrderStatusV1::Filled});
  }
  constexpr auto barrier=101+10*(count-1);
  const auto reopened=[&] {
    MemorySidecarV1 store(path,scope,Mode::RecoverExisting);
    assert(store.healthy() && store.facts().size()==2*count-missing_tail);
    assert(store.restore_owner(next,evidence,barrier,count)==MemoryRecoveryV1::Incomplete);
    const CounterCoverageV1 cut{count,2*count,count+1,count,account};
    assert(!evidence.fence_and_close(cut,std::span(rows).first(count-1)));
    assert(evidence.fence_and_close(cut,rows));
    const auto ready=Clock::now();
    assert(store.restore_owner(next,evidence,barrier,count)==MemoryRecoveryV1::Ready);
    return ready;
  }();
  assert(next.position_lots()==count && next.reserved_lots()==0 &&
         next.pending()==missing_tail && next.delivered()==2*count-missing_tail);
  assert(next.try_report(scope,history.back())==Status::Replay && next.position_lots()==count);
  auto quote=f.quote(count+1);
  quote.exchange_time_ns=barrier+1;
  quote.receive_time_ns=barrier+2;
  Fact extra{};
  assert(next.try_route(quote,barrier+4,extra)==Status::SlotsExhausted && extra==Fact{});
  const auto rebuilt=Clock::now();
  if (interrupt) {
    std::thread interrupted([&] {
      MemorySidecarV1 log(path,scope,Mode::RecoverExisting);
      while (next.delivered()<first_prefix)
        assert(log.consume_batch(next,std::min<std::size_t>(MemorySidecarV1::max_batch,
                                               first_prefix-next.delivered()))==Step::Stored);
      assert(log.healthy() && next.delivered()==first_prefix);
      assert(::kill(::getpid(),SIGKILL)==0);
      for (;;) ::pause();
    });
    interrupted.join();
  }
  AsyncMemoryWriterV1 writer(next,path,Mode::RecoverExisting);
  const auto deadline=Clock::now()+std::chrono::seconds(60);
  while (next.pending() && Clock::now()<deadline &&
         writer.state()!=AsyncMemoryWriterV1::State::Failed)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  assert(next.delivered()==2*count && !next.pending() && !next.throttled());
  assert(next.try_route(quote,barrier+4,extra)==Status::SlotsExhausted && extra==Fact{});
  assert(writer.finish());
  const auto caught_up=Clock::now();
  verify(path,evidence,count);
  std::printf("fault_ns=%llu slots=%zu tail=%zu stopped_ns=%llu evidence_ns=%llu rebuilt_ns=%llu caught_up_ns=%llu verified_ns=%llu\n",
              elapsed(Clock::time_point{},start),count,missing_tail,elapsed(start,stopped),elapsed(start,reopened),
              elapsed(start,rebuilt),elapsed(start,caught_up),elapsed(start,Clock::now()));
}
} // namespace

int main(int argc,char** argv) {
  const bool benchmark=argc==5 && std::string_view(argv[1])=="--benchmark";
  bool trace=false;
  std::size_t high=4095;
  Ns interval=125000;
  Schedule schedule=Schedule::Immediate;
  if (argc==5 && std::string_view(argv[1])=="--steady") schedule=Schedule::Default;
#ifdef __APPLE__
  if (argc==5 && std::string_view(argv[1])=="--steady-utility") schedule=Schedule::Utility;
#endif
  const bool extended=schedule!=Schedule::Immediate ||
      (argc==5 && std::string_view(argv[1])=="--pressure-long");
  const bool pressure=extended || (argc==5 && std::string_view(argv[1])=="--pressure");
  if (pressure) {
    const std::string_view scenario=argv[2];
    if (scenario!="normal" && (extended || (scenario!="pause" && scenario!="overload"))) return 2;
  }
#ifdef GTRADER_TRACE_SIDECAR_SYNC
  trace=argc==5 && std::string_view(argv[1])=="--sync-trace";
#endif
  if (pressure || trace) {
    const auto number=[](std::string_view value,auto& out) {
      const auto end=value.data()+value.size();
      const auto [p,err]=std::from_chars(value.data(),end,out);
      return err==std::errc{} && p==end;
    };
    if (!number(argv[3],high) || !number(argv[4],interval) ||
        (high!=4095 && high!=12287 && high!=24575) ||
        (pressure ? (interval<2000 || interval>125000 ||
                     (std::string_view(argv[2])!="normal" && interval<20000))
                  : (interval!=80000 && interval!=100000 && interval!=125000)) ||
        (std::string_view(argv[2])=="tail" && (high!=4095 || interval!=125000))) return 2;
  }
  const bool stream=pressure || trace || (argc==3 && std::string_view(argv[1])=="--paced");
  const bool crash=argc==2 && std::string_view(argv[1])=="--slot-crash";
  const bool unwritten=argc==2 && std::string_view(argv[1])=="--slot-crash-unwritten";
  const bool twice=argc==2 && std::string_view(argv[1])=="--slot-crash-twice";
  if (!twice && !crash && !unwritten && !benchmark && !stream && argc!=1) return 2;
  char directory[]="/tmp/gtrader-sidecar-flow-XXXXXX";
  assert(::mkdtemp(directory));
  bool ran=false;
  if (crash || unwritten || twice) {
    // Even with no stored facts, the independent venue must account for every order.
    slot_crash(std::filesystem::path(directory)/"fault",crash ? 1024 : 2*crash_orders,twice);
    ran=true;
  } else if (stream) {
    for (auto mode:{"normal","pause","overload","burst","second","tail"}) {
      if (std::string_view(argv[2])!=mode) continue;
      if (!trace && (std::string_view(mode)=="tail" || std::string_view(mode)=="second")) continue;
      paced(std::filesystem::path(directory)/mode,mode,trace,high,interval,extended,pressure,-1,schedule);
      ran=true;
    }
  } else for (auto mode:{"normal","paused","resuming"}) {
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
