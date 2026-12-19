#ifdef NDEBUG
#undef NDEBUG
#endif
#include "in_memory_execution_fixture.hpp"

#include <cassert>
#include <cstdint>
#include <span>
#include <thread>
#include <sys/mman.h>
#include <unistd.h>

namespace gtrader::test {
extern thread_local bool count_owner_allocations;
extern thread_local std::size_t owner_allocations,owner_deallocations,owner_allocated_bytes;
}

namespace {
using namespace gtrader;
using namespace execution_projection;
using Receive=SimulatedCounterV1::Receive;
using Fact=MemoryRouteFactV1;
using Kind=MemoryRouteKindV1;
using Status=InMemoryExecutionStatusV1;
using Word=std::uint64_t;
constexpr MemoryScopeV1 scope{1,10,7,99,31,90,7,42,20241128,300,20,3,7};

Fact request(Word i) {
  const ems::RoutePlanV1 plan{i,i+17,1,10,i+61,1,i+71,7,99,1,i+81,
                              contracts::Side::Buy,100,31};
  return {0,Kind::Submit,plan,i,0,i,0,0,1};
}

Fact fill(const Fact& f,Word seq,Word id) {
  return {0,Kind::Fill,f.plan,f.quote_sequence,seq,id,id,0,f.lots,99};
}

// Make one complete interior page of old, unrelated records inaccessible.
// No allocator metadata or current order resides on this page. This is a
// deterministic scan regression check, independent of wall-clock jitter.
class OldPage {
  std::size_t length_;
  void* address_;
public:
  template<class T>
  explicit OldPage(std::span<const T> rows)
      :length_(static_cast<std::size_t>(::sysconf(_SC_PAGESIZE))) {
    assert(length_ && rows.size_bytes()>4*length_);
    const auto base=reinterpret_cast<std::uintptr_t>(rows.data());
    address_=reinterpret_cast<void*>((base/length_+1)*length_);
    assert(::mprotect(address_,length_,PROT_NONE)==0);
  }
  ~OldPage() { assert(::mprotect(address_,length_,PROT_READ|PROT_WRITE)==0); }
  OldPage(const OldPage&)=delete;
  OldPage& operator=(const OldPage&)=delete;
};

void unrelated_records_are_not_visited() {
  constexpr Word count=2048;
  SimulatedCounterV1 venue(scope,count,count,count*2);
  for (Word i=1;i<count;++i) {
    const auto order=request(i);
    // Deliberately reuse each event number in a different source namespace.
    assert(venue.record(scope,order) && venue.record(scope,fill(order,i+1,i)));
  }
  const auto last=request(count);
  const auto trade=fill(last,count+1,UINT64_MAX);
  auto bad=trade;
  bad.execution_id=1;
  {
    OldPage facts(venue.facts()),orders(venue.orders());
    test::count_owner_allocations=true;
    assert(venue.record(scope,last));
    assert(!venue.record(scope,bad));
    assert(venue.record(scope,trade) && venue.record(scope,trade));
    assert(venue.record(scope,last));
    test::count_owner_allocations=false;
  }
  assert(!test::owner_allocations && !test::owner_deallocations);
  assert(venue.position_lots()==count && !venue.reserved_lots());
  assert(venue.facts().size()==count*2 && venue.orders().size()==count);
  assert(venue.record(scope,request(1)) && venue.record(scope,fill(request(1),2,1)));
  auto conflict=request(1);
  ++conflict.plan.risk_token;
  assert(!venue.record(scope,conflict));
}

void gateway_shares_confirmed_payloads_over_receiver_shutdown() {
  test::MemoryFixture f;
  InMemoryExecutionV1 owner(f.scope,8,f.stream,31,f.initial,f.orders,f.slots,24,
      f.strategy,f.reference,MemoryProtectionV1{20241128});
  SimulatedCounterV1 start(scope,8,1,1);
  assert(start.fence_and_close({0,0,1,0,{1,10,7,99,20241128,31,90,7,42}}));
  assert(owner.start_empty(start,99)==MemoryRecoveryV1::Ready);
  Fact order{},trade{};
  {
    SimulatedCounterV1 venue(scope,8,64,512);
    test::owner_allocated_bytes=0;
    test::count_owner_allocations=true;
    const auto permit=owner.bind_gateway(venue);
    test::count_owner_allocations=false;
    // The new link may allocate a 2N queue, slot references, and control
    // data, but must not allocate another full set of N*(lots+2) payloads.
    assert(permit && test::owner_allocated_bytes<64*6*sizeof(Fact));
    assert(owner.try_route(f.quote(1),105,order)==Status::HandedOff);
    std::thread receiver([&] {
      Fact observed{};
      assert(venue.bind_receiver(permit) && venue.try_receive(106,observed)==Receive::Accepted && observed==order);
      trade=fill(observed,2,1001);
      assert(venue.record(scope,trade));
    });
    receiver.join();
  }
  assert(owner.try_report(scope,trade)==Status::ReportApplied);
  assert(owner.try_report(scope,trade)==Status::Replay);
  assert(owner.position_lots()==4 && owner.try_route(f.quote(2),106,order)==Status::Unavailable);
}

void conflicts_do_not_spend_capacity() {
  SimulatedCounterV1 venue(scope,2,2,3);
  const auto a=request(1),b=request(2);
  assert(venue.record(scope,a));
  for (auto field:{&ems::RoutePlanV1::plan_id,&ems::RoutePlanV1::intent_id,
                   &ems::RoutePlanV1::order_id,&ems::RoutePlanV1::reservation_id,
                   &ems::RoutePlanV1::risk_token}) {
    auto bad=b;
    bad.plan.*field=a.plan.*field;
    assert(!venue.record(scope,bad));
  }
  auto bad=b;
  bad.quote_sequence=a.quote_sequence;
  assert(!venue.record(scope,bad));
  bad=fill(a,2,100);
  ++bad.plan.risk_token;
  assert(!venue.record(scope,bad));
  assert(venue.record(scope,b) && venue.record(scope,fill(a,2,100)));
  assert(venue.reserved_lots()==1 && venue.position_lots()==1);
}

void buffered_reports_and_protected_cancels_use_distinct_identities() {
  test::MemoryFixture f;
  // The slot identity space is neither dense nor sorted.
  f.slots[0].plan_id=UINT64_MAX;
  f.slots[1].plan_id=1;
  InMemoryExecutionV1 owner(f.scope,8,f.stream,31,f.initial,f.orders,f.slots,24,
      f.strategy,f.reference,MemoryProtectionV1{20241128});
  SimulatedCounterV1 start(scope,8,1,1);
  assert(start.fence_and_close({0,0,1,0,{1,10,7,99,20241128,31,90,7,42}}));
  assert(owner.start_empty(start,99)==MemoryRecoveryV1::Ready);
  Fact a{},b{},out{};
  assert(owner.try_route(f.quote(1),105,a)==Status::HandedOff);
  assert(owner.try_route(f.quote(2),106,b)==Status::HandedOff);
  assert(owner.try_cancel(UINT64_MAX,f.slots.back().event_id,out)==Status::Unavailable);
  assert(owner.try_cancel(UINT64_MAX,UINT64_MAX,out)==Status::CancelRequested);
  assert(owner.try_cancel(1,UINT64_MAX,out)==Status::Unavailable && out==Fact{});
  const auto later=fill(b,3,91);
  assert(owner.try_report(scope,later)==Status::ReportBuffered);
  assert(owner.try_report(scope,fill(a,2,UINT64_MAX))==Status::ReportApplied);
  assert(owner.try_apply_buffered()==Status::ReportApplied);
  assert(owner.try_report(scope,later)==Status::Replay);
  assert(owner.position_lots()==8 && !owner.reserved_lots().value());
}
} // namespace

int main() {
  conflicts_do_not_spend_capacity();
  buffered_reports_and_protected_cancels_use_distinct_identities();
  unrelated_records_are_not_visited();
  gateway_shares_confirmed_payloads_over_receiver_shutdown();
}
