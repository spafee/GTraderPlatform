#pragma once
#include <cstdio>
#include <fstream>
#include <stdexcept>
#include <string>
#if defined(__linux__)
#include <sched.h>
#endif

namespace gtrader::continuous_sim {
// Preserve the inherited mask. In the capacity run only, keep the busy
// polling order loop off the CPUs used by asynchronous workers. This is
// user-space affinity within the runner, not resource isolation.
class Placement final {
#if defined(__linux__)
  cpu_set_t inherited_{},owner_{},producer_{},workers_{};
  bool changed_{};
  static void apply(const cpu_set_t& cpus) {
    if (sched_setaffinity(0,sizeof(cpus),&cpus)) throw std::runtime_error("thread placement");
  }
  static int core(int cpu) {
    int value=-1;
    std::ifstream in("/sys/devices/system/cpu/cpu"+std::to_string(cpu)+"/topology/core_id");
    return in>>value ? value : -1;
  }
#endif
public:
  explicit Placement(bool enabled) {
#if defined(__linux__)
    if (!enabled || sched_getaffinity(0,sizeof(inherited_),&inherited_) ||
        CPU_COUNT(&inherited_)<2) return;
    workers_=inherited_;
    // Keep the busy owner away from the first CPU and its control tasks.
    // Prefer an independent physical core for the publisher. Topology is
    // read once before starting the workers, never while trading.
    int owner=-1;
    for (int i=CPU_SETSIZE-1;i>=0;--i) if (CPU_ISSET(i,&inherited_)) {
      owner=i;
      CPU_SET(i,&owner_);
      CPU_CLR(i,&workers_);
      break;
    }
    if (CPU_COUNT(&workers_)>=3) {
      const auto owner_core=core(owner);
      for (int i=CPU_SETSIZE-1;i>=0;--i) if (CPU_ISSET(i,&workers_)) {
        if (owner_core>=0 && core(i)==owner_core) continue;
        CPU_SET(i,&producer_);
        CPU_CLR(i,&workers_);
        break;
      }
    }
    changed_=sched_setaffinity(0,sizeof(workers_),&workers_)==0;
    std::printf("allowed_cpus=%d placement=%d dedicated_feed=%d owner_cpu=%d\n",
                CPU_COUNT(&inherited_),int(changed_),int(changed_ && CPU_COUNT(&producer_)),owner);
#else
    (void)enabled;
#endif
  }
  Placement(const Placement&)=delete;
  Placement& operator=(const Placement&)=delete;
  // Set the inherited mask immediately before creating the feed thread.
  bool dedicated_feed() const noexcept {
#if defined(__linux__)
    return changed_ && CPU_COUNT(&producer_);
#else
    return false;
#endif
  }
  void producer() const {
#if defined(__linux__)
    if (changed_ && CPU_COUNT(&producer_))
      apply(producer_);
#endif
  }
  void enter() const {
#if defined(__linux__)
    if (changed_) apply(owner_);
#endif
  }
  void leave() const {
#if defined(__linux__)
    if (changed_) apply(workers_);
#endif
  }
  ~Placement() {
#if defined(__linux__)
    if (changed_) (void)sched_setaffinity(0,sizeof(inherited_),&inherited_);
#endif
  }
};
} // namespace gtrader::continuous_sim
