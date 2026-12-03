#pragma once

#include <atomic>
#include <cstdint>

namespace gtrader::runtime {

// One producer enters a bounded submission region. Management may close
// admission concurrently. The object must outlive its ticket and all calls.
class SingleProducerAdmissionV1 {
  static constexpr std::uint8_t kClosed=1;
  static constexpr std::uint8_t kEntered=2;
  using State=std::atomic<std::uint8_t>;
  static_assert(State::is_always_lock_free);
  State state_{};

public:
  class Ticket {
    friend class SingleProducerAdmissionV1;
    State* state_{};
    explicit Ticket(State* state) noexcept : state_(state) {}

  public:
    Ticket(const Ticket&)=delete;
    Ticket& operator=(const Ticket&)=delete;

    ~Ticket() noexcept {
      if (state_) state_->fetch_and(kClosed,std::memory_order_release);
    }

    [[nodiscard]] explicit operator bool() const noexcept { return state_; }
  };

  [[nodiscard]] Ticket try_enter() noexcept {
    std::uint8_t open_idle=0;
    const bool entered=state_.compare_exchange_strong(
        open_idle,kEntered,std::memory_order_acq_rel,std::memory_order_relaxed);
    return Ticket(entered ? &state_ : nullptr);
  }

  void close() noexcept {
    state_.fetch_or(kClosed,std::memory_order_acq_rel);
  }

  [[nodiscard]] bool closed() const noexcept {
    return (state_.load(std::memory_order_acquire)&kClosed)!=0;
  }

  // The acquire read observes writes published before the last ticket exits.
  [[nodiscard]] bool close_complete() const noexcept {
    return state_.load(std::memory_order_acquire)==kClosed;
  }
};

} // namespace gtrader::runtime
