#include <gtrader/runtime/service_thread_v1.hpp>
#include <cassert>
using namespace gtrader::runtime;
int main() {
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
