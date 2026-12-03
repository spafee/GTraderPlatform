#include <gtrader/runtime/in_memory_partition_event_loop_v1.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <array>
#include <atomic>
#include <cstdlib>
#include <new>
#include <thread>

using namespace gtrader::runtime;

thread_local bool count_allocation{};
thread_local unsigned allocations{};
void* operator new(std::size_t size) {
  if (count_allocation) ++allocations;
  if (void* value=std::malloc(size)) return value;
  throw std::bad_alloc();
}
void operator delete(void* value) noexcept { std::free(value); }
void operator delete(void* value,std::size_t) noexcept { std::free(value); }

namespace {
struct State {
  bool ack_ready{};
  bool slot_busy{true};
  bool always_ready{};
  bool fatal{},drained{};
  unsigned polls{};
  unsigned commits{};
};

struct ThreeCommandState {
  bool a_pending{},ack_ready{},hold_b{true};
  unsigned ack_ticks{},tick_count{},committed{};
  std::array<std::uint64_t,3> order{};
};

CompletionPollStatusV1 poll_three(void* raw) noexcept {
  auto& state=*static_cast<ThreeCommandState*>(raw);
  if (!state.a_pending) return CompletionPollStatusV1::Empty;
  if (!state.ack_ready) return CompletionPollStatusV1::RetryLater;
  state.a_pending=false;
  state.ack_ticks=state.tick_count;
  return CompletionPollStatusV1::Consumed;
}

PartitionTransitionV2 three_transition(ThreeCommandState& state) {
  return {&state,
      [](void* raw,const EventEnvelopeV1& event) noexcept {
        auto& value=*static_cast<ThreeCommandState*>(raw);
        if (value.a_pending || (event.producer_sequence==2 && value.hold_b))
          return PartitionPrepareStatusV2::RetryLater;
        return PartitionPrepareStatusV2::Ready;
      },
      [](void* raw,const EventEnvelopeV1& event) noexcept {
        auto& value=*static_cast<ThreeCommandState*>(raw);
        value.order[value.committed++]=event.producer_sequence;
        if (event.producer_sequence==1) value.a_pending=true;
      }};
}

CompletionPollStatusV1 poll_ack(void* raw) noexcept {
  auto& state=*static_cast<State*>(raw);
  ++state.polls;
  assert(HotPathIoScopeV1::active());
  if (state.fatal) return CompletionPollStatusV1::Fatal;
  if (state.always_ready) {
    state.slot_busy=false;
    return CompletionPollStatusV1::Consumed;
  }
  if (state.slot_busy && !state.ack_ready)
    return CompletionPollStatusV1::RetryLater;
  if (state.ack_ready) {
    state.ack_ready=false;
    state.slot_busy=false;
    return CompletionPollStatusV1::Consumed;
  }
  return CompletionPollStatusV1::Empty;
}

PartitionTransitionV2 transition(State& state) {
  return {&state,
      [](void* raw,const EventEnvelopeV1&) noexcept {
        auto& value=*static_cast<State*>(raw);
        return value.slot_busy ? PartitionPrepareStatusV2::RetryLater :
            PartitionPrepareStatusV2::Ready;
      },
      [](void* raw,const EventEnvelopeV1&) noexcept {
        auto& value=*static_cast<State*>(raw);
        ++value.commits;
        value.slot_busy=true;
      }};
}

EventEnvelopeV1 event(std::uint64_t sequence) {
  return {sequence,1,7,9,sequence,0,0,1};
}
}

