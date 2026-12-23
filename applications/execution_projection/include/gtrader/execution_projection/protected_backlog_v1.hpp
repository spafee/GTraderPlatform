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
  const bool whole_generation_;
  std::size_t reserved_credits_{};  // Producer only, after a queue reservation.
  std::atomic<std::size_t> credits_{};
  std::atomic<std::uint64_t> published_{},resume_after_{},delivered_{};
  friend class MemorySidecarV1;
  friend class InMemoryExecutionV1;
  // Only an owner with a reconciled gateway can supply this read-only
  // prefix. It consumes delivery numbers, but no live queue positions.
  std::uint64_t recovered_through_{};
  [[nodiscard]] std::size_t recovered_pending() const noexcept {
    if (!recovered_through_) return 0;
    const auto done=delivered();
    return done<recovered_through_ ? recovered_through_-done : 0;
  }
  // A writer may outlive its owner. Keep the claim and its terminal state
  // in the same session-specific signal. Neither terminal state can rebind.
  enum class Writer : std::uint8_t { Unbound,Bound,Stopped,Failed };
  static_assert(std::atomic<Writer>::is_always_lock_free);
  const std::shared_ptr<std::atomic<Writer>> writer_{
      std::make_shared<std::atomic<Writer>>(Writer::Unbound)};
  [[nodiscard]] Writer writer() const noexcept {
    return writer_->load(std::memory_order_acquire);
  }
  [[nodiscard]] bool closed() const noexcept {
    const auto state=writer();
    return state==Writer::Stopped || state==Writer::Failed;
  }

  [[nodiscard]] bool reserve(std::size_t count,bool protection) noexcept {
    // This also checks producer identity and excludes nested reservations.
    if (queue_.try_reserve()!=Status::Ok) return false;
    const auto held=credits();
    const auto published=published_.load(std::memory_order_relaxed);
    // Charge even delivered facts to the generation. ACKs cannot replenish
    // its trading budget and missing ACKs cannot reduce it.
    const auto room=whole_generation_ ? capacity_-std::min<std::uint64_t>(published,capacity_)
                                      : std::min<std::uint64_t>(capacity_-queue_.pending(),last-published);
    if (protection ? (!count || count>held)
                   : ((!whole_generation_ && (closed() || throttled())) || held>=room || count>=room-held)) {
      (void)queue_.abort_reserved();
      return false;
    }
    reserved_credits_=protection ? held-count : held+count;
    startup_.store(Startup::Running,std::memory_order_release);
    return true;
  }

public:
  // Zero high and low select capacity and capacity-1. These thresholds
  // include unconfirmed recovered facts even when stored outside the queue.
  explicit ProtectedBacklogV1(std::size_t capacity,std::size_t high=0,std::size_t low=0,
                              bool whole_generation=false)
      :capacity_(capacity),high_(high ? high : capacity),
       low_(!high && !low && capacity ? capacity-1 : low),
       queue_(high_<=capacity && low_<high_ ? capacity : 0),whole_generation_(whole_generation) {}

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
    return restore(delivered,suffix,credits,false);
  }
private:
  template<class Source>
  [[nodiscard]] bool restore(std::uint64_t delivered,std::span<const Source> suffix,
                             std::size_t credits,bool indexed) noexcept {
    static_assert(std::is_nothrow_copy_constructible_v<T>);
    if (whole_generation_ && (delivered>capacity_ || suffix.size()>capacity_-delivered ||
        credits>capacity_-delivered-suffix.size())) return false;
    if (credits>capacity_ || (!indexed && suffix.size()>capacity_-credits) ||
        (indexed && suffix.size()>std::numeric_limits<std::size_t>::max()-capacity_) ||
        suffix.size()>last-delivered || credits>last-delivered-suffix.size() ||
        queue_.try_reserve()!=Status::Ok) return false;
    (void)queue_.abort_reserved();
    auto state=Startup::Fresh;
    if (!startup_.compare_exchange_strong(state,Startup::Restoring)) return false;
    auto sequence=delivered;
    if (indexed && !suffix.empty()) {
      sequence+=suffix.size();
      recovered_through_=sequence;
    } else {
      for (const auto& source:suffix) {
        T record(source);
        record.delivery_sequence=++sequence;
        if (queue_.try_emplace(std::move(record))!=Status::Ok) return false;
      }
    }
    delivered_.store(delivered,std::memory_order_release);
    credits_.store(credits,std::memory_order_release);
    published_.store(sequence,std::memory_order_release);
    if (!whole_generation_ && suffix.size()>=high_) resume_after_.store(sequence-low_,std::memory_order_release);
    startup_.store(Startup::Running,std::memory_order_release);
    return true;
  }

  [[nodiscard]] bool match_head(std::uint64_t sequence,bool discard) noexcept {
    const auto head=queue_.front();
    if (recovered_pending())
      return (head.status==Status::Empty || head.status==Status::Ok) && sequence==delivered()+1;
    return head.value && head.value->delivery_sequence==sequence &&
           (!discard || queue_.discard_front()==Status::Ok);
  }

public:
  // Only the historical comparison gates new orders on consumer health.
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
    if (!whole_generation_) {
      const auto depth=pending();
      const auto acked=previous-depth;
      if (depth+1>=high_ || acked<resume_after_.load(std::memory_order_relaxed))
        resume_after_.store(previous+1-low_,std::memory_order_release);
    }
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
    if (!match_head(sequence,true)) return false;
    delivered_.store(sequence,std::memory_order_release);
    return true;
  }
  [[nodiscard]] bool fail(std::uint64_t sequence) noexcept {
    if (!match_head(sequence,false)) return false;
    writer_->store(Writer::Failed,std::memory_order_release);
    return true;
  }
  // Never count a live slot before its queue tail is published.
  [[nodiscard]] std::size_t pending() const noexcept { return recovered_pending()+queue_.pending(); }
  [[nodiscard]] std::size_t credits() const noexcept {
    return credits_.load(std::memory_order_acquire);
  }
  [[nodiscard]] std::uint64_t delivered() const noexcept {
    return delivered_.load(std::memory_order_acquire);
  }
  [[nodiscard]] bool failed() const noexcept {
    return writer()==Writer::Failed;
  }
  // Only the historical comparison applies acknowledgement hysteresis.
  [[nodiscard]] bool throttled() const noexcept {
    return !whole_generation_ && delivered()<resume_after_.load(std::memory_order_acquire);
  }
};

} // namespace gtrader::execution_projection
