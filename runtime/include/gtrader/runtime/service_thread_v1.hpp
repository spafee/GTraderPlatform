#pragma once
#include <atomic>
#include <cstdint>
#include <stdexcept>
#include <thread>
#include <utility>

namespace gtrader::runtime {
// Single coordinator. A worker observes cancellation and defines how to
// drain its own queue. Join alone waits for natural completion. One shot.
class ServiceThreadV1 final {
  std::atomic<bool> stop_{};
  std::thread thread_;
  bool started_{};
public:
  ServiceThreadV1()=default;
  template<class F> explicit ServiceThreadV1(F f) { start(std::move(f)); }
  template<class F> void start(F f) {
    if (started_ || stop_.load()) throw std::logic_error("service already started or stopped");
    thread_=std::thread([this,f=std::move(f)] { f(std::as_const(stop_)); });
    started_=true;
  }
  bool joinable() const noexcept { return thread_.joinable(); }
  void join() { if (joinable()) thread_.join(); }
  void request_stop() noexcept { stop_.store(true,std::memory_order_release); }
  ~ServiceThreadV1() { request_stop();join(); }
};

// All timestamps belong to a single monotonic clock. Polls may overlap
// across causes. A retry is not a recovery until the sampled value clears.
struct ServiceAlarmV1 {
  using U=std::uint64_t;
  U samples{},events{},duration_ns{},peak{},last{},last_recovery_ns{},since{};
  bool active{};
  void sample(U value,U at) noexcept {
    if (at<last) return;
    if (active) duration_ns+=at-last;
    if (value) {
      ++samples;
      if (!active) { ++events;since=at; }
      if (peak<value) peak=value;
    } else if (active) last_recovery_ns=at-since;
    active=value!=0;
    last=at;
  }
};
}
