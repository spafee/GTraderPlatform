#pragma once
#include <gtrader/runtime/service_thread_v1.hpp>
#include <chrono>
#include <atomic>
#include <cstdint>

namespace gtrader::runtime {
// Single owner publishes only complete business boundaries. Superseded
// requests may coalesce. A stopped or failed worker never grants authority.
class CheckpointServiceV1 final {
  using U=std::uint64_t;
  std::atomic<U> target_{},completed_{},images_{};
  std::atomic<bool> failed_{};
  ServiceThreadV1 worker_;
public:
  // progress returns the contiguous durable cursor, or nullopt on failure.
  // persist runs only on the worker and must extend the preceding image.
  template<class Progress,class Persist>
  CheckpointServiceV1(Progress progress,Persist persist) {
    worker_.start([this,progress,persist](const auto& stop) noexcept {
      try {
        U done=0,observed=0;
        for (;;) {
          const bool draining=stop.load();
          const U next=target_.load();
          if (next==done && draining) return;
          if (next>done) {
            const auto cursor=progress();
            // A confirmed prefix cannot shrink within one journal, even
            // when the shorter prefix still covers the requested image.
            if (!cursor || *cursor<observed || (draining && *cursor<next)) break;
            observed=*cursor;
            if (*cursor>=next) {
              if (!persist(done,next)) break;
              completed_=done=next;
              ++images_;
              continue;
            }
          }
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
      } catch (...) {}
      failed_=true;
    });
  }
  bool request(U ordinal) noexcept {
    if (failed_ || ordinal<=target_.load() || !worker_.joinable()) return false;
    target_.store(ordinal);
    return true;
  }
  U images() const noexcept { return images_.load(); }
  U completed() const noexcept { return completed_.load(); }
  bool failed() const noexcept { return failed_.load(); }
  // Cold coordinator, after the durable cursor stops advancing.
  bool drain() {
    worker_.request_stop();
    worker_.join();
    return !failed_ && completed_.load()==target_.load();
  }
};
}
