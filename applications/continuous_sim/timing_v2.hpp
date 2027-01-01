#pragma once
#include "scene_v2.hpp"
#include "supervisor_v1.hpp"

#include "placement_v1.hpp"
#include <algorithm>
#include <span>
#include <vector>

#if defined(__linux__)
#include <sys/resource.h>
#endif

namespace {
using gtrader::continuous_sim::Placement;
// Cold samples around the complete owner loop. These do not alter the
// per-order timing boundaries or the acceptance samples.
struct OwnerScheduling {
  U wall{},cpu{},voluntary{},involuntary{};
  bool valid{};
};
inline OwnerScheduling owner_scheduling() {
#if defined(__linux__)
  rusage r{};
  if (getrusage(RUSAGE_THREAD,&r)) return {};
  const auto ns=[](const timeval& t) { return U(t.tv_sec)*1000000000+U(t.tv_usec)*1000; };
  return {elapsed_ns(),ns(r.ru_utime)+ns(r.ru_stime),U(r.ru_nvcsw),U(r.ru_nivcsw),true};
#else
  return {};
#endif
}
inline void report_owner_scheduling(OwnerScheduling a,OwnerScheduling b) {
#if defined(__linux__)
  if (a.valid && b.valid && b.wall>=a.wall && b.cpu>=a.cpu &&
      b.voluntary>=a.voluntary && b.involuntary>=a.involuntary)
    std::cout<<"owner_scheduling wall_ns="<<b.wall-a.wall<<" cpu_ns="<<b.cpu-a.cpu
             <<" voluntary_switches="<<b.voluntary-a.voluntary
             <<" involuntary_switches="<<b.involuntary-a.involuntary<<'\n';
  else std::cout<<"owner_scheduling unavailable=1\n";
#else
  (void)a; (void)b;
#endif
}
inline void relax_cpu() {
#if defined(__x86_64__)
  __builtin_ia32_pause();
#elif defined(__aarch64__)
  __asm__ volatile("yield");
#endif
}

inline void wait_for_tick(Clock::time_point due,U us,bool dedicated,bool sibling) {
  if (us>=150 && (!dedicated || us>250)) std::this_thread::sleep_until(due-100us);
  gtrader::continuous_sim::poll_release(due,dedicated && sibling && us==250,
                                      [] {return Clock::now();},relax_cpu);
}

// A bounded published prefix. A timed run uses a single independent producer
// even during changes of day, account settlement and segment retirement.
constexpr bool latency_pass(U bc,U ac,U ad) {
  return bc<=10000 && ac<=50000 && ad<=100000;
}
static_assert(latency_pass(10000,50000,100000) && !latency_pass(10001,10001,10001) &&
              !latency_pass(1,50001,50001) && !latency_pass(1,1,100001));

// Compare complete BC samples and empty clock gaps with identical boundaries.
// The four categories distinguish a late start from a millisecond crossing.
struct CorePhase {
  static constexpr U threshold=10000;
  static constexpr U window(U b) { return b%1000000/50000; }
  static constexpr U bucket(U b,U c) {
    return 2*(window(b)==19)+(b/1000000!=c/1000000);
  }
  static constexpr bool over(U b,U c) { return c-b>threshold; }

