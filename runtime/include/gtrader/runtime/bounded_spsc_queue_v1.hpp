#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace gtrader::runtime {

enum class QueueStatusV1 : std::uint8_t {
  Ok,Empty,Full,WrongThread,InvalidConfig,AlreadyReserved,NoReservation,
  SequenceExhausted,UnwrittenReservation
};

template<class T> struct QueueFrontResultV1 {
  QueueStatusV1 status{QueueStatusV1::InvalidConfig};
  const T* value{};
};

template<class T> struct QueueTakeResultV1 {
  QueueStatusV1 status{QueueStatusV1::InvalidConfig};
  std::optional<T> value;
};

// Volatile transport only. The caller joins both bound threads before
// destruction. Neither a reservation nor a published value is durable ACK.
template<class T,class Index=std::uint64_t> class BoundedSpscQueueV1 {
  static_assert(std::is_integral_v<Index> && std::is_unsigned_v<Index> &&
                !std::is_same_v<Index,bool>);
  static_assert(std::is_nothrow_move_constructible_v<T> &&
                std::is_nothrow_destructible_v<T>);

  const bool valid_;
  std::vector<std::optional<T>> slots_;
  alignas(64) std::atomic<Index> head_{};
  alignas(64) std::atomic<Index> tail_{};
  // 0 unbound, 1 publishing ID, 2 bound. IDs are immutable after state 2.
  std::atomic<std::uint8_t> producer_state_{};
  std::atomic<std::uint8_t> consumer_state_{};
  std::thread::id producer_{};
  std::thread::id consumer_{};
  bool reserved_{};  // producer only

  [[nodiscard]] static bool capacity_valid(std::size_t capacity) noexcept {
    return capacity!=0 &&
        static_cast<std::uintmax_t>(capacity)<=
            static_cast<std::uintmax_t>(std::numeric_limits<Index>::max());
  }
  [[nodiscard]] bool on_producer() const noexcept {
    return producer_state_.load(std::memory_order_acquire)==2 &&
           producer_==std::this_thread::get_id();
  }
  [[nodiscard]] bool on_consumer() const noexcept {
    return consumer_state_.load(std::memory_order_acquire)==2 &&
           consumer_==std::this_thread::get_id();
  }
  [[nodiscard]] QueueStatusV1 admission() const noexcept {
    const auto tail=tail_.load(std::memory_order_relaxed);
    const auto head=head_.load(std::memory_order_acquire);
    if (tail==std::numeric_limits<Index>::max())
      return QueueStatusV1::SequenceExhausted;
    if (tail>=head && static_cast<std::uintmax_t>(tail-head)>=slots_.size())
      return QueueStatusV1::Full;
    return QueueStatusV1::Ok;
  }
  void retire_front(Index head) noexcept {
    slots_[static_cast<std::size_t>(head)%slots_.size()].reset();
    head_.store(static_cast<Index>(head+1),std::memory_order_release);
  }

public:
  explicit BoundedSpscQueueV1(std::size_t capacity)
      :valid_(capacity_valid(capacity)),slots_(valid_ ? capacity : 0) {}
  BoundedSpscQueueV1(const BoundedSpscQueueV1&)=delete;
  BoundedSpscQueueV1& operator=(const BoundedSpscQueueV1&)=delete;
  BoundedSpscQueueV1(BoundedSpscQueueV1&&)=delete;
  BoundedSpscQueueV1& operator=(BoundedSpscQueueV1&&)=delete;

  [[nodiscard]] bool valid() const noexcept { return valid_; }

  [[nodiscard]] QueueStatusV1 bind_producer() noexcept {
    if (!valid_) return QueueStatusV1::InvalidConfig;
    std::uint8_t unbound=0;
    if (producer_state_.compare_exchange_strong(
            unbound,1,std::memory_order_acq_rel,std::memory_order_acquire)) {
      producer_=std::this_thread::get_id();
      producer_state_.store(2,std::memory_order_release);
      return QueueStatusV1::Ok;
    }
    return unbound==2 && producer_==std::this_thread::get_id()
        ? QueueStatusV1::Ok : QueueStatusV1::WrongThread;
  }

  [[nodiscard]] QueueStatusV1 bind_consumer() noexcept {
    if (!valid_) return QueueStatusV1::InvalidConfig;
    std::uint8_t unbound=0;
    if (consumer_state_.compare_exchange_strong(
            unbound,1,std::memory_order_acq_rel,std::memory_order_acquire)) {
      consumer_=std::this_thread::get_id();
      consumer_state_.store(2,std::memory_order_release);
      return QueueStatusV1::Ok;
    }
    return unbound==2 && consumer_==std::this_thread::get_id()
        ? QueueStatusV1::Ok : QueueStatusV1::WrongThread;
  }

  template<class... Args>
  [[nodiscard]] QueueStatusV1 try_emplace(Args&&... args) noexcept {
    static_assert(std::is_nothrow_constructible_v<T,Args...>);
    if (!valid_) return QueueStatusV1::InvalidConfig;
    if (!on_producer()) return QueueStatusV1::WrongThread;
    if (reserved_) return QueueStatusV1::AlreadyReserved;
    const auto status=admission();
    if (status!=QueueStatusV1::Ok) return status;
    const auto tail=tail_.load(std::memory_order_relaxed);
    slots_[static_cast<std::size_t>(tail)%slots_.size()].emplace(
        std::forward<Args>(args)...);
    tail_.store(static_cast<Index>(tail+1),std::memory_order_release);
    return QueueStatusV1::Ok;
  }

  template<class... Args>
    requires (sizeof...(Args)>0)
  [[nodiscard]] QueueStatusV1 try_reserve(Args&&... args) noexcept {
    static_assert(std::is_nothrow_constructible_v<T,Args...>);
    if (!valid_) return QueueStatusV1::InvalidConfig;
    if (!on_producer()) return QueueStatusV1::WrongThread;
    if (reserved_) return QueueStatusV1::AlreadyReserved;
    const auto status=admission();
    if (status!=QueueStatusV1::Ok) return status;
    const auto tail=tail_.load(std::memory_order_relaxed);
    slots_[static_cast<std::size_t>(tail)%slots_.size()].emplace(
        std::forward<Args>(args)...);
    reserved_=true;
    return QueueStatusV1::Ok;
  }

  [[nodiscard]] QueueStatusV1 try_reserve() noexcept {
    if (!valid_) return QueueStatusV1::InvalidConfig;
    if (!on_producer()) return QueueStatusV1::WrongThread;
    if (reserved_) return QueueStatusV1::AlreadyReserved;
    const auto status=admission();
    if (status!=QueueStatusV1::Ok) return status;
    reserved_=true;
    return QueueStatusV1::Ok;
  }

  template<class... Args>
  [[nodiscard]] QueueStatusV1 emplace_reserved(Args&&... args) noexcept {
    static_assert(std::is_nothrow_constructible_v<T,Args...>);
    if (!valid_) return QueueStatusV1::InvalidConfig;
    if (!on_producer()) return QueueStatusV1::WrongThread;
    if (!reserved_) return QueueStatusV1::NoReservation;
    const auto tail=tail_.load(std::memory_order_relaxed);
    slots_[static_cast<std::size_t>(tail)%slots_.size()].emplace(
        std::forward<Args>(args)...);
    return QueueStatusV1::Ok;
  }

  [[nodiscard]] QueueStatusV1 publish_reserved() noexcept {
    if (!valid_) return QueueStatusV1::InvalidConfig;
    if (!on_producer()) return QueueStatusV1::WrongThread;
    if (!reserved_) return QueueStatusV1::NoReservation;
    const auto tail=tail_.load(std::memory_order_relaxed);
    if (!slots_[static_cast<std::size_t>(tail)%slots_.size()])
      return QueueStatusV1::UnwrittenReservation;
    reserved_=false;
    tail_.store(static_cast<Index>(tail+1),std::memory_order_release);
    return QueueStatusV1::Ok;
  }

  [[nodiscard]] QueueStatusV1 abort_reserved() noexcept {
    if (!valid_) return QueueStatusV1::InvalidConfig;
    if (!on_producer()) return QueueStatusV1::WrongThread;
    if (!reserved_) return QueueStatusV1::NoReservation;
    const auto tail=tail_.load(std::memory_order_relaxed);
    slots_[static_cast<std::size_t>(tail)%slots_.size()].reset();
    reserved_=false;
    return QueueStatusV1::Ok;
  }

  // Consumer-only view from the current front. Reacquire after take or discard.
  [[nodiscard]] QueueFrontResultV1<T> peek(std::size_t offset) const noexcept {
    if (!valid_) return {QueueStatusV1::InvalidConfig,nullptr};
    if (!on_consumer()) return {QueueStatusV1::WrongThread,nullptr};
    const auto head=head_.load(std::memory_order_relaxed);
    const auto tail=tail_.load(std::memory_order_acquire);
    // Check the published distance before addition so the sequence stays below tail.
    if (head>=tail || offset>=static_cast<std::uintmax_t>(tail-head))
      return {QueueStatusV1::Empty,nullptr};
    const auto sequence=static_cast<std::uintmax_t>(head)+offset;
    const auto& slot=slots_[static_cast<std::size_t>(sequence)%slots_.size()];
    return {slot ? QueueStatusV1::Ok : QueueStatusV1::InvalidConfig,
            slot ? std::addressof(*slot) : nullptr};
  }

  [[nodiscard]] QueueFrontResultV1<T> front() noexcept { return peek(0); }

  [[nodiscard]] QueueTakeResultV1<T> try_take() noexcept {
    const auto first=front();
    if (first.status!=QueueStatusV1::Ok) return {first.status,{}};
    const auto head=head_.load(std::memory_order_relaxed);
    auto& slot=slots_[static_cast<std::size_t>(head)%slots_.size()];
    std::optional<T> value(std::in_place,std::move(*slot));
    retire_front(head);
    return {QueueStatusV1::Ok,std::move(value)};
  }

  [[nodiscard]] QueueStatusV1 discard_front() noexcept {
    const auto status=front().status;
    if (status==QueueStatusV1::Ok)
      retire_front(head_.load(std::memory_order_relaxed));
    return status;
  }

  // Optional producer-side hint during idle polling. Prefetch only vacant
  // slots, without reading their payload or reserving any queue capacity.
  void warm_producer(std::size_t count) const noexcept {
#if defined(__GNUC__) || defined(__clang__)
    if (!valid_ || !on_producer() || reserved_) return;
    const auto space=slots_.size()-pending();
    if (count>space) count=space;
    auto index=static_cast<std::size_t>(tail_.load(std::memory_order_relaxed))%slots_.size();
    for (std::size_t n=0;n<count;++n) {
      const auto& slot=slots_[index];
      const auto* start=reinterpret_cast<const unsigned char*>(&slot);
      for (std::size_t offset=0;offset<sizeof(slot);offset+=64)
        __builtin_prefetch(start+offset,1);
      __builtin_prefetch(start+sizeof(slot)-1,1);
      if (++index==slots_.size()) index=0;
    }
#else
    (void)count;
#endif
  }

  [[nodiscard]] std::size_t pending() const noexcept {
    if (!valid_) return 0;
    const auto head=head_.load(std::memory_order_acquire);
    const auto tail=tail_.load(std::memory_order_acquire);
    if (tail<head) return 0;
    const auto difference=static_cast<std::uintmax_t>(tail-head);
    return static_cast<std::size_t>(difference>slots_.size() ?
                                    slots_.size() : difference);
  }
};

} // namespace gtrader::runtime
