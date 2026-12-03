#include <gtrader/runtime/in_process_message_bus_v1.hpp>

#include <algorithm>
#include <array>
#include <cassert>
#include <latch>
#include <thread>

using namespace gtrader::runtime;

namespace {
constexpr std::array<std::uint8_t,4> kPayload{0x11,0,0x35,0xff};
constexpr RuntimeMessageViewV1 kFirst{{11,1,7,9,4,3,2},42,kPayload};
constexpr RuntimeMessageViewV1 kSecond{{12,1,7,9,5,3,2},42,{}};
using Status=MessageBusPublishStatusV1;

void bounded_fanout() {
  const std::array config{
      MessageBusSubscriptionV1{1,42,2},
      MessageBusSubscriptionV1{1,42,1},
      MessageBusSubscriptionV1{2,42,1},
      MessageBusSubscriptionV1{1,48,1}};
  InProcessMessageBusV1 bus(config);
  assert(bus.valid());
  assert(bus.try_publish(kFirst)==Status::WrongThread);
  assert(bus.bind_producer()==QueueStatusV1::Ok);
  for (std::size_t i=0;i<config.size();++i)
    assert(bus.bind_consumer(i)==QueueStatusV1::Ok);

  assert(bus.try_publish(kFirst)==Status::Published);
  assert(bus.try_publish(kSecond)==Status::Backpressure);
  const auto first=bus.front(0);
  assert(first.status==QueueStatusV1::Ok && first.message.kind==42 &&
         identity_of(first.message.envelope)==identity_of(kFirst.envelope) &&
         std::ranges::equal(first.message.payload,kPayload));
  assert(bus.front(0).message.payload.data()==first.message.payload.data());
  assert(bus.front(1).status==QueueStatusV1::Ok);
  assert(bus.front(2).status==QueueStatusV1::Empty);
  assert(bus.front(3).status==QueueStatusV1::Empty);
  assert(bus.discard_front(0)==QueueStatusV1::Ok);
  assert(bus.front(0).status==QueueStatusV1::Empty);
  assert(bus.discard_front(1)==QueueStatusV1::Ok);
  assert(bus.try_publish(kSecond)==Status::Published);
  for (const auto index : {0U,1U}) {
    const auto next=bus.front(index);
    assert(next.status==QueueStatusV1::Ok &&
           identity_of(next.message.envelope)==identity_of(kSecond.envelope) &&
           next.message.payload.empty());
    assert(bus.discard_front(index)==QueueStatusV1::Ok);
  }

  auto unrelated=kFirst;
  unrelated.kind=53;
  assert(bus.try_publish(unrelated)==Status::NoSubscriber);
  unrelated.kind=0;
  assert(bus.try_publish(unrelated)==Status::InvalidFrame);
  std::thread stranger([&] {
    assert(bus.try_publish(kFirst)==Status::WrongThread);
    assert(bus.front(0).status==QueueStatusV1::WrongThread);
  });
  stranger.join();
  assert(bus.discard_front(0)==QueueStatusV1::Empty);
}

void overlapping_subscribers() {
  const std::array config{
      MessageBusSubscriptionV1{1,42,1},MessageBusSubscriptionV1{1,42,1}};
  InProcessMessageBusV1 bus(config);
  assert(bus.bind_producer()==QueueStatusV1::Ok);
  std::latch published(1),observed(2),pressure_checked(1),
      released(2),retry_published(1);
  const auto subscribe=[&](std::size_t index,bool early_release) {
    assert(bus.bind_consumer(index)==QueueStatusV1::Ok);
    published.wait();
    const auto first=bus.front(index);
    assert(first.status==QueueStatusV1::Ok &&
           std::ranges::equal(first.message.payload,kPayload));
    if (early_release) assert(bus.discard_front(index)==QueueStatusV1::Ok);
    observed.count_down();
    pressure_checked.wait();
    if (early_release) {
      assert(bus.front(index).status==QueueStatusV1::Empty);
    } else {
      assert(std::ranges::equal(first.message.payload,kPayload));
      assert(bus.discard_front(index)==QueueStatusV1::Ok);
    }
    released.count_down();
    retry_published.wait();
    const auto second=bus.front(index);
    assert(second.status==QueueStatusV1::Ok &&
           identity_of(second.message.envelope)==identity_of(kSecond.envelope));
    assert(bus.discard_front(index)==QueueStatusV1::Ok);
  };
  std::thread fast(subscribe,0,true);
  std::thread slow(subscribe,1,false);
  assert(bus.try_publish(kFirst)==Status::Published);
  published.count_down();
  observed.wait();
  assert(bus.try_publish(kSecond)==Status::Backpressure);
  pressure_checked.count_down();
  released.wait();
  assert(bus.try_publish(kSecond)==Status::Published);
  retry_published.count_down();
  fast.join();
  slow.join();
}

void exact_source_isolation() {
  const std::array config{
      MessageBusSubscriptionV2{1,42,1,7,9},
      MessageBusSubscriptionV2{1,42,1,8,10},
      MessageBusSubscriptionV2{1,42,2,0,0}};
  InProcessMessageBusV1 bus(config);
  assert(bus.valid());
  assert(bus.bind_producer()==QueueStatusV1::Ok);
  for (std::size_t i=0;i<config.size();++i)
    assert(bus.bind_consumer(i)==QueueStatusV1::Ok);
  assert(bus.try_publish(kFirst)==Status::Published);
  auto other=kFirst;
  other.envelope.partition_key=8;
  other.envelope.producer_id=10;
  assert(bus.try_publish(other)==Status::Published);
  assert(bus.front(0).status==QueueStatusV1::Ok);
  assert(bus.front(1).status==QueueStatusV1::Ok);
  assert(bus.front(2).status==QueueStatusV1::Ok);
  assert(bus.discard_front(1)==QueueStatusV1::Ok);
  assert(bus.try_publish(other)==Status::Backpressure);
  assert(bus.front(1).status==QueueStatusV1::Empty);
  assert(bus.discard_front(2)==QueueStatusV1::Ok);
  assert(bus.try_publish(other)==Status::Published);
  other.envelope.partition_key=11;
  assert(bus.try_publish(other)==Status::Backpressure);
  assert(bus.discard_front(2)==QueueStatusV1::Ok);
  assert(bus.try_publish(other)==Status::Published);
  assert(bus.front(0).status==QueueStatusV1::Ok);
  const std::array exact_only{MessageBusSubscriptionV2{1,42,1,7,9}};
  InProcessMessageBusV1 exact_bus(exact_only);
  assert(exact_bus.bind_producer()==QueueStatusV1::Ok);
  assert(exact_bus.bind_consumer(0)==QueueStatusV1::Ok);
  assert(exact_bus.try_publish(other)==Status::NoSubscriber);
}

} // namespace

int main() {
  bounded_fanout();
  overlapping_subscribers();
  exact_source_isolation();
  const std::array invalid{MessageBusSubscriptionV1{1,42,0}};
  InProcessMessageBusV1 bus(invalid);
  assert(!bus.valid() && bus.bind_producer()==QueueStatusV1::InvalidConfig);
  assert(bus.front(0).status==QueueStatusV1::InvalidConfig);
}
