#include <gtrader/ems/gateway_claim_queue_v1.hpp>

#include <cassert>
#include <thread>

using namespace gtrader::ems;

int main() {
  GatewayClaimQueueV1 queue(1);
  assert(queue.bind_producer());
  assert(!queue.bind_producer());
  assert(!queue.try_pop());
  assert(queue.pending()==0);
  std::thread consumer([&] {
    assert(queue.bind_consumer());
    assert(!queue.try_pop());
  });
  consumer.join();
  GatewayClaimQueueV1 invalid(0);
  assert(!invalid.bind_producer());
  assert(!invalid.bind_consumer());
  assert(!invalid.try_pop());
  assert(invalid.pending()==0);
}
