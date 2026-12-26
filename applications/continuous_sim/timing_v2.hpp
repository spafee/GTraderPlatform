#pragma once
#include "scene_v2.hpp"
#include "supervisor_v1.hpp"

#if defined(__linux__)
#include <sched.h>
#endif

namespace {
// Preserve the inherited mask. In the capacity run only, keep the busy
// polling order loop off the CPUs used by asynchronous workers. This is
// user-space affinity within the runner, not resource isolation.
class Placement final {
#if defined(__linux__)
  cpu_set_t inherited_{},owner_{},producer_{},workers_{};
  bool changed_{};
#endif
public:
  explicit Placement(bool enabled) {
#if defined(__linux__)
    if (!enabled || sched_getaffinity(0,sizeof(inherited_),&inherited_) ||
        CPU_COUNT(&inherited_)<2) return;
    workers_=inherited_;
    // Leave the lowest CPUs for control and I/O. Give the producer its
    // own CPU when at least two workers can still run concurrently.
    for (int i=CPU_SETSIZE-1;i>=0;--i) if (CPU_ISSET(i,&inherited_)) {
      if (!CPU_COUNT(&owner_)) {
        CPU_SET(i,&owner_);
        CPU_CLR(i,&workers_);
      } else {
        if (CPU_COUNT(&workers_)>=3) {
          CPU_SET(i,&producer_);
          CPU_CLR(i,&workers_);
        }
        break;
      }
    }
    changed_=sched_setaffinity(0,sizeof(workers_),&workers_)==0;
    std::cout<<"allowed_cpus="<<CPU_COUNT(&inherited_)<<" placement="<<changed_
             <<" dedicated_feed="<<(changed_ && CPU_COUNT(&producer_))<<'\n';
#else
    (void)enabled;
#endif
  }
  // Set the inherited mask immediately before creating the feed thread.
  void producer() const {
#if defined(__linux__)
    if (changed_ && CPU_COUNT(&producer_))
      require(!sched_setaffinity(0,sizeof(producer_),&producer_),"publisher placement");
#endif
  }
  void enter() const {
#if defined(__linux__)
    if (changed_) require(!sched_setaffinity(0,sizeof(owner_),&owner_),"order placement");
#endif
  }
  void leave() const {
#if defined(__linux__)
    if (changed_) require(!sched_setaffinity(0,sizeof(workers_),&workers_),"worker placement");
#endif
  }
  ~Placement() {
#if defined(__linux__)
    if (changed_) (void)sched_setaffinity(0,sizeof(inherited_),&inherited_);
#endif
  }
};
U elapsed_ns() {
  return U(std::chrono::duration_cast<std::chrono::nanoseconds>(
      Clock::now().time_since_epoch()).count());
}
inline void relax_cpu() {
#if defined(__x86_64__)
  __builtin_ia32_pause();
#elif defined(__aarch64__)
  __asm__ volatile("yield");
#endif
}

// A bounded published prefix. A timed run uses a single independent producer
// even during changes of day, account settlement and segment retirement.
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
  void publish(U us) {
    thread_.start([this,us](const std::atomic<bool>& stop){
      const auto start=Clock::now();
      start_=U(std::chrono::duration_cast<std::chrono::nanoseconds>(start.time_since_epoch()).count());
      for (U i=0;i<ticks_.size() && !stop;++i) {
        if (us) {
          const auto target=start+std::chrono::microseconds(i*us);
          if (us>=150) std::this_thread::sleep_until(target-100us);
          while (Clock::now()<target) relax_cpu();
        }
        samples_[i].a=elapsed_ns();
        published_.store(i+1,std::memory_order_release);
      }
    });
  }
  bool arrived(U index) const { return index<published_.load(std::memory_order_acquire); }
  const Quote& tick(U index) const { return ticks_[index]; }
  U record(U index,U b,U c,U d) {
    auto& m=samples_[index];
    m.b=b;m.c=c;m.d=d;
    return m.a;
  }
  bool validate(bool enforce,const Scenario& s) {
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
    const auto stage=[&](const char* name,auto delta) {
      for (U i=0;i<count;++i) distribution[i]=delta(samples_[i]);
      std::sort(distribution.begin(),distribution.end());
      U p99=distribution[count*99/100];
      std::cout<<"application_stage="<<name<<" n="<<count<<" p50_ns="<<distribution[count/2]
               <<" p99_ns="<<p99<<" p999_ns="<<distribution[count*999/1000]
               <<" max_ns="<<distribution.back()<<'\n';
      return p99;
    };
    stage("AB",[](Sample m){return m.b-m.a;});
    const U core=stage("BC",[](Sample m){return m.c-m.b;});
    const U order=stage("AC",[](Sample m){return m.c-m.a;});
    const U counter=stage("AD",[](Sample m){return m.d-m.a;});
    // Diagnose periodic interference offline. The gate above always
    // uses every sample, including timeouts and boundary transitions.
    std::array<U,20> total{},slow{};
    for (const auto& m:samples_) {
      const auto bin=(m.b%1000000)/50000;
      ++total[bin];
      slow[bin]+=m.c-m.b>10000;
    }
    std::cout<<"application_core_over_10us_by_phase_50us=";
    for (U i=0;i<total.size();++i) std::cout<<(i?",":"")<<slow[i]<<"/"<<total[i];
    std::cout<<'\n';
    std::vector<U> per(count/s.routes());
    for (U k=0;k<s.routes();++k) {
      auto tail=[&](auto split) {
        for (U i=0;i<per.size();++i) per[i]=split(samples_[i*s.routes()+k]);
        std::sort(per.begin(),per.end());
        return per[per.size()*99/100];
      };
      std::cout<<"application_route="<<k<<" n="<<per.size()
               <<" BC_ns="<<tail([](Sample m){return m.c-m.b;})
               <<" AC_ns="<<tail([](Sample m){return m.c-m.a;})
               <<" AD_ns="<<tail([](Sample m){return m.d-m.a;})<<'\n';
    }
    for (U i=0;i<count;++i) distribution[i]=samples_[i].a-start_-i*s.interval_us*1000;
    std::sort(distribution.begin(),distribution.end());
    std::cout<<"application_wakeup_p99_ns="<<distribution[count*99/100]
             <<" max_ns="<<distribution.back()<<'\n';
    const auto duration=samples_.back().d-start_;
    const bool passed=core<=10000 && order<=50000 && counter<=100000 &&
                      peak>=4000 && duration<51000000000ULL;
    std::cout<<"application_orders="<<count<<" slots=500000 peak_accepted="<<peak
             <<" accepted_ns="<<duration<<" application_functional=passed performance="
             <<(passed?"passed":"missed")<<" enforce_performance="<<enforce<<'\n';
    return !enforce || passed;
  }
};
}
