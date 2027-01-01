#pragma once
#include <chrono>
#include <cstdio>
#include <vector>
#include <fstream>
#include <stdexcept>
#include <string>
#if defined(__linux__)
#include <sched.h>
#endif

namespace gtrader::continuous_sim {
// Polling the clock on an SMT sibling competes with the owner. Keep
// polling lightly until the final 10 us, then use single pauses. Never
// rebase a deadline on a previous wake-up, including after a late tick.
inline void poll_release(auto due,bool sibling,auto now,auto pause) {
  if (sibling)
    while (now()<due-std::chrono::microseconds(10))
      for (int spin=0;spin<8;++spin) pause();
  while (now()<due) pause();
}

// The overlapping controller still drains the preceding segment while
// accepting the next one. Reserve background CPUs before placing the feed.
constexpr std::size_t continuous_writer_cpus(bool overlap) noexcept {
  return overlap ? 2 : 1;
}

struct LogicalCpu {
  int id,package,core;
  bool sibling(const LogicalCpu& other) const {
    return package>=0 && core>=0 && package==other.package && core==other.core;
  }
};
struct CpuPlan {
  int owner=-1,publisher=-1;
  std::vector<int> workers;
  bool sibling_feed{};
};
// Input is the inherited affinity in ascending CPU order. If the owner
// has a whole physical core available, keep its SMT siblings off storage.
// Never strand the writer or assign a polling publisher to its last CPU.
inline CpuPlan plan_placement(const std::vector<LogicalCpu>& allowed,
                              std::size_t writer_cpus=1) {
  if (allowed.size()<2) return {};
  CpuPlan plan;
  const auto owner=allowed.back();
  plan.owner=owner.id;
  for (const auto& cpu:allowed)
    if (cpu.id!=owner.id && !owner.sibling(cpu)) plan.workers.push_back(cpu.id);
  if (plan.workers.empty()) {
    for (const auto& cpu:allowed) if (cpu.id!=owner.id) plan.workers.push_back(cpu.id);
  } else if (allowed.size()>=4 && plan.workers.size()>=2 && plan.workers.size()>writer_cpus) {
    plan.publisher=plan.workers.back();
    plan.workers.pop_back();
  } else if (plan.workers.size()>=2 && plan.workers.size()==writer_cpus) {
    // Two physical cores with SMT and two journal streams: keep both
    // background CPUs. The independent polling feed must not sleep on a
    // saturated writer queue. Use the otherwise idle owner sibling only.
    for (const auto& cpu:allowed)
      if (cpu.id!=owner.id && owner.sibling(cpu)) {
        plan.publisher=cpu.id;
        plan.sibling_feed=true;
      }
  }
  return plan;
}

// Preserve the inherited mask. When enabled, keep the busy
// polling order loop off the CPUs used by asynchronous workers. This is
// user-space affinity within the runner, not resource isolation.
class Placement final {
  bool changed_{},sibling_feed_{};
#if defined(__linux__)
  cpu_set_t inherited_{},owner_{},producer_{},workers_{};
  static void apply(const cpu_set_t& cpus) {
    if (sched_setaffinity(0,sizeof(cpus),&cpus)) throw std::runtime_error("thread placement");
  }
  static int topology(int cpu,const char* field) {
    int value=-1;
    std::ifstream in("/sys/devices/system/cpu/cpu"+std::to_string(cpu)+"/topology/"+field);
    return in>>value ? value : -1;
  }
#endif
public:
  explicit Placement(bool enabled,std::size_t writer_cpus=1) {
#if defined(__linux__)
    if (!enabled || sched_getaffinity(0,sizeof(inherited_),&inherited_) ||
        CPU_COUNT(&inherited_)<2) return;
    std::vector<LogicalCpu> allowed;
    for (int i=0;i<CPU_SETSIZE;++i) if (CPU_ISSET(i,&inherited_))
      allowed.push_back({i,topology(i,"physical_package_id"),topology(i,"core_id")});
    const auto plan=plan_placement(allowed,writer_cpus);
    CPU_SET(plan.owner,&owner_);
    if (plan.publisher>=0) CPU_SET(plan.publisher,&producer_);
    for (int cpu:plan.workers) CPU_SET(cpu,&workers_);
    changed_=sched_setaffinity(0,sizeof(workers_),&workers_)==0;
    sibling_feed_=changed_ && plan.sibling_feed;
    std::printf("allowed_cpus=%d placement=%d dedicated_feed=%d owner_cpu=%d publisher_cpu=%d worker_cpus=%d sibling_feed=%d\n",
                CPU_COUNT(&inherited_),int(changed_),int(changed_ && CPU_COUNT(&producer_)),
                plan.owner,plan.publisher,CPU_COUNT(&workers_),int(sibling_feed_));
#else
    (void)enabled;
    (void)writer_cpus;
#endif
  }
  Placement(const Placement&)=delete;
  Placement& operator=(const Placement&)=delete;
  bool applied() const noexcept { return changed_; }
  bool sibling_feed() const noexcept { return sibling_feed_; }
  bool dedicated_feed() const noexcept {
#if defined(__linux__)
    return changed_ && CPU_COUNT(&producer_);
#else
    return false;
#endif
  }
  // Set the inherited mask immediately before creating the feed thread.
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
  // Standby threads inherit the launching thread's mask. A supervisor
  // may launch one before, during or after the polling loop.
  template<class Launch>
  bool launch_worker(Launch launch) const {
#if defined(__linux__)
    if (changed_) {
      cpu_set_t previous{};
      if (sched_getaffinity(0,sizeof(previous),&previous))
        throw std::runtime_error("worker placement");
      if (!CPU_EQUAL(&previous,&workers_)) {
        apply(workers_);
        bool started;
        try { started=launch(); }
        catch (...) { apply(previous);throw; }
        apply(previous);
        return started;
      }
    }
#endif
    return launch();
  }
  ~Placement() {
#if defined(__linux__)
    if (changed_) (void)sched_setaffinity(0,sizeof(inherited_),&inherited_);
#endif
  }
};
} // namespace gtrader::continuous_sim
