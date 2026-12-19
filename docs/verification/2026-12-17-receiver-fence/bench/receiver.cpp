#ifdef NDEBUG
#undef NDEBUG
#endif
#include <gtrader/execution_projection/fenced_counter_v1.hpp>
#include <array>
#include <cassert>
#include <chrono>
#include <iostream>
#include <vector>

using namespace gtrader;
using namespace execution_projection;
using Clock=std::chrono::steady_clock;
using Kind=MemoryRouteKindV1;
using Dispatch=CounterDispatchV1;
constexpr MemoryScopeV1 scope{1,10,7,99,31,90,7,42,20241128,300,20,3,7};
constexpr std::size_t capacity=16384,batch=2048,trials=10;
constexpr std::array<std::size_t,3> history{256,8192,14336};
static_assert(history.back()+batch==capacity);
struct Pair { MemoryRouteFactV1 submit,fill; };
struct Sample {
  std::array<std::int64_t,history.size()> ns{};
  std::size_t orders{},facts{};
  std::int64_t position{};
  std::uint64_t reserved{};
};

template<class Apply>
Sample measure(const std::vector<Pair>& data,Apply apply) {
  Sample sample;
  std::size_t i=0;
  for (std::size_t h=0;h<history.size();++h) {
    while (i<history[h]) apply(data[i++]); // Continue filling this same counter.
    const auto stop=i+batch;
    const auto start=Clock::now();
    for (;i<stop;++i) apply(data[i]);
    const auto end=Clock::now();
    sample.ns[h]=std::chrono::duration_cast<std::chrono::nanoseconds>(end-start).count();
    assert(sample.ns[h]>0);
  }
  assert(i==capacity);
  return sample;
}

Sample plain(const std::vector<Pair>& data) {
  SimulatedCounterV1 counter(scope,capacity,capacity,capacity*5);
  auto s=measure(data,[&](const Pair& p) {
    assert(counter.record(scope,p.submit) && counter.record(scope,p.fill));
  });
  const auto orders=counter.orders();
  const auto facts=counter.facts();
  assert(orders.size()==capacity && facts.size()==2*capacity);
  for (std::size_t i=0;i<capacity;++i) {
    assert(orders[i].submit==data[i].submit && orders[i].filled==1);
    assert(facts[2*i]==data[i].submit && facts[2*i+1]==data[i].fill);
    assert(counter.record(scope,data[i].submit) && counter.record(scope,data[i].fill));
  }
  return {s.ns,counter.orders().size(),counter.facts().size(),counter.position_lots(),counter.reserved_lots()};
}

Sample fenced(const std::vector<Pair>& data) {
  FencedCounterV1 counter(scope,capacity,capacity,capacity*5);
  const auto initial=counter.cut();
  assert(initial);
  const auto channel=counter.activate(*initial,42,0);
  assert(channel);
  auto s=measure(data,[&](const Pair& p) {
    assert(counter.try_command(*channel,42,scope,p.submit)==Dispatch::Applied);
    assert(counter.try_report(scope,p.fill)==Dispatch::Applied);
  });
  // Replay checks exact stored identities and payloads outside the timed run.
  for (const auto& p:data) {
    assert(counter.try_command(*channel,42,scope,p.submit)==Dispatch::Replay);
    assert(counter.try_report(scope,p.fill)==Dispatch::Replay);
  }
  assert(counter.revoke(*channel));
  const auto end=counter.cut();
  assert(end && !end->isolated && end->term==42 && end->last_quote==capacity);
  return {s.ns,end->orders,end->facts,end->position,end->reserved};
}

int main() {
  std::vector<Pair> data(capacity);
  for (std::uint64_t i=0;i<capacity;++i) {
    const ems::RoutePlanV1 plan{86+i,100+i,1,10,902+i,1,802+i,7,99,1,i+1,contracts::Side::Buy,100,31};
    data[i]={{0,Kind::Submit,plan,i+1,0,301+i,0,0,1},
             {0,Kind::Fill,plan,i+1,i+2,30001+i,60001+i,0,1,99}};
  }
  std::array<Sample,trials*2> results;
  for (std::size_t i=0;i<results.size();++i) {
    const bool guarded=(i/2+i%2)%2;
    auto& s=results[i];
    s=guarded ? fenced(data) : plain(data);
    assert(s.orders==capacity && s.facts==2*capacity &&
           s.position==static_cast<std::int64_t>(capacity) && s.reserved==0);
  }
  std::cout<<"trial,slot,variant,history,pairs,elapsed_ns,final_orders,final_facts,final_position,final_reserved\n";
  for (std::size_t i=0;i<results.size();++i) {
    const auto& s=results[i];
    for (std::size_t h=0;h<history.size();++h)
      std::cout<<i/2+1<<','<<i%2+1<<','<<((i/2+i%2)%2?"fenced":"record")<<','
               <<history[h]<<','<<batch<<','<<s.ns[h]<<','<<s.orders<<','<<s.facts<<','
               <<s.position<<','<<s.reserved<<'\n';
  }
}
