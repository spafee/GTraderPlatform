#ifdef NDEBUG
#undef NDEBUG
#endif
#include "../applications/continuous_sim/placement_v1.hpp"
#include <cassert>
#include <vector>
#include <thread>
using namespace gtrader::continuous_sim;

int main() {
  // Simulate the four logical processors of the hosted Linux build.
  // Reintroducing the owner's sibling into the writer pool must fail.
  auto p=plan_placement({{0,0,0},{1,0,0},{2,0,1},{3,0,1}});
  assert(!p.sibling_feed);
  assert(p.owner==3 && p.publisher==1 && p.workers==std::vector<int>{0});
  // Business and native audit writers must both be schedulable during rollover.
  p=plan_placement({{0,0,0},{1,0,0},{2,0,1},{3,0,1}},2);
  assert(p.sibling_feed);
  assert(p.owner==3 && p.publisher==2 && p.workers==std::vector<int>({0,1}));
  p=plan_placement({{0,0,0},{1,0,1},{2,0,0},{3,0,1}},2);
  assert(p.sibling_feed);
  assert(p.owner==3 && p.publisher==1 && p.workers==std::vector<int>({0,2}));
  p=plan_placement({{0,0,0},{1,0,0},{2,0,1},{3,0,1},{4,0,2},{5,0,2}},2);
  assert(!p.sibling_feed);
  assert(p.owner==5 && p.publisher==3 && p.workers==std::vector<int>({0,1,2}));
  p=plan_placement({{1,0,0},{3,0,1},{5,1,0},{7,1,1}});
  assert(p.owner==7 && p.publisher==5 && p.workers==std::vector<int>({1,3}));
  p=plan_placement({{0,0,0},{4,0,1},{8,0,1}});
  assert(p.owner==8 && p.publisher==-1 && p.workers==std::vector<int>{0});
  p=plan_placement({{4,0,0},{5,0,0}});
  assert(p.owner==5 && p.publisher==-1 && p.workers==std::vector<int>{4});
  p=plan_placement({{2,-1,-1},{5,-1,-1},{8,-1,-1},{12,-1,-1}});
  assert(!p.sibling_feed);
  assert(p.owner==12 && p.publisher==8 && p.workers==std::vector<int>({2,5}));
  assert(plan_placement({{3,1,1}}).owner==-1 && plan_placement({}).owner==-1);
#if defined(__linux__)
  cpu_set_t initial{},workers{},owner{},restored{};
  assert(!sched_getaffinity(0,sizeof(initial),&initial));
  for (unsigned writers : {1u,2u}) {
    Placement live(true,writers);
    assert(!sched_getaffinity(0,sizeof(workers),&workers));
    const auto inherited=[] {
      cpu_set_t child{};
      std::thread worker([&] { assert(!sched_getaffinity(0,sizeof(child),&child)); });
      worker.join();
      return child;
    };
    const auto archive=inherited();
    assert(CPU_EQUAL(&archive,&workers));
    live.producer();
    const auto feed=inherited();
    live.enter();
    assert(!sched_getaffinity(0,sizeof(owner),&owner));
    if (CPU_COUNT(&initial)>1) {
      assert(CPU_COUNT(&owner)==1 && CPU_COUNT(&workers)>0);
      if (live.dedicated_feed()) {
        assert(CPU_COUNT(&feed)==1);
        for (int i=0;i<CPU_SETSIZE;++i) if (CPU_ISSET(i,&feed))
          assert(CPU_ISSET(i,&initial) && !CPU_ISSET(i,&owner) && !CPU_ISSET(i,&workers));
      } else assert(CPU_EQUAL(&feed,&workers));
      for (int i=0;i<CPU_SETSIZE;++i) if (CPU_ISSET(i,&owner))
        assert(!CPU_ISSET(i,&workers) && CPU_ISSET(i,&initial));
    }
    live.leave();
    assert(!sched_getaffinity(0,sizeof(restored),&restored) && CPU_EQUAL(&workers,&restored));
  }
  assert(!sched_getaffinity(0,sizeof(restored),&restored) && CPU_EQUAL(&initial,&restored));
#endif
}
