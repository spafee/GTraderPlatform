#include <gtrader/runtime/single_producer_admission_v1.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <latch>
#include <thread>

int main() {
  using gtrader::runtime::SingleProducerAdmissionV1;

  {
    SingleProducerAdmissionV1 admission;
    assert(!admission.closed() && !admission.close_complete());
    {
      const auto ticket=admission.try_enter();
      assert(ticket && !admission.try_enter());
    }
    assert(admission.try_enter());
    admission.close();
    admission.close();
    assert(admission.closed() && admission.close_complete());
    assert(!admission.try_enter());
  }
  {
    SingleProducerAdmissionV1 admission;
    std::latch entered{1};
    std::latch release{1};
    bool published=false;
    std::thread producer([&] {
      const auto ticket=admission.try_enter();
      assert(ticket);
      entered.count_down();
      release.wait();
      published=true;
    });

    entered.wait();
    admission.close();
    assert(admission.closed() && !admission.close_complete());
    assert(!admission.try_enter());
    release.count_down();
    producer.join();
    assert(admission.close_complete() && published);
    assert(!admission.try_enter());
  }
}
