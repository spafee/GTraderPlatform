#include <gtrader/runtime/checkpoint_service_v1.hpp>
#include <optional>
#include <semaphore>
#include <gtrader/runtime/service_thread_v1.hpp>
#include <cassert>
using namespace gtrader::runtime;
namespace {
// Both cursors cover the next boundary. Only a monotonic source is valid.
void checkpoint_cursor(std::uint64_t second,bool valid) {
  std::binary_semaphore first_image{0};
  unsigned polls=0,writes=0;
  CheckpointServiceV1 service(
      [&]() -> std::optional<std::uint64_t> { return ++polls==1 ? 10 : second; },
      [&](std::uint64_t from,std::uint64_t to) {
        assert(from==4*writes && to==from+4);
        if (++writes==1) first_image.release();
        return true;
      });
  assert(service.request(4));
  assert(first_image.try_acquire_for(std::chrono::seconds(5)));
  assert(service.request(8));
  assert(service.drain()==valid);
  assert(service.failed()==!valid && polls==2);
  assert(writes==(valid ? 2U : 1U) && service.images()==writes);
  assert(service.completed()==4*writes && !service.request(12));
}
}

int main() {
  checkpoint_cursor(10,true);
  checkpoint_cursor(11,true);
  checkpoint_cursor(9,false);
  int result=0;
  {
    ServiceThreadV1 worker([&](const auto& stop) {
      while (!stop.load(std::memory_order_acquire)) std::this_thread::yield();
      ++result;
    });
    assert(worker.joinable());
    try { worker.start([](const auto&){}); assert(false); } catch (const std::logic_error&) {}
  }
  assert(result==1);
  ServiceThreadV1 natural([&](const auto&){++result;});
  natural.join();
  natural.join();
  assert(!natural.joinable() && result==2);
  ServiceThreadV1 closed;
  closed.request_stop();
  try { closed.start([](const auto&){}); assert(false); } catch (const std::logic_error&) {}
  ServiceAlarmV1 alarm;
  alarm.sample(1,10);
  alarm.sample(0,9);
  alarm.sample(3,15);
  alarm.sample(0,19);
  assert(alarm.events==1 && alarm.samples==2 && alarm.peak==3 &&
         alarm.duration_ns==9 && alarm.last_recovery_ns==9 && !alarm.active);
}
