#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <thread>
#include <unistd.h>

namespace gtrader::runtime {

// Only the constructing thread may lend a batch. Three helpers and the
// caller run one lane each. No file or comparison result survives a batch.
class JournalReadTeamV1 final {
public:
  static constexpr std::size_t lanes=4;
  using Compare=void (*)(void*,std::size_t) noexcept;
  JournalReadTeamV1() {
    try {
      for (std::size_t i=0;i<workers_.size();++i)
        workers_[i]=std::thread([this,i] { worker(i); });
    } catch (...) {
      stop();
      throw;
    }
  }
  ~JournalReadTeamV1() { stop(); }
  JournalReadTeamV1(const JournalReadTeamV1&)=delete;
  JournalReadTeamV1& operator=(const JournalReadTeamV1&)=delete;

  [[nodiscard]] bool available() const noexcept {
    return ::getpid()==process_ && owner_==std::this_thread::get_id() && !batch_;
  }
  [[nodiscard]] bool run(void* batch,Compare compare) noexcept {
    if (!available() || !batch || !compare) return false;
    batch_=batch;
    compare_=compare;
    remaining_.store(workers_.size(),std::memory_order_relaxed);
    phase_.fetch_xor(1,std::memory_order_release);
    phase_.notify_all();
    compare(batch,workers_.size());
    // Each helper releases its result before decrementing. Drain even
    // when comparison failed, before returning any borrowed descriptor.
    while (const auto count=remaining_.load(std::memory_order_acquire))
      remaining_.wait(count,std::memory_order_acquire);
    batch_=nullptr;
    compare_=nullptr;
    return true;
  }

private:
  std::array<std::thread,lanes-1> workers_;
  const pid_t process_=::getpid();
  const std::thread::id owner_=std::this_thread::get_id();
  void* batch_{};
  Compare compare_{};
  // No phase can change twice before each worker acknowledges it once.
  static constexpr std::uint32_t shutdown=2;
  std::atomic<std::uint32_t> phase_{0},remaining_{};

  void stop() noexcept {
    phase_.store(shutdown,std::memory_order_release);
    phase_.notify_all();
    for (auto& worker:workers_) if (worker.joinable()) worker.join();
  }
  void worker(std::size_t lane) noexcept {
    std::uint32_t seen=0;
    for (;;) {
      phase_.wait(seen,std::memory_order_acquire);
      seen=phase_.load(std::memory_order_acquire);
      if (seen==shutdown) return;
      compare_(batch_,lane);
      if (remaining_.fetch_sub(1,std::memory_order_acq_rel)==1) remaining_.notify_one();
    }
  }
};
} // namespace gtrader::runtime