int main() {
  State state;
  InMemoryPartitionExecutorV1 executor(1,7,9,1,2);
  assert(executor.bind_producer());
  const std::array ports{CompletionPortV1{&state,&poll_ack}};
  InMemoryPartitionEventLoopV1 loop(executor,transition(state),ports);
  assert(loop.bind_owner());
  assert(executor.try_submit(event(1))==PartitionSubmitStatusV1::Accepted);
  assert(executor.try_submit(event(2))==PartitionSubmitStatusV1::Accepted);
  assert(executor.try_submit(event(3))==PartitionSubmitStatusV1::Backpressure);
  auto first=loop.tick();
  assert(first.status==EventLoopTickStatusV1::Backpressure &&
         first.command==PartitionDrainStatusV1::Backpressure &&
         first.completions==0 && state.commits==0);
  state.ack_ready=true;
  auto second=loop.tick();
  assert(second.status==EventLoopTickStatusV1::Progress &&
         second.completions==1 &&
         second.command==PartitionDrainStatusV1::Drained &&
         state.commits==1 && executor.pending()==1);
  state.always_ready=true;
  assert(loop.tick().command==PartitionDrainStatusV1::Drained);
  assert(state.commits==2 && executor.pending()==0 && state.polls==3);
  count_allocation=true;
  assert(loop.tick().completions==1);
  count_allocation=false;
  assert(allocations==0);

  std::atomic<EventLoopTickStatusV1> outsider{};
  std::thread wrong([&] { outsider.store(loop.tick().status); });
  wrong.join();
  assert(outsider.load()==EventLoopTickStatusV1::WrongThread);
  assert(!loop.request_stop());
  state.fatal=true;
  assert(loop.tick().status==EventLoopTickStatusV1::Faulted);
  assert(!loop.healthy());
  assert(executor.try_submit(event(3))==PartitionSubmitStatusV1::Faulted);
  assert(loop.state()==EventLoopStateV1::Faulted);
  assert(loop.tick().status==EventLoopTickStatusV1::Faulted);

  InMemoryPartitionExecutorV1 invalid(1,7,9,1,2);
  std::array<CompletionPortV1,9> too_many{};
  InMemoryPartitionEventLoopV1 invalid_loop(
      invalid,transition(state),too_many);
  assert(!invalid_loop.healthy() && !invalid_loop.bind_owner() &&
         invalid_loop.tick().command==PartitionDrainStatusV1::Empty);

  State one,two;
  one.always_ready=two.always_ready=true;
  InMemoryPartitionExecutorV1 two_port_executor(1,7,9,1,2);
  assert(two_port_executor.bind_producer());
  const std::array two_ports{CompletionPortV1{&one,&poll_ack},
                             CompletionPortV1{&two,&poll_ack}};
  InMemoryPartitionEventLoopV1 two_port_loop(
      two_port_executor,transition(one),two_ports);
  assert(two_port_loop.bind_owner());
  assert(two_port_executor.try_submit(event(1))==
         PartitionSubmitStatusV1::Accepted);
  const auto multi=two_port_loop.tick();
  assert(multi.completions==2 &&
         multi.command==PartitionDrainStatusV1::Drained &&
         one.polls==1 && two.polls==1 && one.commits==1);
  assert(two_port_loop.tick().completions==2 &&
         one.polls==2 && two.polls==2 && one.commits==1);

  ThreeCommandState abc;
  InMemoryPartitionExecutorV1 abc_executor(1,7,9,1,2);
  assert(abc_executor.bind_producer());
  const std::array abc_ports{CompletionPortV1{&abc,&poll_three}};
  InMemoryPartitionEventLoopV1 abc_loop(
      abc_executor,three_transition(abc),abc_ports);
  assert(abc_loop.bind_owner());
  assert(abc_executor.try_submit(event(1))==PartitionSubmitStatusV1::Accepted);
  ++abc.tick_count;
  assert(abc_loop.tick().command==PartitionDrainStatusV1::Drained);
  assert(abc_executor.try_submit(event(2))==PartitionSubmitStatusV1::Accepted);
  assert(abc_executor.try_submit(event(3))==PartitionSubmitStatusV1::Accepted);
  assert(abc_executor.try_submit(event(4))==PartitionSubmitStatusV1::Backpressure);
  ++abc.tick_count;
  assert(abc_loop.tick().command==PartitionDrainStatusV1::Backpressure);
  abc.ack_ready=true;
  ++abc.tick_count;
  const auto ack_tick=abc_loop.tick();
  assert(ack_tick.completions==1 &&
         ack_tick.command==PartitionDrainStatusV1::Backpressure &&
         abc.ack_ticks==3 && abc.committed==1 &&
         abc_executor.pending()==2);
  abc.hold_b=false;
  ++abc.tick_count;
  assert(abc_loop.tick().command==PartitionDrainStatusV1::Drained);
  ++abc.tick_count;
  assert(abc_loop.tick().command==PartitionDrainStatusV1::Drained);
  assert((abc.order==std::array<std::uint64_t,3>{1,2,3}) &&
         abc_executor.pending()==0);
  State graceful;
  graceful.slot_busy=false;
  InMemoryPartitionExecutorV1 closing(1,7,9,1,2);
  const std::array graceful_ports{CompletionPortV1{&graceful,&poll_ack,
      [](void* context) noexcept {
        assert(HotPathIoScopeV1::active());
        return static_cast<State*>(context)->drained;
      }}};
  InMemoryPartitionEventLoopV1 shutdown(closing,transition(graceful),
                                       graceful_ports);
  assert(shutdown.state()==EventLoopStateV1::NotStarted);
  assert(!shutdown.request_stop());
  assert(closing.bind_producer() && shutdown.bind_owner());
  assert(shutdown.state()==EventLoopStateV1::Running);
  assert(closing.try_submit(event(1))==PartitionSubmitStatusV1::Accepted);
  std::thread wrong_stop([&] { assert(!shutdown.request_stop()); });
  wrong_stop.join();
  assert(shutdown.request_stop());
  assert(shutdown.state()==EventLoopStateV1::Quiescing);
  assert(closing.try_submit(event(2))==PartitionSubmitStatusV1::Closed);
  assert(shutdown.tick().command==PartitionDrainStatusV1::Drained);
  assert(shutdown.state()==EventLoopStateV1::Draining);
  graceful.slot_busy=false; // Empty poll while an asynchronous result can arrive.
  assert(shutdown.tick().status==EventLoopTickStatusV1::Idle);
  assert(shutdown.state()==EventLoopStateV1::Draining);
  graceful.ack_ready=true;
  graceful.drained=true;
  assert(shutdown.tick().completions==1);
  assert(shutdown.tick().status==EventLoopTickStatusV1::Stopped);
  assert(shutdown.state()==EventLoopStateV1::Stopped && shutdown.request_stop());
  const auto polls=graceful.polls;
  assert(shutdown.tick().status==EventLoopTickStatusV1::Stopped &&
         graceful.polls==polls && graceful.commits==1);

}
