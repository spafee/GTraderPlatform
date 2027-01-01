// No order producer, connection, writer or business state. The control runs
// after the counter loads, on the same runner with the same owner placement.
#include "../applications/continuous_sim/timing_v2.hpp"
#include <sstream>
#if defined(__linux__)
#include <time.h>
#endif

namespace {
static_assert(CorePhase::window(1000000)==0 && CorePhase::window(999999)==19);
static_assert(CorePhase::bucket(949999,950000)==0 && CorePhase::bucket(949999,1000000)==1);
static_assert(CorePhase::bucket(950000,999999)==2 && CorePhase::bucket(950000,2000000)==3);
static_assert(!CorePhase::over(990000,1000000) && CorePhase::over(989999,1000000));

void check_cadence() {
  // On-time, late publication, late consumption and both, respectively.
  // A prior D equal to A is not an overlap. Never sum separate percentiles.
  BindingPressure pressure;
  pressure.record(0,10000,20000,30000,10000);
  pressure.record(0,10001,10002,60002,0);
  pressure.record(0,0,50001,50002,1);
  pressure.record(0,10001,60001,70002,11000);
  require(pressure.total==std::array<U,4>{1,1,1,1} &&
          pressure.slow==std::array<U,4>{0,1,0,1},"BC conditioned on publication and AB");
  require(pressure.overlap==2 && pressure.overlap_slow==1 &&
          pressure.ac_before==1 && pressure.ac_during==2,"same-sample AC crossings");
  require(pressure.starts[0]==2 && pressure.starts[1]==2 &&
          pressure.misses[0]==1 && pressure.misses[1]==1,"per-binding fine phase");
  const CoreCadence empty(std::span<const U>{});
  require(!empty.lag10 && !empty.fixed && !empty.drifted,"empty cadence");
  const U one[]{1234};
  const CoreCadence single(one);
  require(!single.lag10 && single.fixed==1 && single.drifted==1,"single event");
  for (U delta:{9979999,9980000,10020000,10020001}) {
    const U pair[]{0,delta};
    const CoreCadence c(pair);
    const bool inside=delta>=9980000 && delta<=10020000;
    require(c.lag10==inside && c.fixed==1U+inside,"closed lag and fold boundaries");
  }
  const U wrapped[]{9990000,10010000,19990000};
  const CoreCadence c(wrapped);
  require(c.fixed==3 && c.lag10==1,"phase wrap and multiple matching predecessors");
  std::array<U,100> t{};
  for (U i=0;i<t.size();++i) t[i]=i*10000225;
  const CoreCadence drifting(t);
  require(!drifting.lag5 && drifting.lag10==99 && !drifting.lag15 &&
          drifting.fixed==89 && drifting.drifted==100,"drifting cadence");
  for (U i=0;i<t.size();++i) t[i]=i*1000000;
  const CoreCadence tick(t);
  require(tick.lag5==95 && tick.lag10==90 && tick.lag15==85 &&
          tick.fixed==10,"one millisecond also matches ten");
  CorePhase edges;
  for (U start:{0,999,1000,49999,50000,949999,950000,989999,990000,999999,1000000})
    edges.record(start);
  require(edges.first[0]==3 && edges.first[1]==1 && edges.first[49]==1 &&
          edges.before[0]==1 && edges.before[39]==1 && edges.edge[0]==1 && edges.edge[9]==1,
          "one microsecond bins on both sides of the boundary");
  const U near_edge[]{989999,1990000,2991000,3999999,8000000};
  std::ostringstream out;
  CoreCadence(near_edge).print("idle",out);
  require(out.str().find("lag1=3 lag2=2 lag4=1")!=std::string::npos,"short cadence");
  require(out.str().find("slow_990_999us=1,1,0,0,0,0,0,0,0,1")!=std::string::npos,
          "last ten microseconds by start, excluding 989999 and the next millisecond");
  require(out.str().find("total_990_999us=")==std::string::npos,"idle denominator unavailable");
  require(out.str().find("slow_0_49us=1,0,")!=std::string::npos &&
          out.str().find(" total_")==std::string::npos,"idle starts have no denominator");
  // The same absolute B clock drives the business summary. Keep both
  // endpoints of the 40+10 bin join and wrap at exactly one millisecond.
  CorePhase all,missed;
  for (U b:{49999,50000,949999,950000,989999,990000,999999,1000000}) all.record(b);
  for (U b:{49999,989999,999999}) missed.record(b);
  std::ostringstream report;
  missed.report_edges(report,all);
  std::ostringstream expected;
  expected<<"business_core_first_1us=0/1";
  for (int i=1;i<49;++i) expected<<",0/0";
  expected<<",1/1\nbusiness_core_last_1us=0/1";
  for (int i=1;i<39;++i) expected<<",0/0";
  expected<<",1/1,0/1";
  for (int i=41;i<49;++i) expected<<",0/0";
  expected<<",1/1\n";
  require(report.str()==expected.str(),"business BC phase boundaries");
  struct Sample { U b,c; };
  const std::array<Sample,5> rows{{{0,10000},{999,11000},{990000,1000000},{1990000,2000001},{2999999,3000000}}};
  std::vector<U> scratch;
  std::ostringstream bc;
  CoreCadence::report_bc(rows,scratch,bc);
  require(bc.str().find("slow_0_49us=1,0,")!=std::string::npos &&
          bc.str().find("total_0_49us=2,0,")!=std::string::npos,"start at and above budget");
  require(bc.str().find("slow_990_999us=1,0,0,0,0,0,0,0,0,0 total_990_999us=2,0,0,0,0,0,0,0,0,1")
          !=std::string::npos,"BC denominator includes on-time starts across millisecond boundaries");
}

#if defined(__linux__)
struct ClockPair {
  U steady{},raw{},width{};
  static ClockPair sample() {
    timespec t{};
    const U before=elapsed_ns();
    if (clock_gettime(CLOCK_MONOTONIC_RAW,&t)) return {};
    const U width=elapsed_ns()-before;
    return {before+width/2,U(t.tv_sec)*1000000000+U(t.tv_nsec),width};
  }
};
#endif

struct ClockGaps {
  std::array<U,4> counts{},over{};
  std::array<U,20> starts{},slow{};
  // Successive intervals are disjoint. Each late one spans more than
  // 10,000 ns; at most one more interval can cross the end of the run.
  std::vector<U> late_starts;
  explicit ClockGaps(U duration):late_starts(duration/CorePhase::threshold+1) {}
  U n{},misses{},maximum{};
  void record(U b,U c) {
    const auto slot=CorePhase::bucket(b,c),window=CorePhase::window(b);
    const auto late=CorePhase::over(b,c);
    ++n;
    if (late) late_starts[misses++]=b;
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
  check_cadence();
  Placement placement(true);
  const U duration=full ? 5000000000ULL : 20000000ULL;
  ClockGaps gaps(duration);
  placement.enter();
#if defined(__linux__)
  const auto begin=ClockPair::sample();
#endif
  const auto start=elapsed_ns();
  auto prev=start;
  do {
    const auto next=elapsed_ns();
    require(next>=prev,"clock regression");
    gaps.record(prev,next);
    prev=next;
  } while (prev-start<duration);
#if defined(__linux__)
  const auto end=ClockPair::sample();
#endif
  placement.leave();
  std::cout<<"idle_clock_ns="<<prev-start<<" n="<<gaps.n
           <<" over_budget="<<gaps.misses<<" max_ns="<<gaps.maximum<<'\n';
  std::cout<<"idle_core_phase=";
  ClockGaps::print(gaps.over,gaps.counts);
  std::cout<<"idle_core_over_10us_by_phase_50us=";
  ClockGaps::print(gaps.slow,gaps.starts);
  CoreCadence(std::span<const U>(gaps.late_starts).first(gaps.misses)).print("idle");
#if defined(__linux__)
  if (begin.raw && end.raw>begin.raw && end.steady>begin.steady)
    std::cout<<"idle_clock_pair=1 steady_ns="<<end.steady-begin.steady
             <<" raw_ns="<<end.raw-begin.raw<<" bracket_ns="<<begin.width+end.width<<'\n';
  else std::cout<<"idle_clock_pair=0\n";
#endif
} catch (const std::exception& error) {
  std::cerr<<error.what()<<'\n';
  return 1;
}
