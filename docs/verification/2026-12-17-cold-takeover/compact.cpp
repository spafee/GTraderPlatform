#ifdef NDEBUG
#undef NDEBUG
#endif
#include "in_memory_execution_fixture.hpp"
#include <gtrader/execution_projection/counter_recovery_v1.hpp>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <thread>

namespace gtrader::test {
extern thread_local bool count_owner_allocations;
extern thread_local std::size_t owner_allocations,owner_deallocations,owner_allocated_bytes;
}
using namespace gtrader;
using namespace execution_projection;
using W=std::uint64_t;
using Clock=std::chrono::steady_clock;
void count(bool active) {
  if (active) test::owner_allocations=test::owner_deallocations=test::owner_allocated_bytes=0;
  test::count_owner_allocations=active;
}
void run(W n,bool compact,int trial) {
  const W capacity=n+1;
  test::MemoryFixture f;
  f.strategy.max_sequence=capacity+1;
  f.strategy.lots=1;
  const auto side=contracts::Side::Buy;
  const MemoryScopeV1 scope{1,10,7,99,31,90,7,42,20241128,300,20,3,7};
  const CounterReferenceRangeV1 range{scope,5,100000000000ULL,capacity,capacity+1,100000,902,1,802,86};
  std::vector<oms::Order> orders(capacity);
  std::vector<InMemoryExecutionSlotV1> slots(capacity);
  for (W i=0;i<capacity;++i) {
    orders[i]={1,902+i,1,10,7,99,8,side};
    slots[i]={100000+i,0,0,902+i,1,802+i,86+i};
  }
  assert(range.matches(scope,5,f.strategy.max_sequence,slots));
  CounterAuthorityV1 a;
  a.scope=scope;
  a.strategy=f.strategy;
  a.account={"sim","account","unit","exchange","contract","cash","USD","futures",20241128};
  a.reference=f.reference;
  a.retired_epoch=42;
  a.exclusive_epoch=43;
  a.config_version=5;
  a.parent_orders=a.unsettled_adjustments=a.missing_originals=0;
  a.old_sender_isolated=a.exclusive=a.final_cut=a.zero_opening=true;
  a.cut=204;
  a.last_quote=n;
  a.quote_barrier=n+100;
  a.query_requests={11,12,13,14};
  a.request_count=a.order_count=n;
  a.trade_count=n/2;
  a.max_lots=capacity;
  a.margin_per_lot=10;
  a.fee_per_lot=1;
  a.opening_balance=11*n+44;
  a.login={21,52,20241128,"sim",std::to_string(range.first_ref+(n-1)*(capacity+1))};
  count(true);
  if (compact) {
    a.numbered.emplace().range=range;
    a.numbered->sources.push_back({3,7,{}});
    a.numbered->sources.front().references.reserve(n);
  } else a.requests.reserve(n);
  for (W i=0;i<n;++i) {
    const W ref=range.first_ref+i*capacity+i;
    if (compact) a.numbered->sources.front().references.push_back(ref);
    else a.requests.push_back({{3,7,std::to_string(ref)},100000+i,902+i,1,802+i,86+i,i+1,0});
  }
  count(false);
  const auto issuance=test::owner_allocated_bytes;
  CounterSnapshotV1 q;
  q.login=a.login;
  q.account=a.account;
  q.ends={{{11,204,true,0},{12,204,true,0},{13,204,true,0},{14,204,true,0}}};
  const W filled=n/2,working=n-filled;
  q.position=CounterPositionV1{filled,0,0,0,0,0,10*filled,10*working};
  q.funds=CounterFundsV1{a.opening_balance-filled,44,10*filled,10*working,0,working,filled};
  for (W i=0;i<n;++i) {
    const W done=i%2;
    const auto venue=std::to_string(1+i);
    const auto ref=std::to_string(100000000000ULL+(n+2)*i);
    const auto state=done?CounterOrderStatusV1::Filled:CounterOrderStatusV1::Working;
    q.orders.push_back({{3,7,ref},venue,side,100,1,done,1-done,state,true,true});
    if (done) q.trades.push_back({venue,ref,venue,side,1,99,true});
  }
  std::reverse(q.orders.begin(),q.orders.end());
  std::reverse(q.trades.begin(),q.trades.end());
  InMemoryExecutionV1 owner(f.scope,capacity,f.stream,31,f.initial,orders,slots,capacity*6,
      f.strategy,f.reference,MemoryProtectionV1{20241128,0,0,5});
  CounterSendFenceV1 issuer(scope,42);
  CounterRecoveryV1 claim(a,issuer);
  SimulatedCounterV1 gateway(scope,capacity,capacity,capacity*5);
  count(true);
  const auto start=Clock::now();
  const auto result=claim.restore(owner,q,nullptr,&gateway);
  const auto end=Clock::now();
  count(false);
  assert(result==MemoryRecoveryV1::Ready && claim.receiver_permit());
  const auto restore=test::owner_allocated_bytes;
  assert(owner.position_lots()==static_cast<std::int64_t>(filled) && owner.reserved_lots()==working);
  assert(gateway.orders().size()==n && gateway.facts().size()==2*n);
  for (W i=0;i<n;++i) {
    const auto& x=gateway.orders()[i];
    assert(x.submit.plan.plan_id==86+i && x.submit.plan.order_id==902+i && x.submit.quote_sequence==1+i);
    assert(x.submit.plan.reservation_id==802+i && x.submit.event_id==100000+i && x.filled==i%2);
    assert(range.reference(x.submit)==range.first_ref+i*capacity+i);
  }
  for (const auto& trade:q.trades)
    assert(claim.replay_fill(owner,q.account,trade)==InMemoryExecutionStatusV1::Replay);
  MemoryRouteFactV1 next{};
  assert(owner.try_route(f.quote(n),104+n,next)==InMemoryExecutionStatusV1::Unavailable);
  assert(owner.try_route(f.quote(n+1),105+n,next)==InMemoryExecutionStatusV1::HandedOff);
  assert(next.plan.order_id==902+n);
  std::thread worker([&]{
    assert(gateway.bind_receiver(claim.receiver_permit()));
    MemoryRouteFactV1 item{};
    assert(gateway.try_receive(item) && item==next && !gateway.try_receive(item));
  });
  worker.join();
  assert(owner.retire_gateway());
  std::printf("%d,%s,%llu,%zu,%zu,%zu,%zu,%zu,%lld,%llu,%llu\n",trial,compact?"numbered":"full",
      static_cast<unsigned long long>(n),sizeof(CounterAuthorityV1),sizeof(CounterRequestV1),
      sizeof(CounterIssuedReferencesV1::Source),issuance,restore,
      static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(end-start).count()),
      static_cast<unsigned long long>(filled),static_cast<unsigned long long>(working));
  std::fflush(stdout);
}
int main() {
  std::puts("trial,variant,orders,authority_size,request_size,source_size,issuer_alloc_bytes,restore_alloc_bytes,restore_us,position,working");
  for (int trial=1;trial<=3;++trial)
    for (W size:{2,64,1024,8192,16384})
      for (bool numbered:{trial==2,trial!=2}) run(size,numbered,trial);
}
