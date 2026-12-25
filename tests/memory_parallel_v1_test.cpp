#ifdef NDEBUG
#undef NDEBUG
#endif
#include "in_memory_execution_fixture.hpp"
#include <gtrader/execution_projection/memory_business_group_v1.hpp>
#include <algorithm>
#include <array>
#include <barrier>
#include <cassert>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace {
using namespace gtrader;
using namespace execution_projection;
using Group=MemoryBusinessGroupV1;
using Step=BusinessStepV1;
using Fact=MemoryRouteFactV1;
using Path=std::filesystem::path;
using Clock=std::chrono::steady_clock;
using U=std::uint64_t;
constexpr U accounts=4,orders=1024;

BusinessGroupConfigV1 config(U owner,U first,U count,U depth) {
  test::MemoryFixture fixture;
  BusinessGroupConfigV1 c{{1,99+owner,7,11},{},{5,{}},{7,99,99,11,5},95,12,32};
  c.active_slots=count*depth;
  for (U i=first;i<first+count;++i) {
    // Leave room above all first IDs for the group's generated identities.
    const auto offset=owner*accounts*orders+i;
    BusinessPartitionV1 p{{1,10+i,7,99,31,90,7+i,42,20241128,300,20,3+i,7},
        fixture.strategy,fixture.reference,902+offset,1,802+offset,86+offset,4,91,43,1,{}};
    p.strategy.account=p.reference.book.account_id=p.scope.account_id;
    p.strategy.source.partition=p.scope.feed_partition;
    p.strategy.intent_id_base+=orders*i;
    p.strategy.max_sequence=depth;
    c.partitions.push_back(p);
  }
  return c;
}

Fact send(Group& group,U route,U ordinal,U now) {
  const auto lane=group.order_lane(route,ordinal);
  Fact command{};
  assert(lane && group.submit(*lane,now,command)==Step::Submitted);
  assert(group.find_order(command.plan.order_id)==lane && command.plan.lots==4 &&
         group.account_reserved(command.plan.account_id)==4);
  return command;
}

// Hold the winner alive through the losing attempt. The losing thread must
// still be able to trade a different account while the winner is unresolved.
void contention(const Path& dir) {
  std::barrier phase(2);
  std::array<bool,2> won{};
  auto candidate=[](U id) {
    auto c=config(id,0,2,1);
    auto& other=c.partitions[1];
    other.scope.account_id=other.strategy.account=other.reference.book.account_id=10;
    return c;
  };
  for (U id=0;id<2;++id) {
    auto control=Group::start(candidate(id),dir/("control-"+std::to_string(id)));
    assert(control && control->finish());
  }
  auto compete=[&](U id) {
    auto c=candidate(id);
    const auto path=dir/std::to_string(id);
    phase.arrive_and_wait();
    auto g=Group::start(c,path);
    won[id]=bool(g);
    phase.arrive_and_wait();
    assert(won[0]!=won[1]);
    const auto q=test::MemoryFixture{}.quote(1);
    if (g) {
      assert(g->quote(0,q,105,105)==Step::Reserved);
      assert(send(*g,0,0,105).plan.account_id==10);
      auto second=q;
      second.source=c.partitions[1].strategy.source;
      assert(g->quote(1,second,105,105)==Step::Observed && !g->order_lane(1,0));
    } else {
      assert(!std::filesystem::exists(path));
      c=config(id,1,1,1);
      g=Group::start(c,path);
      assert(g);
    }
    phase.arrive_and_wait();
    if (!won[id]) {
      auto independent=q;
      independent.source=c.partitions[0].strategy.source;
      assert(g->quote(0,independent,105,105)==Step::Reserved);
      auto command=send(*g,0,0,105);
      assert(command.plan.account_id==11);
      Fact fill{0,MemoryRouteKindV1::Fill,command.plan,1,2,701,501,0,4,99};
      assert(g->report(0,c.partitions[0].scope,fill,106)==Step::Reported);
      assert(g->account_reserved(11)==0 && g->position(11,7,99)==4);
    }
    phase.arrive_and_wait();
    const auto seal=g->finish();
    assert(seal);
    if (won[id]) {
      auto replay=Group::reopen(c,path,*seal,dir/"pending");
      assert(replay && replay->account_reserved(10)==4 && replay->active_count()==1 &&
             replay->position(10,7,99)==0 && !replay->order_lane(1,0) && replay->finish());
    }
  };
  std::thread a(compete,0),b(compete,1);
  a.join();
  b.join();
}

