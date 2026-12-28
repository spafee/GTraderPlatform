#pragma once
// Diagnostic-only instrumentation. Its extra clock calls change timing, so
// these runs cannot serve as performance acceptance evidence.
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <time.h>

namespace counter_cpu_diagnostic {
using N = std::uint64_t;
inline N now() {
  timespec t{};
  if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t)) std::abort();
  return N(t.tv_sec)*1000000000ULL+N(t.tv_nsec);
}
struct Stats {
  struct Example { N index,wall,cpu,phase; };
  std::array<Example,24> examples{};
  N count{},slow{},slow_cpu{},wall_minus_cpu_5us{},shown{};
  void add(N start,N b,N c) {
    const N end=now();
    if (end<start || c<b) std::abort();
    const N wall=c-b,cpu=end-start;
    if (wall>10000) {
      ++slow;
      slow_cpu+=cpu>10000;
      wall_minus_cpu_5us+=wall>cpu && wall-cpu>5000;
      if (shown<examples.size()) examples[shown++]={count,wall,cpu,b%1000000};
    }
    ++count;
  }
  ~Stats() {
    std::printf("cpu_diagnostic samples=%llu wall_slow=%llu slow_cpu=%llu wall_minus_cpu_5us=%llu\\n",
      (unsigned long long)count,(unsigned long long)slow,(unsigned long long)slow_cpu,
      (unsigned long long)wall_minus_cpu_5us);
    for (N i=0;i<shown;++i) {
      const auto e=examples[i];
      std::printf("cpu_example index=%llu wall_ns=%llu cpu_ns=%llu phase_ns=%llu\\n",
        (unsigned long long)e.index,(unsigned long long)e.wall,(unsigned long long)e.cpu,
        (unsigned long long)e.phase);
    }
  }
};
inline void finish(N start,N b,N c) {
  static Stats stats;
  stats.add(start,b,c);
}
}
