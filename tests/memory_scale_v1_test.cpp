#ifdef NDEBUG
#undef NDEBUG
#endif
#include "in_memory_execution_fixture.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <string_view>
#include <thread>
#include <vector>

namespace gtrader::test {
extern thread_local bool count_owner_allocations;
extern thread_local std::size_t owner_allocations,owner_deallocations,owner_allocated_bytes;
}

namespace {
using namespace gtrader;
using namespace execution_projection;
using Word=std::uint64_t;
using Clock=std::chrono::steady_clock;
using Fact=MemoryRouteFactV1;
using Status=InMemoryExecutionStatusV1;
constexpr MemoryScopeV1 scope{1,10,7,99,31,90,7,42,20241128,300,20,3,7};

struct Sample {
  Word route{},receive_and_record{},apply{},round_trip{};
  Clock::time_point start,done;
};

Word elapsed(Clock::time_point a,Clock::time_point b) {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(b-a).count();
}

// The only waits are in the test driver between calls. The round trip includes
// this coordination, individual stage times do not. No sidecar is scheduled.
void exercise(std::size_t count,std::size_t width) {
  test::MemoryFixture f;
  f.strategy.lots=1;
  f.strategy.max_sequence=count+1;
  std::vector<oms::Order> orders(count);
  std::vector<InMemoryExecutionSlotV1> slots(count);
  std::vector<Sample> times(count);
  for (std::size_t i=0;i<count;++i) {
    orders[i]={1,902+i,1,10,7,99,8,contracts::Side::Buy};
    slots[i]={301+i,0,0,902+i,1,802+i,86+i};
  }
  test::count_owner_allocations=true;
  InMemoryExecutionV1 owner(f.scope,count,f.stream,31,f.initial,orders,slots,count*2+5,
      f.strategy,f.reference,MemoryProtectionV1{20241128});
  SimulatedCounterV1 empty(scope,count,1,1),venue(scope,count,count,count*5);
  assert(empty.fence_and_close({0,0,1,0,{1,10,7,99,20241128,31,90,7,42}}));
  assert(owner.start_empty(empty,99)==MemoryRecoveryV1::Ready);
  const auto permit=owner.bind_gateway(venue);
  assert(permit);
  test::count_owner_allocations=false;
  const auto setup_bytes=test::owner_allocated_bytes;
  test::owner_allocations=test::owner_deallocations=0;
  std::atomic<Word> offered{},reported{};
  Fact order{},trade{};
  std::thread receiver([&] {
    assert(venue.bind_receiver(permit));
    test::count_owner_allocations=true;
    for (Word i=1;i<=count;++i) {
      while (offered.load(std::memory_order_acquire)!=i) {}
      Fact request{};
      const auto start=Clock::now();
      assert(venue.try_receive(request) && request==order);
      trade={0,MemoryRouteKindV1::Fill,request.plan,i,i+1,50000+i,80000+i,0,1,99};
      assert(venue.record(scope,trade));
      times[i-1].receive_and_record=elapsed(start,Clock::now());
      reported.store(i,std::memory_order_release);
    }
    test::count_owner_allocations=false;
    assert(!test::owner_allocations && !test::owner_deallocations);
  });
  test::count_owner_allocations=true;
  for (Word i=1;i<=count;++i) {
    const auto book=f.quote(i);
    const auto start=Clock::now();
    assert(owner.try_route(book,104+i,order)==Status::HandedOff);
    const auto sent=Clock::now();
    offered.store(i,std::memory_order_release);
    while (reported.load(std::memory_order_acquire)!=i) {}
    const auto received=Clock::now();
    assert(owner.try_report(scope,trade)==Status::ReportApplied);
    const auto done=Clock::now();
    auto& sample=times[i-1];
    sample.route=elapsed(start,sent);
    sample.apply=elapsed(received,done);
    sample.round_trip=elapsed(start,done);
    sample.start=start;
    sample.done=done;
    assert(order.plan.order_id==901+i && owner.completed_commands()==i &&
           !owner.delivered() && owner.position_lots()==static_cast<std::int64_t>(i));
  }
  test::count_owner_allocations=false;
  assert(!test::owner_allocations && !test::owner_deallocations);
  receiver.join();
  assert(owner.retire_gateway() && !owner.reserved_lots().value() &&
         venue.position_lots()==owner.position_lots() && !venue.reserved_lots() &&
         venue.facts().size()==count*2 && owner.pending()==count*2 && owner.healthy());
  assert(owner.try_report(scope,venue.facts()[1])==Status::Replay);
  assert(owner.try_report(scope,trade)==Status::Replay);
  assert(owner.completed_commands()==count);
  std::puts("prior_orders,samples,stage,p50_ns,p99_ns,p999_ns,max_ns,mean_ns,"
            "completed_per_wall_second,setup_new_bytes");
  for (const auto offset:{width/8,count/2,count-width}) {
    assert(offset+width<=count);
    const auto duration=elapsed(times[offset].start,times[offset+width-1].done);
    assert(duration);
    const auto emit=[&](const char* tag,Word Sample::*field) {
      std::vector<Word> sorted;
      Word sum=0;
      for (auto i=offset;i<offset+width;++i) {
        const auto value=times[i].*field;
        sorted.push_back(value);
        sum+=value;
      }
      std::ranges::sort(sorted);
      const auto percentile=[&](std::size_t p) {
        return static_cast<unsigned long long>(sorted[(width*p+999)/1000-1]);
      };
      std::printf("%zu,%zu,%s,%llu,%llu,%llu,%llu,%.1f,%.1f,%zu\n",offset,width,tag,
          percentile(500),percentile(990),percentile(999),percentile(1000),
          static_cast<double>(sum)/width,1e9*width/duration,setup_bytes);
    };
    emit("route",&Sample::route);
    emit("receive_and_record",&Sample::receive_and_record);
    emit("apply",&Sample::apply);
    emit("round_trip",&Sample::round_trip);
  }
}
} // namespace

int main(int argc,char** argv) {
  if (argc==1) exercise(1024,128);
  else if (argc==2 && std::string_view(argv[1])=="--benchmark") exercise(16384,2048);
  else return 2;
}
