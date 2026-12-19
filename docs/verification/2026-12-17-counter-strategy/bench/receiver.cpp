#ifdef NDEBUG
#undef NDEBUG
#endif
#include <gtrader/execution_projection/leased_counter_v1.hpp>
#include <array>
#include <cassert>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <type_traits>
#include <unistd.h>
#include <vector>

using namespace gtrader;
using namespace execution_projection;
using Clock=std::chrono::steady_clock;
using Kind=MemoryRouteKindV1;
using Dispatch=CounterDispatchV1;
using Word=std::uint64_t;
constexpr MemoryScopeV1 scope{1,10,7,99,31,90,7,42,20241128,300,20,3,7};
constexpr std::size_t capacity=16384,batch=2048,trials=10;
constexpr std::array<std::size_t,3> history{256,8192,14336};
constexpr std::array<CounterStrategyInstanceV1,2> strategies{{{11,101,4},{17,202,9}}};
constexpr CounterReferenceRangeV1 range{scope,5,100000000000ULL,capacity,capacity,301,902,1,802,86,2};
static_assert(history.back()+batch==capacity);
struct Pair {
  MemoryRouteFactV1 submit,fill;
  std::size_t index;
  Word reference;
};
struct Sample {
  std::array<std::int64_t,history.size()> ns{};
  std::size_t orders{},facts{};
  std::int64_t position{};
  Word reserved{};
};

template<class Counter>
Sample measure(const std::vector<Pair>& data,Counter& counter,const FencedCounterV1::Channel& channel) {
  const auto apply=[&](const Pair& p,Dispatch expected) {
    if constexpr (std::is_same_v<Counter,LeasedCounterV1>) {
      Word ref=UINT64_MAX;
      assert(counter.try_command(channel,1,scope,p.submit,p.reference,ref)==expected);
      assert(ref==(expected==Dispatch::Applied ? p.reference : 0));
    } else {
      assert(counter.try_command(channel,1,scope,p.submit)==expected);
    }
    assert(counter.try_report(scope,p.fill)==expected);
  };
  Sample sample;
  std::size_t i=0;
  for (std::size_t h=0;h<history.size();++h) {
    while (i<history[h]) apply(data[i++],Dispatch::Applied);
    const auto stop=i+batch;
    const auto start=Clock::now();
    for (;i<stop;++i) apply(data[i],Dispatch::Applied);
    const auto end=Clock::now();
    sample.ns[h]=std::chrono::duration_cast<std::chrono::nanoseconds>(end-start).count();
    assert(sample.ns[h]>0);
  }
  assert(i==capacity);
  // Both variants must recognize every submit and fill without republishing.
  for (const auto& p:data) apply(p,Dispatch::Replay);
  assert(counter.revoke(channel));
  const auto end=counter.cut();
  assert(end && !end->isolated && end->term==1 && end->last_quote==capacity);
  return {sample.ns,end->orders,end->facts,end->position,end->reserved};
}

int main() {
  std::vector<Pair> data(capacity);
  std::vector<InMemoryExecutionSlotV1> slots(capacity);
  for (std::size_t i=0;i<capacity;++i) {
    const ems::RoutePlanV1 plan{86+i,100+i,1,10,902+i,1,802+i,7,99,1,i+1,contracts::Side::Buy,100,31};
    slots[i]={301+i,0,0,902+i,1,802+i,86+i};
    // Alternate in reverse directory order. Derive the expected number from
    // the input ordinal, independently of the production encoder.
    const auto index=(i+1)%2;
    data[i]={{0,Kind::Submit,plan,i+1,0,301+i,0,0,1},
             {0,Kind::Fill,plan,i+1,i+2,30001+i,60001+i,0,1,99},
             index,100000000000ULL+2*i*(capacity+1)+index};
  }
  const auto directory=CounterStrategyDirectoryV1::make(range,3,7,strategies,slots);
  assert(directory);
  for (const auto& p:data)
    assert(directory->lookup(3,7,p.reference)==strategies[p.index]);
  auto root=(std::filesystem::current_path()/"receiver-XXXXXX").string();
  assert(::mkdtemp(root.data()));
  std::vector<LeasedCounterConfigV1> configs;
  std::vector<LeasedCounterV1::Anchor> anchors;
  for (std::size_t t=0;t<trials;++t) {
    configs.push_back({std::filesystem::path(root)/std::to_string(t),scope,capacity,1,directory});
    anchors.push_back(LeasedCounterV1::provision(configs.back()).value());
  }
  std::array<Sample,trials*2> results;
  for (std::size_t i=0;i<results.size();++i) {
    const auto t=i/2;
    auto& s=results[i];
    if ((t+i%2)%2) {
      LeasedCounterV1 counter(configs[t],anchors[t],capacity,capacity*5);
      const auto channel=counter.activate(counter.cut().value(),0,1,0);
      assert(channel);
      s=measure(data,counter,*channel);
    } else {
      FencedCounterV1 counter(scope,capacity,capacity,capacity*5);
      const auto channel=counter.activate(counter.cut().value(),1,0);
      assert(channel);
      s=measure(data,counter,*channel);
    }
    assert(s.orders==capacity && s.facts==2*capacity &&
           s.position==static_cast<std::int64_t>(capacity) && s.reserved==0);
  }
  std::filesystem::remove_all(root);
  std::cout<<"trial,slot,variant,history,pairs,elapsed_ns,final_orders,final_facts,final_position,final_reserved\n";
  for (std::size_t i=0;i<results.size();++i) {
    const auto& s=results[i];
    for (std::size_t h=0;h<history.size();++h)
      std::cout<<i/2+1<<','<<i%2+1<<','<<((i/2+i%2)%2?"leased":"fenced")<<','
               <<history[h]<<','<<batch<<','<<s.ns[h]<<','<<s.orders<<','<<s.facts<<','
               <<s.position<<','<<s.reserved<<'\n';
  }
}
