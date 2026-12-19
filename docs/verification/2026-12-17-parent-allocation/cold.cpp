// Offline demonstrator. Build against the same libraries as the recovery tests.
#ifdef NDEBUG
#undef NDEBUG
#endif
#include "in_memory_execution_fixture.hpp"
#include <gtrader/execution_projection/counter_recovery_v1.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <vector>

int main() {
  using namespace gtrader;
  using namespace execution_projection;
  using A=CounterParentAllocationV1;
  using Word=std::uint64_t;
  using Clock=std::chrono::steady_clock;
  constexpr Word count=16384,tail=1000000,limit=count*2,base=100000000000ULL;
  constexpr auto buy=contracts::Side::Buy;
  test::MemoryFixture f;
  f.strategy.max_sequence=tail;
  f.strategy.lots=2;
  std::vector<oms::Order> orders(count);
  std::vector<InMemoryExecutionSlotV1> slots(count);
  for (Word i=0;i<count;++i) {
    orders[i]={1,902+i,1,10,7,99,8,buy};
    slots[i]={301+i,0,0,902+i,1,802+i,86+i};
  }
  std::array<CounterStrategyInstanceV1,100> roster{};
  for (Word k=0;k<roster.size();++k) roster[k]={11,101+k,4};
  CounterAuthorityV1 a;
  a.scope={1,10,7,99,31,90,7,42,20241128,300,20,3,7};
  a.account={"SIM","investor","unit","EX","F","cash","USD","futures",20241128};
  a.reference=f.reference;
  a.strategy=f.strategy;
  a.config_version=5;
  const CounterReferenceRangeV1 range{a.scope,5,base,count,tail,301,902,1,802,86,100,true,true};
  a.strategy_directory=CounterStrategyDirectoryV1::make(range,3,7,roster,slots);
  a.parent_allocation=A::make(std::array{A::Parent{1,roster.front(),count},
                                        A::Parent{2,roster.back(),count}},
      std::array{A::Child{0,roster.back(),{{1,1},{2,1}},count}});
  assert(a.strategy_directory && a.parent_allocation);
  a.issued_strategy_binding=a.strategy_directory->binding();
  a.issued_parent_binding=counter_parent_binding_v1(a.account,*a.strategy_directory,*a.parent_allocation);
  assert(a.issued_strategy_binding.size()==2604 && a.parent_allocation->binding().size()==180);
  a.login={3,7,20241128,"SIM",std::to_string(base+tail*100-1)};
  a.parent_orders=2;
  a.unsettled_adjustments=a.missing_originals=0;
  a.cut=91;
  a.retired_epoch=42;
  a.exclusive_epoch=43;
  a.query_requests={11,12,13,14};
  a.old_sender_isolated=a.exclusive=a.zero_opening=a.final_cut=true;
  a.request_count=a.order_count=a.trade_count=count;
  a.last_quote=tail;
  a.quote_barrier=tail+104;
  a.max_lots=limit;
  a.opening_balance=limit*20;
  a.margin_per_lot=10;
  a.fee_per_lot=1;
  a.enumerated.emplace(CounterEnumerationV1{range,3,7,a.cut,11,12,true,true,true,{}});
  CounterSnapshotV1 q;
  q.login=a.login;
  q.account=a.account;
  for (std::size_t i=0;i<q.ends.size();++i) q.ends[i]={a.query_requests[i],a.cut,true,0};
  // External rows only. Opposite orderings and one repeated execution.
  for (Word i=0;i<count;++i) {
    const auto ref=std::to_string(base+(tail-count+i)*100+99);
    const auto sys=std::to_string(200000+i);
    q.orders.push_back({{3,7,ref},sys,buy,100,2,2,0,CounterOrderStatusV1::Filled,true,true});
    q.trades.push_back({sys,ref,std::to_string(500000+i),buy,2,99,true});
  }
  std::reverse(q.orders.begin(),q.orders.end());
  q.trades.push_back(q.trades.front());
  q.position=CounterPositionV1{limit,0,0,0,0,0,10*limit,0};
  q.funds=CounterFundsV1{19*limit,9*limit,10*limit,0,0,0,limit};

  const auto start=Clock::now();
  InMemoryExecutionV1 owner(f.scope,limit,f.stream,31,f.initial,orders,slots,count*2+5,
      f.strategy,f.reference,MemoryProtectionV1{20241128,0,0,5});
  CounterRecoveryV1 claim(a);
  const auto status=claim.restore(owner,q);
  const auto stop=Clock::now();
  assert(status==MemoryRecoveryV1::Ready && !claim.receiver_permit());
  assert(owner.position_lots()==limit && owner.reserved_lots()==0 && !owner.delivered());
  for (Word i=0;i<count;++i) {
    const auto& o=q.orders[count-i-1];
    const auto& t=q.trades[i];
    const auto allocation=claim.allocations_for_order(a.account,o.client,o.order_sys_id);
    assert(allocation.size()==2 && (allocation[0]==A::Share{1,1}) && (allocation[1]==A::Share{2,1}));
    assert(std::ranges::equal(claim.allocations_for_trade(a.account,t),allocation));
    const auto fact=claim.known_fill(a.account,t);
    assert(fact && fact->plan.order_id==902+i && fact->quote_sequence==tail-count+i+1);
  }
  for (Word id:{1,2}) {
    const auto p=claim.parent_state(a.account,id);
    assert(p && p->filled==count && !p->working && !p->remaining);
    assert(p->parent.owner==(id==1 ? roster.front() : roster.back()));
  }
  std::printf("16384,16385,32768,16384,16384,0,0,2604,180,%zu,%lld\n",
      a.issued_parent_binding.size(),
      static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(stop-start).count()));
}
