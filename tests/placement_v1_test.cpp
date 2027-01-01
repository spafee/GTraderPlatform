#ifdef NDEBUG
#undef NDEBUG
#endif
#include "../applications/continuous_sim/placement_v1.hpp"
#include "soak_schedule_v1.hpp"
#include <cassert>
#include <vector>
#include <thread>
using namespace gtrader::continuous_sim;

// One simulated pause advances time by 100 ns. Poll less often on
// the SMT sibling, but keep the very same deadline, including catch-up.
void check_release() {
  using namespace std::chrono_literals;
  using Clock=std::chrono::steady_clock;
  auto at=Clock::time_point{};
  const auto due=at+250us;
  int reads=0;
  auto now=[&]{ ++reads;return at; };
  auto pause=[&]{ at+=100ns; };
  poll_release(due,false,now,pause);
  assert(at==due);
  const auto ordinary=reads;
  at={};
  reads=0;
  poll_release(due,true,now,pause);
  assert(at==due && reads<ordinary);
  // A non-batch-aligned last microsecond must use single pauses.
  at=due-900ns;
  poll_release(due,true,now,pause);
  assert(at==due);
  at=due+1us;
  poll_release(due,true,now,pause);
  assert(at==due+1us);
}

int main() {
  check_release();
  using namespace std::chrono_literals;
  using gtrader::test::owner_lead;
  assert(owner_lead(true,nullptr)==1ms);
  assert(owner_lead(false,"45")==1ms);
  assert(owner_lead(false,"invalid")==1ms);
  assert(owner_lead(true,"1")==1ms);
  assert(owner_lead(true,"45")==45ms);
  assert(owner_lead(true,"50")==50ms);
  for (const auto* bad:{"", "0", "51", "-1", "45ms", " 10", "4294967297"}) {
    bool refused=false;
    try { (void)owner_lead(true,bad); }
    catch (const std::invalid_argument&) { refused=true; }
    assert(refused);
  }
  // Simulate the four logical processors of the hosted Linux build.
  // Reintroducing the owner's sibling into the writer pool must fail.
  auto p=plan_placement({{0,0,0},{1,0,0},{2,0,1},{3,0,1}});
  assert(!p.sibling_feed);
  assert(p.owner==3 && p.publisher==1 && p.workers==std::vector<int>{0});
  // Continuous overlap keeps both the closing and current writers runnable.
  const std::vector<LogicalCpu> smt{{0,0,0},{1,0,0},{2,0,1},{3,0,1}};
  auto single=plan_placement(smt,continuous_writer_cpus(false));
  assert(single.workers==p.workers && single.publisher==p.publisher && !single.sibling_feed);
  auto overlap=plan_placement(smt,continuous_writer_cpus(true));
  assert(overlap.owner==3 && overlap.publisher==2 && overlap.sibling_feed);
  assert(overlap.workers==std::vector<int>({0,1}));
  auto small=plan_placement({{0,0,0},{1,0,1}},continuous_writer_cpus(true));
  assert(small.owner==1 && small.publisher==-1 && small.workers==std::vector<int>{0});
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
  Placement disabled(false);
  int attempts=0;
  assert(!disabled.launch_worker([&] { ++attempts;return false; }) && attempts==1);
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
    // The supervisor can launch a replacement both before the polling
    // loop and on an active owner turn. Preserve the caller in either case.
    auto check_replacement=[&](const cpu_set_t& previous) {
      for (bool success:{true,false}) {
        int launches=0;
        const auto launch=[&] {
          ++launches;
          const auto standby=inherited();
          assert(CPU_EQUAL(&standby,&workers));
          return success;
        };
        assert(live.launch_worker(launch)==success && launches==1);
        assert(!sched_getaffinity(0,sizeof(restored),&restored) && CPU_EQUAL(&previous,&restored));
      }
      try {
        live.launch_worker([]() -> bool { throw 42; });
        assert(false);
      } catch (int value) { assert(value==42); }
      assert(!sched_getaffinity(0,sizeof(restored),&restored) && CPU_EQUAL(&previous,&restored));
    };
    check_replacement(workers);
    live.producer();
    const auto feed=inherited();
    live.enter();
    assert(!sched_getaffinity(0,sizeof(owner),&owner));
    check_replacement(owner);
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
