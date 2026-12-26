#pragma once

#include <gtrader/runtime/hot_path_io_guard_v1.hpp>
#include <atomic>
#include <cstdint>
#include <thread>
#include <utility>

namespace gtrader::runtime {

// One cold consumer per stream. Storage adapters report a contiguous prefix
// only after sync. Drained additionally requires the adapter's final readback.
// These are local observations, never a lease, remote receipt or send permit.
class AsyncArchiveWorkerV1 final {
public:
  enum class State { Starting, Running, Failed, Drained };
  struct Progress {
    State state;
    std::uint64_t confirmed;
    std::uint64_t verified;
  };
  AsyncArchiveWorkerV1()=default;
  AsyncArchiveWorkerV1(const AsyncArchiveWorkerV1&)=delete;
  AsyncArchiveWorkerV1& operator=(const AsyncArchiveWorkerV1&)=delete;
  ~AsyncArchiveWorkerV1() { join(); }

  // Start and join belong to a single coordinator. The adapter and its
  // evidence must outlive join, including during exception unwinding.
  template<class Adapter> void start(Adapter adapter) {
    if (worker_.joinable() || state()!=State::Starting || closing() ||
        HotPathIoScopeV1::active()) { fail(); return; }
    worker_=std::thread([this,run=std::move(adapter)]() mutable {
      bool complete=false;
      try { complete=run(*this); } catch (...) {}
      auto expected=State::Running;
      if (!complete || !closing() ||
          !state_.compare_exchange_strong(expected,State::Drained,std::memory_order_acq_rel))
        fail();
    });
  }
  void fail() noexcept { state_.store(State::Failed,std::memory_order_release); }
  // Only the consumer advances this cursor. Identical observations on idle
  // polls are allowed. A gap or regression is terminal.
  [[nodiscard]] bool confirm(std::uint64_t previous,std::uint64_t through) noexcept {
    if (through<previous || previous!=confirmed_.load(std::memory_order_relaxed)) {
      fail();
      return false;
    }
    // The single consumer only transitions Starting once. Avoid taking
    // write ownership of the health cache line on every idle poll.
    auto observed=state();
    if (observed!=State::Running && (observed!=State::Starting ||
        !state_.compare_exchange_strong(observed,State::Running,std::memory_order_acq_rel))) return false;
    if (previous!=through) confirmed_.store(through,std::memory_order_release);
    return true;
  }
  [[nodiscard]] State state() const noexcept { return state_.load(std::memory_order_acquire); }
  [[nodiscard]] Progress progress() const noexcept {
    const auto s=state();
    const auto count=confirmed_.load(std::memory_order_acquire);
    return {s,count,s==State::Drained ? count : 0};
  }
  [[nodiscard]] bool closing() const noexcept { return closing_.load(std::memory_order_acquire); }
  void request_stop() noexcept { closing_.store(true,std::memory_order_release); }
  void join() noexcept {
    request_stop();
    if (worker_.joinable()) worker_.join();
  }
private:
  std::atomic<State> state_{State::Starting};
  std::atomic<bool> closing_{false};
  alignas(64) std::atomic<std::uint64_t> confirmed_{};
  std::thread worker_;
};
} // namespace gtrader::runtime
