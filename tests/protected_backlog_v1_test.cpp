#include <gtrader/execution_projection/protected_backlog_v1.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <array>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <limits>
#include <thread>

namespace {
enum class Kind { Order,PartialFill,Cancel,CancelAck };
struct Record {
  Kind kind;
  std::uint64_t delivery_sequence{};
};
using Backlog=gtrader::execution_projection::ProtectedBacklogV1<Record>;

void reserved_reports_survive_a_stalled_consumer() {
  Backlog backlog(4);
  assert(backlog.bind_producer() && backlog.bind_consumer());
  assert(backlog.reserve_new(3) && backlog.publish({Kind::Order,99}));
  assert(!backlog.throttled() && backlog.pending()==1 && backlog.credits()==3);
  // A second order would take the last slot needed by the cancel ACK.
  assert(!backlog.reserve_new(0));
  assert(backlog.reserve_protected(1) && backlog.publish({Kind::PartialFill}));
  assert(backlog.reserve_protected(1) && backlog.publish({Kind::Cancel}));
  assert(backlog.reserve_protected(1) && backlog.publish({Kind::CancelAck}));
  assert(backlog.pending()==4 && !backlog.credits() && backlog.throttled());
  std::uint64_t sequence=1;
  for (auto kind:{Kind::Order,Kind::PartialFill,Kind::Cancel,Kind::CancelAck}) {
    const auto* head=backlog.front();
    assert(head && head->delivery_sequence==sequence && head->kind==kind);
    assert(backlog.acknowledge(sequence++) && !backlog.throttled());
  }
  assert(backlog.delivered()==4 && !backlog.pending() && !backlog.front());
}

void only_published_reservations_change_the_budget_and_sequence() {
  Backlog backlog(5,0,0);
  assert(backlog.valid() && !backlog.reserve_new(0) && !backlog.publish({Kind::Order}));
  assert(backlog.bind_producer() && backlog.bind_consumer());
  assert(!backlog.abort() && !backlog.reserve_protected(1));
  assert(!backlog.reserve_new(std::numeric_limits<std::size_t>::max()));
  assert(backlog.reserve_new(4) && !backlog.reserve_new(0) && !backlog.front());
  assert(backlog.abort() && !backlog.credits() && !backlog.pending());
  assert(backlog.reserve_new(4) && backlog.publish({Kind::Order}));
  assert(!backlog.publish({Kind::Order}) && backlog.front()->delivery_sequence==1);
  assert(!backlog.reserve_protected(0) && !backlog.reserve_protected(5));
  assert(backlog.reserve_protected(3) && !backlog.reserve_protected(1));
  assert(backlog.abort() && backlog.credits()==4 && !backlog.reserve_new(0));
  // A final report replaces one promise and releases two unused promises.
  assert(backlog.reserve_protected(3) && backlog.publish({Kind::CancelAck}));
  assert(backlog.credits()==1 && !backlog.reserve_new(2));
  assert(backlog.reserve_new(1) && backlog.publish({Kind::Order}));
  assert(backlog.pending()==3 && backlog.credits()==2 && !backlog.reserve_new(0));
  assert(backlog.acknowledge(1) && backlog.front()->delivery_sequence==2);
  assert(backlog.acknowledge(2) && backlog.front()->delivery_sequence==3);
  assert(backlog.acknowledge(3) && !backlog.pending() && backlog.credits()==2);
}

void only_low_water_reopens_new_orders() {
  Backlog backlog(9,5,1);
  assert(backlog.bind_producer() && backlog.bind_consumer());
  assert(backlog.reserve_new(3) && backlog.publish({Kind::Order}));
  for (int i=0;i<4;++i)
    assert(!backlog.throttled() && backlog.reserve_new(0) && backlog.publish({Kind::Order}));
  assert(backlog.pending()==5 && backlog.throttled() && !backlog.reserve_new(0));
  for (std::uint64_t i=1;i<=3;++i) assert(backlog.acknowledge(i));
  assert(backlog.throttled() && backlog.pending()==2 && !backlog.reserve_new(0));
  // A protected report below high water must delay reopening until low water.
  assert(backlog.reserve_protected(1) && backlog.publish({Kind::PartialFill}));
  assert(backlog.acknowledge(4) && backlog.throttled() && !backlog.reserve_new(0));
  assert(backlog.acknowledge(5) && !backlog.throttled() && backlog.credits()==2);
  assert(backlog.reserve_new(0) && backlog.publish({Kind::Order}));
  assert(backlog.pending()==2 && !backlog.throttled());
}

void a_consumer_failure_preserves_the_head_and_inflight_work() {
  Backlog backlog(8,3,0);
  assert(backlog.bind_producer() && backlog.bind_consumer());
  assert(!backlog.acknowledge(1) && !backlog.fail(0) && !backlog.failed());
  assert(backlog.reserve_new(2) && backlog.publish({Kind::Order}));
  assert(backlog.reserve_new(1));
  const auto* head=backlog.front();
  assert(head && !backlog.acknowledge(0) && !backlog.acknowledge(2));
  assert(!backlog.fail(2) && !backlog.failed() && backlog.front()==head);
  assert(backlog.fail(1) && backlog.failed() && backlog.front()==head && !backlog.delivered());
  assert(backlog.publish({Kind::Order}) && !backlog.reserve_new(0));
  assert(backlog.reserve_protected(1) && backlog.publish({Kind::PartialFill}));
  assert(backlog.throttled() && backlog.reserve_protected(1) && backlog.publish({Kind::Cancel}));
  assert(backlog.reserve_protected(1) && backlog.publish({Kind::CancelAck}));
  assert(backlog.front()==head && !backlog.credits() && backlog.pending()==5);
  assert(backlog.acknowledge(1) && !backlog.acknowledge(1) && !backlog.fail(1));
  for (std::uint64_t i=2;i<=5;++i) assert(backlog.acknowledge(i));
  assert(!backlog.throttled() && backlog.failed() && !backlog.reserve_new(0));
}

void bad_configuration_and_wrong_threads_are_rejected() {
  Backlog zero(0),high(2,3,1),low(3,2,2);
  assert(!zero.valid() && !high.bind_producer() && !low.bind_consumer());
  Backlog backlog(4);
  assert(backlog.bind_producer() && backlog.bind_consumer());
  assert(backlog.reserve_new(1) && backlog.publish({Kind::Order}));
  assert(backlog.reserve_new(0));
  std::thread outsider([&] {
    assert(!backlog.bind_producer() && !backlog.bind_consumer());
    assert(!backlog.abort() && !backlog.publish({Kind::Order}));
    assert(!backlog.front() && !backlog.acknowledge(1) && !backlog.fail(1));
  });
  outsider.join();
  assert(backlog.abort() && !backlog.failed() && backlog.pending()==1);
  std::thread other([&] {
    assert(!backlog.reserve_new(0) && !backlog.reserve_protected(1));
  });
  other.join();
  assert(backlog.reserve_protected(1) && backlog.publish({Kind::Cancel}));
  assert(backlog.acknowledge(1) && backlog.acknowledge(2));
}

void restore_retains_the_delivered_prefix_and_active_promises() {
  const std::array suffix{Record{Kind::Order,5},Record{Kind::PartialFill,7}};
  Backlog backlog(6,2,0);
  assert(!backlog.restore(40,suffix,4) && backlog.bind_producer());
  assert(!backlog.restore(40,suffix,5) && !backlog.delivered() && !backlog.pending());
  assert(backlog.restore(40,suffix,4) && !backlog.restore(40,suffix,4));
  assert(backlog.delivered()==40 && backlog.credits()==4 && backlog.pending()==2);
  assert(backlog.throttled() && !backlog.reserve_new(0));
  assert(backlog.reserve_protected(1) && backlog.publish({Kind::Cancel}));
  assert(backlog.bind_consumer() && backlog.front()->kind==Kind::Order);
  assert(backlog.acknowledge(41) && backlog.front()->kind==Kind::PartialFill);
  assert(backlog.acknowledge(42) && backlog.throttled());
  assert(backlog.acknowledge(43) && !backlog.throttled() && backlog.credits()==3);
  assert(!backlog.reserve_new(3) && backlog.reserve_new(2));
  assert(backlog.publish({Kind::Order}) && backlog.front()->delivery_sequence==44);
}

void restore_requires_a_fresh_producer_and_preserves_sequence_space() {
  Backlog live(3),reserved(3),empty(3),last(3);
  assert(live.bind_producer() && live.bind_consumer() && !live.restore(7,{},1));
  assert(reserved.bind_producer() && reserved.reserve_new(1));
  assert(!reserved.restore(7,{},1) && reserved.abort() && !reserved.restore(7,{},1));
  assert(empty.bind_producer() && empty.restore(7,{},1) && !empty.restore(7,{},1));
  assert(empty.bind_consumer() && empty.reserve_protected(1) && empty.publish({Kind::Cancel}));
  assert(empty.acknowledge(8) && empty.delivered()==8);
  constexpr auto max=std::numeric_limits<std::uint64_t>::max();
  const std::array suffix{Record{Kind::Order}};
  assert(last.bind_producer() && !last.restore(max,suffix,0));
  assert(!last.restore(max-1,suffix,1) && !last.restore(0,{},4));
  assert(last.restore(max-2,suffix,1) && last.bind_consumer() && last.acknowledge(max-1));
  assert(!last.reserve_new(0) && last.reserve_protected(1) && last.publish({Kind::Cancel}));
  assert(last.acknowledge(max) && !last.reserve_new(0));
  assert(!last.publish({Kind::Order}) && last.delivered()==max);
}

void producer_and_consumer_preserve_fifo_across_wraps() {
  Backlog backlog(7,5,1);
  assert(backlog.bind_producer());
  constexpr std::uint64_t count=20000;
  const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(10);
  std::thread consumer([&] {
    assert(backlog.bind_consumer());
    for (std::uint64_t i=1;i<=count;++i) {
      const Record* head=nullptr;
      while (!(head=backlog.front())) assert(std::chrono::steady_clock::now()<deadline);
      assert(head->delivery_sequence==i && head->kind==(i%2 ? Kind::Order : Kind::Cancel));
      assert(!backlog.acknowledge(i+1) && backlog.acknowledge(i));
    }
  });
  for (std::uint64_t i=0;i<count/2;++i) {
    while (!backlog.reserve_new(1)) assert(std::chrono::steady_clock::now()<deadline);
    assert(backlog.publish({Kind::Order}) && backlog.reserve_protected(1));
    assert(backlog.publish({Kind::Cancel}));
  }
  consumer.join();
  assert(backlog.delivered()==count && !backlog.pending() && !backlog.credits() &&
         !backlog.throttled() && !backlog.failed());
}
} // namespace

int main() {
  reserved_reports_survive_a_stalled_consumer();
  only_published_reservations_change_the_budget_and_sequence();
  only_low_water_reopens_new_orders();
  a_consumer_failure_preserves_the_head_and_inflight_work();
  bad_configuration_and_wrong_threads_are_rejected();
  restore_retains_the_delivered_prefix_and_active_promises();
  restore_requires_a_fresh_producer_and_preserves_sequence_space();
  producer_and_consumer_preserve_fifo_across_wraps();
}
