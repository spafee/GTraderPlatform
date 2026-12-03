#include <gtrader/runtime/in_process_message_bus_v1.hpp>

#include <algorithm>
#include <array>
#include <cassert>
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

void separate_consumer_thread() {
  const std::array config{MessageBusSubscriptionV1{1,42,1}};
  InProcessMessageBusV1 bus(config);
  assert(bus.bind_producer()==QueueStatusV1::Ok);
  assert(bus.try_publish(kFirst)==Status::Published);
  std::thread consumer([&] {
    assert(bus.bind_consumer(0)==QueueStatusV1::Ok);
    assert(bus.front(0).status==QueueStatusV1::Ok);
    assert(std::ranges::equal(bus.front(0).message.payload,kPayload));
    assert(bus.discard_front(0)==QueueStatusV1::Ok);
  });
  consumer.join();
  assert(bus.try_publish(kSecond)==Status::Published);
}

} // namespace

int main() {
  bounded_fanout();
  separate_consumer_thread();
  const std::array invalid{MessageBusSubscriptionV1{1,42,0}};
  InProcessMessageBusV1 bus(invalid);
  assert(!bus.valid() && bus.bind_producer()==QueueStatusV1::InvalidConfig);
  assert(bus.front(0).status==QueueStatusV1::InvalidConfig);
}