  // Classify by B alone, without conditioning on C crossing the boundary.
  std::array<U,50> first{};
  std::array<U,40> before{};
  std::array<U,10> edge{};
  void record(U b) {
    const auto us=b%1000000/1000;
    if (us<50) ++first[us];
    else if (us>=990) ++edge[us-990];
    else if (us>=950) ++before[us-950];
  }
  static void print(std::ostream& out,const auto& bins) {
    for (U i=0;i<bins.size();++i) out<<(i?",":"")<<bins[i];
  }
};

// Analyze all slow start times after the run. Each event gets at most one
// hit per lag, even if several earlier events fall within +/-20 us.
struct CoreCadence {
  U n{},lag1{},lag2{},lag4{},lag5{},lag10{},lag15{},fixed{},drifted{};
  CorePhase slow;
  explicit CoreCadence(std::span<const U> starts):n(starts.size()) {
    require(std::is_sorted(starts.begin(),starts.end()),"nonmonotonic cadence");
    for (auto b:starts) slow.record(b);
    constexpr U width=20000;
    const auto matches=[&](U lag) {
      U hits=0,prev=0;
      for (U i=0;i<n;++i) {
        while (prev<i && starts[i]-starts[prev]>lag+width) ++prev;
        hits+=prev<i && starts[i]-starts[prev]>=lag-width;
      }
      return hits;
    };
    lag1=matches(1000000);
    lag2=matches(2000000);
    lag4=matches(4000000);
    lag5=matches(5000000);
    lag10=matches(10000000);
    lag15=matches(15000000);
    // Densest closed 20 us arc, including windows spanning phase zero.
    // Compare two fixed hypotheses without fitting the period to the run.
    std::vector<U> phase(n);
    const auto fold=[&](U period) {
      for (U i=0;i<n;++i) phase[i]=starts[i]%period;
      std::sort(phase.begin(),phase.end());
      U best=0,end=0;
      for (U i=0;i<n;++i) {
        while (end<i+n && (end<n ? phase[end] : phase[end-n]+period)<=phase[i]+width) ++end;
        best=std::max(best,end-i);
      }
      return best;
    };
    fixed=fold(10000000);
    drifted=fold(10000225);
  }
  void print(const char* kind,std::ostream& out=std::cout,const CorePhase* all=nullptr) const {
    out<<"core_cadence="<<kind<<" n="<<n<<" lag5="<<lag5<<" lag10="<<lag10
       <<" lag15="<<lag15<<" fold_10000000="<<fixed<<" fold_10000225="<<drifted<<'\n';
    out<<"core_short_cadence="<<kind<<" n="<<n<<" lag1="<<lag1<<" lag2="<<lag2
       <<" lag4="<<lag4<<" slow_990_999us=";
    CorePhase::print(out,slow.edge);
    // The idle control only retains slow start times.
    if (all) { out<<" total_990_999us="; CorePhase::print(out,all->edge); }
    out<<" slow_0_49us="; CorePhase::print(out,slow.first);
    out<<" slow_950_989us="; CorePhase::print(out,slow.before);
    if (all) {
      out<<" total_0_49us="; CorePhase::print(out,all->first);
      out<<" total_950_989us="; CorePhase::print(out,all->before);
    }
    out<<'\n';
  }
  static void report_bc(const auto& rows,std::vector<U>& scratch,std::ostream& out) {
    CorePhase all;
    scratch.resize(rows.size());
    U count=0;
    for (const auto& x:rows) {
      all.record(x.b);
      if (CorePhase::over(x.b,x.c)) scratch[count++]=x.b;
    }
    CoreCadence(std::span<const U>(scratch).first(count)).print("bc",out,&all);
  }
};

// Post-run join of the same order's release, queue and BC samples.
// Neither a late publication nor an unfinished prior D proves causation.
struct BindingPressure {
  std::array<U,4> total{},slow{};
  std::array<U,20> starts{},misses{};
  U overlap{},overlap_slow{},ac_before{},ac_during{};
  void record(U due,U a,U b,U c,U previous_d) {
    require(a>=due,"early quote publication");
    const U category=2*CorePhase::over(a,b)+CorePhase::over(due,a);
    const auto bin=CorePhase::window(b);
    const bool late=CorePhase::over(b,c);
    ++total[category];
    slow[category]+=late;
    ++starts[bin];
    misses[bin]+=late;
    if (previous_d>a) {
      ++overlap;
      overlap_slow+=late;
    }
    if (b-a>50000) ++ac_before;
    else if (c-a>50000) ++ac_during;
  }
  void print(U k,std::ostream& out) const {
    out<<"binding_pressure="<<k<<" bc_by_late_ab=";
    for (U i=0;i<total.size();++i) out<<(i?",":"")<<slow[i]<<"/"<<total[i];
    out<<" overlap="<<overlap_slow<<"/"<<overlap
       <<" ac_before="<<ac_before<<" ac_during="<<ac_during<<" phase_50us=";
    for (U i=0;i<starts.size();++i) out<<(i?",":"")<<misses[i]<<"/"<<starts[i];
    out<<'\n';
  }
};

class QuoteFeed {
  struct Sample { U a{},b{},c{},d{}; };
  std::vector<Quote> ticks_;
  std::vector<Sample> samples_;
  alignas(64) std::atomic<U> published_{};
  U start_{};
  ServiceThreadV1 thread_;
public:
  QuoteFeed(const Scenario& s,const Config& first,U term,U segments)
      :ticks_(s.count()*segments),samples_(ticks_.size()) {
    auto config=first;
    for (U n=0;n<segments;++n) {
      if (n) config=S::successor(config,s.trading_day(term+n)).value();
      for (U i=0;i<s.count();++i) {
        const auto& p=config.partitions[i%s.routes()];
        const U t=s.start(term+n)+10*i;
        ticks_[n*s.count()+i]={p.strategy.source,i/s.routes()+1,7,p.scope.instrument_id,t+1,t+2,
              {2,1,std::uint32_t(p.scope.trading_day)},98,99,2,4};
      }
    }
  }
  void publish(U us,bool dedicated=false,bool sibling=false) {
    // A dedicated short-period publisher can poll its own clock without
    // 4000 timer wakeups/s. Shared CPUs and long waits retain the sleep.
    thread_.start([this,us,dedicated,sibling](const std::atomic<bool>& stop){
      const auto start=Clock::now();
      start_=U(std::chrono::duration_cast<std::chrono::nanoseconds>(start.time_since_epoch()).count());
      for (U i=0;i<ticks_.size() && !stop;++i) {
        if (us) {
          const auto target=start+std::chrono::microseconds(i*us);
          wait_for_tick(target,us,dedicated,sibling);
        }
        samples_[i].a=elapsed_ns();
        published_.store(i+1,std::memory_order_release);
      }
    });
  }
  bool arrived(U index) const { return index<published_.load(std::memory_order_acquire); }
  // Reuse the IBKR idle cadence across lanes. Only hint owner-private
  // buffers. Never consume the next input or delay a published backlog.
  void wait(U index,auto warm) const {
    if (arrived(index)) return;
    warm();
    U spins=0;
    while (!arrived(index)) {
      if (++spins%1024==0) warm();
      relax_cpu();
    }
  }
  const Quote& tick(U index) const { return ticks_[index]; }
  U record(U index,U b,U c,U d) {
    auto& m=samples_[index];
    m.b=b;m.c=c;m.d=d;
    return m.a;
  }
  bool validate(bool enforce,const Scenario& s,bool per_binding=false) {
    thread_.join();
    const auto count=samples_.size();
    require(count==200000 && published_==count,"incomplete workload");
    U first=0,peak=0;
    std::vector<U> distribution(count);
    for (U i=0;i<count;++i) {
      const auto& m=samples_[i];
      require(m.a>=start_ && m.a<=m.b && m.b<=m.c && m.c<=m.d &&
              (!i || samples_[i-1].d<=m.d),"nonmonotonic sample");
      while (m.d-samples_[first].d>=1000000000) ++first;
      peak=std::max(peak,i+1-first);
    }
    // All diagnostics run after the producer joins. AB uses the order
    // budget as a diagnostic line only, never as a fourth acceptance gate.
    const auto tails=[](const auto& values,U budget) {
      const U n=values.size();
      std::cout<<" p9999_ns="<<values[n*9999/10000]<<" max_ns="<<values.back()
               <<" budget_ns="<<budget<<" over_budget="
               <<(values.end()-std::upper_bound(values.begin(),values.end(),budget));
    };
    const auto stage=[&](const char* name,U budget,auto delta) {
      for (U i=0;i<count;++i) distribution[i]=delta(samples_[i]);
      std::sort(distribution.begin(),distribution.end());
      U p99=distribution[count*99/100];
      std::cout<<"application_stage="<<name<<" n="<<count<<" p50_ns="<<distribution[count/2]
               <<" p99_ns="<<p99<<" p999_ns="<<distribution[count*999/1000];
      tails(distribution,budget);
      std::cout<<'\n';
      return p99;
    };
    stage("AB",50000,[](Sample m){return m.b-m.a;});
    const U core=stage("BC",10000,[](Sample m){return m.c-m.b;});
    const U order=stage("AC",50000,[](Sample m){return m.c-m.a;});
    const U counter=stage("AD",100000,[](Sample m){return m.d-m.a;});
    // Diagnose periodic interference offline. The gate above always
    // uses every sample, including timeouts and boundary transitions.
    std::array<U,20> total{},slow{};
    for (const auto& m:samples_) {
      const auto bin=CorePhase::window(m.b);
      ++total[bin];
      slow[bin]+=CorePhase::over(m.b,m.c);
    }
    std::cout<<"application_core_over_10us_by_phase_50us=";
    for (U i=0;i<total.size();++i) std::cout<<(i?",":"")<<slow[i]<<"/"<<total[i];
    std::cout<<'\n';
    if (per_binding) CoreCadence::report_bc(samples_,distribution,std::cout);
    // The first slow indices help distinguish periodic stalls from binding
    // or index-dependent work. All samples above still determine the gate.
    U shown=0;
    std::cout<<"application_slow_bc=";
    for (U i=0;i<count && shown<64;++i) {
      const auto& m=samples_[i];
      if (!CorePhase::over(m.b,m.c)) continue;
      std::cout<<(shown++ ? "," : "")<<i<<":"<<m.c-m.b<<":"<<m.b%1000000;
    }
    std::cout<<'\n';
    require(s.routes() && !(count%s.routes()),"incomplete routing cycle");
    bool routes_ok=true;
    std::vector<U> per(count/s.routes());
    for (U k=0;k<s.routes();++k) {
      // Rows partition all BC samples by start phase and crossing of a
      // millisecond boundary. A crossing alone does not establish cause.
      std::array<U,4> starts{},over{};
      BindingPressure pressure;
      U worst=k;
      for (U i=k;i<count;i+=s.routes()) {
        const auto& m=samples_[i];
        if (per_binding)
          pressure.record(start_+i*s.interval_us*1000,m.a,m.b,m.c,i ? samples_[i-1].d : 0);
        if (m.c-m.b>samples_[worst].c-samples_[worst].b) worst=i;
        const auto bin=CorePhase::bucket(m.b,m.c);
        ++starts[bin];
        over[bin]+=CorePhase::over(m.b,m.c);
      }
      if (per_binding) {
        pressure.print(k,std::cout);
        const auto& m=samples_[worst];
        std::cout<<"binding_bc_peak="<<k<<" index="<<worst<<" ab_ns="<<m.b-m.a
                 <<" bc_ns="<<m.c-m.b<<" cd_ns="<<m.d-m.c<<" ad_ns="<<m.d-m.a
                 <<" b_phase_ns="<<m.b%1000000<<'\n';
      }
      std::cout<<"binding_core_phase="<<k<<" over_total=";
      for (U i=0;i<starts.size();++i) std::cout<<(i?",":"")<<over[i]<<"/"<<starts[i];
      std::cout<<'\n';
      auto tail=[&](const char* name,U budget,auto split) {
        for (U i=0;i<per.size();++i) per[i]=split(samples_[i*s.routes()+k]);
        std::sort(per.begin(),per.end());
        std::cout<<"binding_tail="<<k<<" stage="<<name<<" n="<<per.size()
                 <<" p99_ns="<<per[per.size()*99/100]<<" p999_ns="<<per[per.size()*999/1000];
        tails(per,budget);
        std::cout<<'\n';
        return per[per.size()*99/100];
      };
      tail("AB",50000,[](Sample m){return m.b-m.a;});
      const U bc=tail("BC",10000,[](Sample m){return m.c-m.b;});
      const U ac=tail("AC",50000,[](Sample m){return m.c-m.a;});
      const U ad=tail("AD",100000,[](Sample m){return m.d-m.a;});
      const bool ok=latency_pass(bc,ac,ad);
      routes_ok&=ok;
      std::cout<<"application_route="<<k<<" n="<<per.size()
               <<" BC_ns="<<bc<<" AC_ns="<<ac<<" AD_ns="<<ad
               <<" route_performance="<<(ok?"passed":"missed")<<'\n';
    }
    if (per_binding) std::cout<<"binding_count="<<s.routes()
        <<" binding_gate="<<(routes_ok?"passed":"missed")<<'\n';
    for (U i=0;i<count;++i) distribution[i]=samples_[i].a-start_-i*s.interval_us*1000;
    std::sort(distribution.begin(),distribution.end());
    std::cout<<"application_wakeup_p99_ns="<<distribution[count*99/100]
             <<" max_ns="<<distribution.back()<<'\n';
    const auto duration=samples_.back().d-start_;
    const bool passed=latency_pass(core,order,counter) && (!per_binding || routes_ok) &&
                      peak>=4000 && duration<51000000000ULL;
    std::cout<<"application_orders="<<count<<" slots=500000 peak_accepted="<<peak
             <<" accepted_ns="<<duration<<" application_functional=passed performance="
             <<(passed?"passed":"missed")<<" enforce_performance="<<enforce<<'\n';
    return !enforce || passed;
  }
};
}