struct Result {
  Clock::time_point begin,end;
  std::vector<U> latency;
  std::vector<ems::RoutePlanV1> plans;
};

void run(const Path& dir,U owners,U round) {
  std::barrier phase(owners);
  std::vector<Result> results(owners);
  std::vector<std::thread> workers;
  const U count=accounts/owners;
  for (U id=0;id<owners;++id) workers.emplace_back([&,id] {
    const auto c=config(id,id*count,count,orders);
    const auto path=dir/std::to_string(id);
    auto group=Group::start(c,path);
    assert(group);
    test::MemoryFixture fixture;
    auto& r=results[id];
    r.latency.reserve(count*orders);
    r.plans.reserve(count*orders);
    phase.arrive_and_wait();
    r.begin=Clock::now();
    for (U n=1;n<=orders;++n) for (U i=0;i<count;++i) {
      const auto& p=c.partitions[i];
      auto q=fixture.quote(n);
      q.source=p.strategy.source;
      const auto now=104+n;
      const auto start=Clock::now();
      assert(group->quote(i,q,now,now)==Step::Reserved);
      auto command=send(*group,i,n-1,now);
      assert(command.plan.account_id==p.scope.account_id);
      const auto key=p.scope.account_id*orders+n;
      Fact fill{0,MemoryRouteKindV1::Fill,command.plan,n,n+1,700+key,500+key,0,4,99};
      const auto lane=group->order_lane(i,n-1);
      assert(lane && group->report(*lane,p.scope,fill,now)==Step::Reported);
      r.latency.push_back(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-start).count());
      r.plans.push_back(command.plan);
      assert(group->account_reserved(p.scope.account_id)==0);
      if (n==orders) assert(group->report(*lane,p.scope,fill,now)==Step::Replay);
    }
    r.end=Clock::now();
    phase.arrive_and_wait();
    const auto seal=group->finish();
    assert(seal);
    auto replay=Group::reopen(c,path,*seal,path.string()+"-read");
    assert(replay && replay->active_count()==0);
    for (const auto& p:c.partitions) {
      const auto account=p.scope.account_id;
      assert(replay->account_reserved(account)==0 && replay->position(account,7,99)==4*orders);
    }
    for (const auto& plan:r.plans) {
      auto lane=replay->find_order(plan.order_id);
      assert(lane);
      auto b=replay->balance(*lane);
      assert(b && b->external==4 && b->notional_ticks==396 && b->reserved==0);
    }
    assert(replay->finish());
  });
  for (auto& worker:workers) worker.join();
  std::set<U> ids,plans,reservations;
  std::vector<U> latency;
  auto begin=results[0].begin,end=results[0].end;
  for (const auto& r:results) {
    begin=std::min(begin,r.begin);
    end=std::max(end,r.end);
    latency.insert(latency.end(),r.latency.begin(),r.latency.end());
    for (const auto& p:r.plans)
      assert(ids.insert(p.order_id).second && plans.insert(p.plan_id).second &&
             reservations.insert(p.reservation_id).second);
  }
  assert(ids.size()==accounts*orders && latency.size()==ids.size());
  std::sort(latency.begin(),latency.end());
  const double elapsed=std::chrono::duration<double>(end-begin).count();
  std::printf("diagnostic round=%" PRIu64 " owners=%" PRIu64 " orders=%zu elapsed_ms=%.3f "
              "orders_per_s=%.0f cycle_p99_ns=%" PRIu64 "\n",
      round,owners,ids.size(),elapsed*1000,ids.size()/elapsed,latency[(99*latency.size()-1)/100]);
}
}

int main() {
  char root[]="/tmp/gtrader-parallel-XXXXXX";
  assert(::mkdtemp(root));
  for (U round=0;round<3;++round) {
    const auto race=Path(root)/("race-"+std::to_string(round));
    assert(std::filesystem::create_directory(race));
    contention(race);
    for (U k=0;k<3;++k) {
      const U owners=1u<<((round+k)%3);
      const auto dir=Path(root)/(std::to_string(round)+"-"+std::to_string(owners));
      assert(std::filesystem::create_directory(dir));
      run(dir,owners,round+1);
      std::filesystem::remove_all(dir);
    }
  }
  std::filesystem::remove_all(root);
}
