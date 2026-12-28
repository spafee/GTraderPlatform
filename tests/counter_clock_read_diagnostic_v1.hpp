#pragma once
// Hosted x86 diagnostic only. The fences change the measured workload.
// Never use these runs as acceptance evidence.
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>

namespace counter_clock_diagnostic {
using N=std::uint64_t;
struct Stamp { N ns,cycles; };
inline N tsc_begin() {
  unsigned lo,hi;
  __asm__ volatile("lfence; rdtsc" : "=a"(lo),"=d"(hi) :: "memory");
  return (N(hi)<<32)|lo;
}
inline N tsc_end() {
  unsigned lo,hi,aux;
  __asm__ volatile("rdtscp; lfence" : "=a"(lo),"=d"(hi),"=c"(aux) :: "memory");
  return (N(hi)<<32)|lo;
}
inline Stamp read() {
  const N before=tsc_begin();
  const N ns=N(std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count());
  const N after=tsc_end();
  return {ns,after-before};
}
struct Stats {
  struct Example { N index,wall,clock,phase,quote,submit; };
  std::array<Example,24> examples{};
  N count{},slow{},slow_clock{},both{},max_clock{},shown{},slow_quote{},slow_submit{};
  void add(N b,Stamp end,N quote=0,N submit=0) {
    const N wall=end.ns-b;
    ++count;
    max_clock=std::max(max_clock,end.cycles);
    slow_clock+=end.cycles>10000;
    if (wall>10000) {
      ++slow;
      slow_quote+=quote>10000;
      slow_submit+=submit>10000;
      both+=end.cycles>10000;
      if (shown<examples.size()) examples[shown++]={count-1,wall,end.cycles,b%1000000,quote,submit};
    }
  }
  ~Stats() {
    std::printf("clock_read_diagnostic samples=%llu wall_slow=%llu clock_slow=%llu both=%llu max_cycles=%llu slow_quote=%llu slow_submit=%llu\n",
      (unsigned long long)count,(unsigned long long)slow,(unsigned long long)slow_clock,
      (unsigned long long)both,(unsigned long long)max_clock,
      (unsigned long long)slow_quote,(unsigned long long)slow_submit);
    for (N i=0;i<shown;++i) {
      const auto e=examples[i];
      std::printf("clock_read_example index=%llu wall_ns=%llu clock_cycles=%llu phase_ns=%llu quote_cycles=%llu submit_cycles=%llu\n",
        (unsigned long long)e.index,(unsigned long long)e.wall,(unsigned long long)e.clock,
        (unsigned long long)e.phase,(unsigned long long)e.quote,(unsigned long long)e.submit);
    }
  }
};
inline void finish(N b,Stamp end,N quote=0,N submit=0) {
  static Stats stats;
  stats.add(b,end,quote,submit);
}
}
