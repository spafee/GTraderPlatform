#pragma once

#include <gtrader/runtime/bounded_spsc_queue_v1.hpp>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <span>
#include <type_traits>
#include <utility>

namespace gtrader::execution_projection {

// Volatile SPSC transport. T is a value record with allocation-free moves and
// a writable uint64_t delivery_sequence. The owner tracks each order's share
// of the credits. This queue enforces the aggregate promise, including space
// for every promised sequence number. Only the next successful publish
// commits a reservation. A local acknowledgement carries no durability proof.
template<class T> class ProtectedBacklogV1 {
  using Status=runtime::QueueStatusV1;
  enum class Startup : std::uint8_t { Fresh,Restoring,Running };
  static constexpr auto last=std::numeric_limits<std::uint64_t>::max();
  static_assert(std::is_same_v<decltype(T::delivery_sequence),std::uint64_t>);
  static_assert(std::atomic<Startup>::is_always_lock_free &&
                std::atomic<bool>::is_always_lock_free &&
                std::atomic<std::uint64_t>::is_always_lock_free &&
                std::atomic<std::size_t>::is_always_lock_free);

  const std::size_t capacity_,high_,low_;
  runtime::BoundedSpscQueueV1<T> queue_;
  std::atomic<Startup> startup_{Startup::Fresh};
  std::size_t reserved_credits_{};  // Producer only, after a queue reservation.
  std::atomic<std::size_t> credits_{};
  std::atomic<std::uint64_t> published_{},resume_after_{},delivered_{};
  friend class MemorySidecarV1;
  // Allocate once at startup. A writer may outlive the owner and must never
  // signal a replacement constructed at the same address.
  const std::shared_ptr<std::atomic<bool>> failed_{std::make_shared<std::atomic<bool>>(false)};

  [[nodiscard]] bool reserve(std::size_t count,bool protection) noexcept {
    // This also checks producer identity and excludes nested reservations.
    if (queue_.try_reserve()!=Status::Ok) return false;
    const auto held=credits();
    const auto room=std::min<std::uint64_t>(capacity_-pending(),
        last-published_.load(std::memory_order_relaxed));
    if (protection ? (!count || count>held)
                   : (failed() || throttled() || held>=room || count>=room-held)) {
      (void)queue_.abort_reserved();
      return false;
    }
    reserved_credits_=protection ? held-count : held+count;
    startup_.store(Startup::Running,std::memory_order_release);
    return true;
  }

public:
  // With zero high and low the queue closes only at physical capacity and
  // reopens after one ACK. Set high explicitly to use a low watermark of zero.
  explicit ProtectedBacklogV1(std::size_t capacity,std::size_t high=0,std::size_t low=0)
      :capacity_(capacity),high_(high ? high : capacity),
       low_(!high && !low && capacity ? capacity-1 : low),
       queue_(high_<=capacity && low_<high_ ? capacity : 0) {}

  [[nodiscard]] bool valid() const noexcept { return queue_.valid(); }
  [[nodiscard]] bool bind_producer() noexcept {
    return queue_.bind_producer()==Status::Ok;
  }
  [[nodiscard]] bool bind_consumer() noexcept {
    auto state=Startup::Fresh;
    if (!startup_.compare_exchange_strong(state,Startup::Running) &&
        state!=Startup::Running) return false;
    return queue_.bind_consumer()==Status::Ok;
  }

  // Once only, on the bound producer before any successful reservation or
  // consumer binding. Replay the entire suffix, even above high water.
  // The caller supplies the verified prefix and outstanding order promises.
  [[nodiscard]] bool restore(std::uint64_t delivered,std::span<const T> suffix,
                             std::size_t credits) noexcept {
    static_assert(std::is_nothrow_copy_constructible_v<T>);
    if (credits>capacity_ || suffix.size()>capacity_-credits ||
        suffix.size()+credits>last-delivered ||
        queue_.try_reserve()!=Status::Ok) return false;
    (void)queue_.abort_reserved();
    auto state=Startup::Fresh;
    if (!startup_.compare_exchange_strong(state,Startup::Restoring)) return false;
    auto sequence=delivered;
    for (auto record:suffix) {
      record.delivery_sequence=++sequence;
      if (queue_.try_emplace(std::move(record))!=Status::Ok) return false;
    }
    delivered_.store(delivered,std::memory_order_release);
    credits_.store(credits,std::memory_order_release);
    published_.store(sequence,std::memory_order_release);
    if (suffix.size()>=high_) resume_after_.store(sequence-low_,std::memory_order_release);
    startup_.store(Startup::Running,std::memory_order_release);
    return true;
  }

  // Admission is the boundary for a consumer failure. Already admitted work
  // can finish, and outstanding protective actions can still be reserved.
  [[nodiscard]] bool reserve_new(std::size_t future_credits) noexcept {
    return reserve(future_credits,false);
  }
  // Spend one credit on the current report and release any unused remainder
  // included in consumed_credits. This bypasses both failure and throttling.
  [[nodiscard]] bool reserve_protected(std::size_t consumed_credits) noexcept {
    return reserve(consumed_credits,true);
  }
  [[nodiscard]] bool abort() noexcept {
    return queue_.abort_reserved()==Status::Ok;
  }
  [[nodiscard]] bool publish(T item) noexcept {
    const auto previous=published_.load(std::memory_order_relaxed);
    if (previous==last) return false;
    item.delivery_sequence=previous+1;
    if (queue_.emplace_reserved(std::move(item))!=Status::Ok) return false;
    // The producer owns a written slot. Only it can publish or abort. Make
    // the budget visible before the tail release exposes the record.
    const auto depth=pending();
    const auto acked=previous-depth;
    if (depth+1>=high_ || acked<resume_after_.load(std::memory_order_relaxed))
      resume_after_.store(previous+1-low_,std::memory_order_release);
    credits_.store(reserved_credits_,std::memory_order_release);
    published_.store(previous+1,std::memory_order_release);
    return queue_.publish_reserved()==Status::Ok;
  }

  // Only the bound consumer can inspect or complete the head. Failure keeps
  // it available for a retry. A later exact ACK drains it but never clears
  // the failure latch. The pointer expires as soon as the head is retired.
  [[nodiscard]] const T* peek(std::size_t offset) noexcept { return queue_.peek(offset).value; }
  [[nodiscard]] const T* front() noexcept { return peek(0); }
  [[nodiscard]] bool acknowledge(std::uint64_t sequence) noexcept {
    const auto* head=front();
    if (!head || head->delivery_sequence!=sequence ||
        queue_.discard_front()!=Status::Ok) return false;
    delivered_.store(sequence,std::memory_order_release);
    return true;
  }
  [[nodiscard]] bool fail(std::uint64_t sequence) noexcept {
    const auto* head=front();
    if (!head || head->delivery_sequence!=sequence) return false;
    failed_->store(true,std::memory_order_release);
    return true;
  }
  [[nodiscard]] std::size_t pending() const noexcept { return queue_.pending(); }
  [[nodiscard]] std::size_t credits() const noexcept {
    return credits_.load(std::memory_order_acquire);
  }
  [[nodiscard]] std::uint64_t delivered() const noexcept {
    return delivered_.load(std::memory_order_acquire);
  }
  [[nodiscard]] bool failed() const noexcept {
    return failed_->load(std::memory_order_acquire);
  }
  // Only physical depth controls hysteresis. Promise exhaustion and consumer
  // failure are independent reasons for rejecting new risk.
  [[nodiscard]] bool throttled() const noexcept {
    return delivered()<resume_after_.load(std::memory_order_acquire);
  }
};

} // namespace gtrader::execution_projection
