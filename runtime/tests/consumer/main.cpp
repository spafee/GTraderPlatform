#include <gtrader/runtime/bounded_spsc_queue_v1.hpp>
#include <gtrader/runtime/in_memory_partition_event_loop_v1.hpp>

#include <array>

int main() {
  using namespace gtrader::runtime;

  BoundedSpscQueueV1<EventEnvelopeV1> queue(1);
  const EventEnvelopeV1 event{1,1,7,9,1};
  if (queue.bind_producer()!=QueueStatusV1::Ok ||
      queue.bind_consumer()!=QueueStatusV1::Ok ||
      queue.try_emplace(event)!=QueueStatusV1::Ok)
    return 1;
  const auto next=queue.try_take();
  if (!next.value || next.status!=QueueStatusV1::Ok)
    return 2;

  unsigned committed=0;
  PartitionTransitionV2 transition{
      &committed,
      [](void*,const EventEnvelopeV1&) noexcept {
        return PartitionPrepareStatusV2::Ready;
      },
      [](void* context,const EventEnvelopeV1&) noexcept {
        ++*static_cast<unsigned*>(context);
      }};
  InMemoryPartitionExecutorV1 executor(1,7,9,1,2);
  const std::array ports{CompletionPortV1{
      nullptr,[](void*) noexcept { return CompletionPollStatusV1::Empty; }}};
  InMemoryPartitionEventLoopV1 loop(executor,transition,ports);
  if (!executor.bind_producer() || !loop.bind_owner() ||
      executor.try_submit(*next.value)!=PartitionSubmitStatusV1::Accepted)
    return 3;
  const auto result=loop.tick();
  return result.status==EventLoopTickStatusV1::Progress && committed==1 ? 0 : 4;
}
