#pragma once

#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <string>
#include <string_view>
#include <unistd.h>

inline bool measure_risk_owner_latency() {
  return std::getenv("GTRADER_MEASURE_RISK_OWNER_LATENCY")!=nullptr;
}

class RiskOwnerLatencySample {
  using Clock=std::chrono::steady_clock;
  std::chrono::nanoseconds elapsed_{};
  bool enabled_{measure_risk_owner_latency()};

public:
  template<typename Action>
  auto measure(Action action) {
    if (!enabled_) return action();
    const auto start=Clock::now();
    auto result=action();
    elapsed_=std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-start);
    return result;
  }

  void report(std::string_view label) const {
    if (enabled_)
      std::fprintf(stderr,"grc2_risk_latency_ns %.*s=%lld\n",
          static_cast<int>(label.size()),label.data(),
          static_cast<long long>(elapsed_.count()));
  }
};

template<typename Action>
auto trace_risk_owner(bool enabled,std::string_view label,Action action,
                           bool inject=false) {
  if (!enabled) {
    RiskOwnerLatencySample sample;
    auto result=sample.measure(action);
    sample.report(label);
    return result;
  }
  const auto begin="GTRADER_RISK_BEGIN:"+std::string(label)+"\n";
  const auto end="GTRADER_RISK_END:"+std::string(label)+"\n";
  assert(::write(STDERR_FILENO,begin.data(),begin.size())==
         static_cast<ssize_t>(begin.size()));
  if (inject && std::getenv("GTRADER_TRACE_INJECT_RISK_IO")) {
    const int fd=::open("/dev/null",O_RDONLY|O_CLOEXEC);
    assert(fd>=0 && ::close(fd)==0);
  }
  auto result=action();
  assert(::write(STDERR_FILENO,end.data(),end.size())==
         static_cast<ssize_t>(end.size()));
  return result;
}
