#include <gtrader/runtime/bounded_spsc_queue_v1.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <limits>
#include <thread>

using gtrader::runtime::BoundedSpscQueueV1;
using gtrader::runtime::QueueStatusV1;

namespace {
void capacity_and_fifo() {
  BoundedSpscQueueV1<int,std::uint8_t> zero(0),too_large(256);
  assert(!zero.valid() && !too_large.valid());
  assert(zero.bind_producer()==QueueStatusV1::InvalidConfig);
  assert(zero.peek(0).status==QueueStatusV1::InvalidConfig);
  for (std::size_t capacity : {1U,2U}) {
    BoundedSpscQueueV1<int> queue(capacity);
    assert(queue.valid());
    assert(queue.bind_producer()==QueueStatusV1::Ok);
    assert(queue.bind_consumer()==QueueStatusV1::Ok);
    assert(queue.bind_producer()==QueueStatusV1::Ok);
    for (int value=1;value<=20;++value) {
      assert(queue.try_emplace(value)==QueueStatusV1::Ok);
      if (capacity==2)
        assert(queue.try_emplace(value+1000)==QueueStatusV1::Ok);
      assert(queue.pending()==capacity);
      assert(queue.try_emplace(999)==QueueStatusV1::Full);
      const auto front=queue.front();
      assert(front.status==QueueStatusV1::Ok && front.value &&
             *front.value==value);
      const auto taken=queue.try_take();
      assert(taken.status==QueueStatusV1::Ok && taken.value &&
             *taken.value==value);
      if (capacity==2) {
        const auto second=queue.try_take();
        assert(second.status==QueueStatusV1::Ok && second.value &&
               *second.value==value+1000);
      }
      assert(queue.pending()==0);
      assert(queue.try_take().status==QueueStatusV1::Empty);
    }
  }
}

void reserve_visibility_and_abort() {
  BoundedSpscQueueV1<int> queue(2);
  assert(queue.bind_producer()==QueueStatusV1::Ok);
  assert(queue.bind_consumer()==QueueStatusV1::Ok);
  assert(queue.try_emplace(10)==QueueStatusV1::Ok);
  assert(queue.try_reserve(20)==QueueStatusV1::Ok);
  assert(queue.try_reserve(21)==QueueStatusV1::AlreadyReserved);
  assert(queue.pending()==1);
  assert(*queue.try_take().value==10);
  assert(queue.front().status==QueueStatusV1::Empty);
  assert(queue.abort_reserved()==QueueStatusV1::Ok);
  assert(queue.try_emplace(30)==QueueStatusV1::Ok);
  // The next physical slot wraps to zero and stays hidden until publication.
  assert(queue.try_reserve(40)==QueueStatusV1::Ok);
  const auto& view=queue;
  assert(view.peek(0).value==queue.front().value);
  const auto hidden=view.peek(1);
  assert(hidden.status==QueueStatusV1::Empty && !hidden.value);
  assert(queue.publish_reserved()==QueueStatusV1::Ok);
  assert(queue.abort_reserved()==QueueStatusV1::NoReservation);
  const auto second=view.peek(1);
  assert(second.status==QueueStatusV1::Ok && second.value && *second.value==40);
  assert(view.peek(2).status==QueueStatusV1::Empty && queue.pending()==2);
  assert(view.peek(std::numeric_limits<std::size_t>::max()).status==QueueStatusV1::Empty);
  assert(*queue.try_take().value==30);
  assert(view.peek(1).status==QueueStatusV1::Empty);
  assert(*queue.try_take().value==40);
  assert(queue.publish_reserved()==QueueStatusV1::NoReservation);
  assert(queue.try_reserve()==QueueStatusV1::Ok);
  assert(queue.publish_reserved()==QueueStatusV1::UnwrittenReservation);
  assert(queue.front().status==QueueStatusV1::Empty);
  assert(queue.emplace_reserved(50)==QueueStatusV1::Ok);
  assert(queue.publish_reserved()==QueueStatusV1::Ok);
  assert(*queue.try_take().value==50);
  assert(queue.try_reserve()==QueueStatusV1::Ok);
  assert(queue.abort_reserved()==QueueStatusV1::Ok);
}

void thread_binding() {
  BoundedSpscQueueV1<int> queue(2);
  assert(queue.bind_producer()==QueueStatusV1::Ok);
  assert(queue.bind_consumer()==QueueStatusV1::Ok);
  std::atomic<int> wrong{0};
  std::thread outsider([&] {
    if (queue.bind_producer()==QueueStatusV1::WrongThread) ++wrong;
    if (queue.bind_consumer()==QueueStatusV1::WrongThread) ++wrong;
    if (queue.try_emplace(1)==QueueStatusV1::WrongThread) ++wrong;
    if (queue.try_take().status==QueueStatusV1::WrongThread) ++wrong;
    const auto denied=queue.peek(1);
    assert(denied.status==QueueStatusV1::WrongThread && !denied.value);
  });
  outsider.join();
  assert(wrong==4);

  BoundedSpscQueueV1<int> race(2);
  std::atomic<bool> go{false};
  std::atomic<int> bound{0},rejected{0};
  std::thread first([&] {
    while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
    const auto result=race.bind_producer();
    if (result==QueueStatusV1::Ok) ++bound;
    if (result==QueueStatusV1::WrongThread) ++rejected;
  });
  std::thread second([&] {
    while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
    const auto result=race.bind_producer();
    if (result==QueueStatusV1::Ok) ++bound;
    if (result==QueueStatusV1::WrongThread) ++rejected;
  });
  go.store(true,std::memory_order_release);
  first.join(); second.join();
  assert(bound==1 && rejected==1);
}

void exhaustion() {
  BoundedSpscQueueV1<int,std::uint8_t> queue(1);
  assert(queue.bind_producer()==QueueStatusV1::Ok);
  assert(queue.bind_consumer()==QueueStatusV1::Ok);
  for (int value=0;value<254;++value) {
    assert(queue.try_emplace(value)==QueueStatusV1::Ok);
    assert(*queue.try_take().value==value);
  }
  assert(queue.try_emplace(254)==QueueStatusV1::Ok);
  assert(queue.try_emplace(256)==QueueStatusV1::SequenceExhausted);
  assert(queue.try_reserve(257)==QueueStatusV1::SequenceExhausted);
  assert(queue.front().value && *queue.front().value==254);
  assert(queue.peek(2).status==QueueStatusV1::Empty);
  assert(queue.peek(256).status==QueueStatusV1::Empty);
  assert(*queue.try_take().value==254);
  assert(queue.pending()==0);
  assert(queue.try_emplace(258)==QueueStatusV1::SequenceExhausted);
}

void reservation_across_threads() {
  BoundedSpscQueueV1<int> queue(1);
  assert(queue.bind_consumer()==QueueStatusV1::Ok);
  std::atomic<int> phase{0};
  auto wait_phase=[&](int expected) {
    const auto deadline=std::chrono::steady_clock::now()+
        std::chrono::seconds(5);
    while (phase.load(std::memory_order_acquire)<expected &&
           std::chrono::steady_clock::now()<deadline)
      std::this_thread::yield();
    assert(phase.load(std::memory_order_acquire)>=expected);
  };
  std::thread producer([&] {
    assert(queue.bind_producer()==QueueStatusV1::Ok);
    assert(queue.try_reserve(42)==QueueStatusV1::Ok);
    phase.store(1,std::memory_order_release);
    wait_phase(2);
    assert(queue.abort_reserved()==QueueStatusV1::Ok);
    assert(queue.try_reserve(43)==QueueStatusV1::Ok);
    phase.store(3,std::memory_order_release);
    wait_phase(4);
    assert(queue.publish_reserved()==QueueStatusV1::Ok);
    phase.store(5,std::memory_order_release);
  });
  wait_phase(1);
  assert(queue.front().status==QueueStatusV1::Empty && queue.pending()==0);
  phase.store(2,std::memory_order_release);
  wait_phase(3);
  assert(queue.try_take().status==QueueStatusV1::Empty && queue.pending()==0);
  phase.store(4,std::memory_order_release);
  wait_phase(5);
  const auto taken=queue.try_take();
  assert(taken.status==QueueStatusV1::Ok && taken.value && *taken.value==43);
  producer.join();
}

struct OverloadedAddress {
  int value;
  explicit OverloadedAddress(int number) noexcept : value(number) {}
  int* operator&() noexcept { return &value; }
  const int* operator&() const noexcept { return &value; }
};

void front_uses_real_address() {
  BoundedSpscQueueV1<OverloadedAddress> queue(1);
  assert(queue.bind_producer()==QueueStatusV1::Ok);
  assert(queue.bind_consumer()==QueueStatusV1::Ok);
  assert(queue.try_emplace(7)==QueueStatusV1::Ok);
  const auto front=queue.front();
  assert(front.status==QueueStatusV1::Ok && front.value->value==7);
  assert(queue.try_take().value->value==7);
}

void two_thread_stress() {
  constexpr int count=20000;
  BoundedSpscQueueV1<int> queue(7);
  std::atomic<bool> producer_done{false};
  std::thread producer([&] {
    assert(queue.bind_producer()==QueueStatusV1::Ok);
    for (int value=0;value<count;) {
      const auto status=queue.try_emplace(value);
      if (status==QueueStatusV1::Ok) ++value;
      else assert(status==QueueStatusV1::Full);
      assert(queue.pending()<=7);
    }
    producer_done.store(true,std::memory_order_release);
  });
  std::thread consumer([&] {
    assert(queue.bind_consumer()==QueueStatusV1::Ok);
    const auto deadline=std::chrono::steady_clock::now()+
        std::chrono::seconds(5);
    for (int expected=0;expected<count;) {
      const auto taken=queue.try_take();
      if (taken.status==QueueStatusV1::Ok) {
        assert(taken.value && *taken.value==expected);
        ++expected;
      } else assert(taken.status==QueueStatusV1::Empty);
      assert(queue.pending()<=7);
      assert(std::chrono::steady_clock::now()<deadline);
    }
  });
  producer.join(); consumer.join();
  assert(producer_done && queue.pending()==0);
}
}

int main() {
  capacity_and_fifo();
  reservation_across_threads();
  reserve_visibility_and_abort();
  thread_binding();
  exhaustion();
  front_uses_real_address();
  two_thread_stress();
}
