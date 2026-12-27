// No order producer, connection, writer or business state. The control runs
// after the counter loads, on the same runner with the same owner placement.
#include "../applications/continuous_sim/timing_v2.hpp"

namespace {
static_assert(CorePhase::window(1000000)==0 && CorePhase::window(999999)==19);
static_assert(CorePhase::bucket(949999,950000)==0 && CorePhase::bucket(949999,1000000)==1);
static_assert(CorePhase::bucket(950000,999999)==2 && CorePhase::bucket(950000,2000000)==3);
static_assert(!CorePhase::over(990000,1000000) && CorePhase::over(989999,1000000));

struct ClockGaps {
  std::array<U,4> counts{},over{};
  std::array<U,20> starts{},slow{};
  U n{},misses{},maximum{};
  void record(U b,U c) {
    const auto slot=CorePhase::bucket(b,c),window=CorePhase::window(b);
    const auto late=CorePhase::over(b,c);
    ++n;
    misses+=late;
    ++counts[slot];
    over[slot]+=late;
    ++starts[window];
    slow[window]+=late;
    maximum=std::max(maximum,c-b);
  }
  static void print(const auto& numerator,const auto& denominator) {
    for (U i=0;i<numerator.size();++i)
      std::cout<<(i?",":"")<<numerator[i]<<"/"<<denominator[i];
    std::cout<<'\n';
  }
};
}

int main(int argc,char** argv) try {
  const bool full=argc==2 && std::string_view(argv[1])=="--idle-clock";
  require(full || argc==1,"expected --idle-clock or no arguments");
  Placement placement(true);
  ClockGaps gaps;
  placement.enter();
  const auto start=elapsed_ns();
  auto prev=start;
  do {
    const auto next=elapsed_ns();
    require(next>=prev,"clock regression");
    gaps.record(prev,next);
    prev=next;
  } while (prev-start<(full ? 5000000000ULL : 20000000ULL));
  placement.leave();
  std::cout<<"idle_clock_ns="<<prev-start<<" n="<<gaps.n
           <<" over_budget="<<gaps.misses<<" max_ns="<<gaps.maximum<<'\n';
  std::cout<<"idle_core_phase=";
  ClockGaps::print(gaps.over,gaps.counts);
  std::cout<<"idle_core_over_10us_by_phase_50us=";
  ClockGaps::print(gaps.slow,gaps.starts);
} catch (const std::exception& error) {
  std::cerr<<error.what()<<'\n';
  return 1;
}
