#ifdef NDEBUG
#undef NDEBUG
#endif
#include <gtrader/runtime/in_memory_partition_event_loop_v1.hpp>
#include <gtrader/runtime/owner_replay_v1.hpp>

#include <array>
#include <cassert>
#include <cstdint>
#include <string_view>
#include <utility>

namespace {
using namespace gtrader::runtime;
using Word=std::uint64_t;
constexpr ReplayScopeV1 scope{1,7,42,1};
enum class Action { Open,Configure,Timer,Fill };
enum class Decision { Opened,Configured,Wait,RequestCancel,AlreadyFilled,Filled };
struct Input {
  Action action{};
  Word value{};
  bool operator==(const Input&) const=default;
};
struct State {
  Decision decision{};
  Word elapsed_ns{},timeout_ns{},remaining{},cancel_requests{};
  bool operator==(const State&) const=default;
};
using Recorder=OwnerRecorderV1<Input,State>;
using Replay=OwnerReplayV1<Input,State>;
using Rows=std::array<OwnerRecordV1<Input,State>,5>;

// One simulated order. Changing the timeout retains the original opening
// instant. Only the timer delivery may request cancellation. A request does
// not release the order and cannot suppress an arriving fill.
struct Order {
  Recorder* recorder{};
  State state{};
  Word opened_ns{};
  BusinessClockV1 clock{};
  Input command{};
  struct Port {
    Order* owner;
    EventEnvelopeV1 event{};
    Input input{};
  };
  Port timer{this},fill{this};
  std::array<CompletionPortV1,2> ports;
  InMemoryPartitionExecutorV1 executor{1,7,10,1,2};
  InMemoryPartitionEventLoopV1 loop;

  explicit Order(bool timer_first,Recorder* sink=nullptr)
      :recorder(sink),
       // The fourth tick starts at port 1 after three prior rotations.
       ports{{{timer_first ? &fill : &timer,poll},{timer_first ? &timer : &fill,poll}}},
       loop(executor,{this,
          [](void*,const EventEnvelopeV1&) noexcept {return PartitionPrepareStatusV2::Ready;},
          [](void* p,const EventEnvelopeV1& e) noexcept {
            auto& self=*static_cast<Order*>(p);
            self.consume(e,self.command);
          }},ports) {
    assert(executor.bind_producer() && loop.bind_owner());
  }

  static CompletionPollStatusV1 poll(void* p) noexcept {
    auto& port=*static_cast<Port*>(p);
    if (!port.event.event_id) return CompletionPollStatusV1::Empty;
    port.owner->consume(port.event,port.input);
    port.event={};
    return CompletionPollStatusV1::Consumed;
  }

  void consume(const EventEnvelopeV1& event,Input input) noexcept {
    assert(HotPathIoScopeV1::active());
    const Word now=clock.now_ns();
    if (input.action==Action::Open) opened_ns=now;
    assert(now>=opened_ns);
    state.elapsed_ns=now-opened_ns;
    switch (input.action) {
    case Action::Open:
      state.remaining=input.value;
      state.timeout_ns=9;
      state.decision=Decision::Opened;
      break;
    case Action::Configure:
      state.timeout_ns=input.value;
      state.decision=Decision::Configured;
      break;
    case Action::Timer:
      if (!state.remaining) state.decision=Decision::AlreadyFilled;
      else if (state.elapsed_ns<state.timeout_ns) state.decision=Decision::Wait;
      else {
        ++state.cancel_requests;
        state.decision=Decision::RequestCancel;
      }
      break;
    case Action::Fill:
      assert(input.value==state.remaining);
      state.remaining-=input.value;
      state.decision=Decision::Filled;
      break;
    }
    // The producers use independent clock origins. Source time must never
    // determine either the timeout decision or the order of these deliveries.
    const Word source_ns=event.producer_id*1000+event.producer_sequence;
    if (recorder) assert(recorder->record(event,source_ns,now,input,state));
  }

  bool apply(EventEnvelopeV1 e,Input input,BusinessClockV1 time) {
    clock=time;
    if (e.producer_id==10) {
      command=input;
      return executor.try_submit(e)==PartitionSubmitStatusV1::Accepted &&
          loop.tick().command==PartitionDrainStatusV1::Drained;
    }
    auto& port=input.action==Action::Timer ? timer : fill;
    port={this,e,input};
    return loop.tick().completions==1;
  }

  std::string_view compare(State expected) const {
    if (state.decision!=expected.decision) return "decision";
    if (state.timeout_ns!=expected.timeout_ns) return "timeout_ns";
    if (state.elapsed_ns!=expected.elapsed_ns) return "elapsed_ns";
    if (state.remaining!=expected.remaining) return "remaining";
    if (state.cancel_requests!=expected.cancel_requests) return "cancel_requests";
    return {};
  }
};

BusinessClockV1 sample(const Word& now) {
  return {&now,[](const void* p) noexcept { return *static_cast<const Word*>(p); }};
}

Rows exercise(bool timer_first,BusinessClockV1 opening) {
  Recorder recorder(scope,5);
  Order live(timer_first,&recorder);
  assert(live.apply({1,1,7,10,1,1},{Action::Open,4},opening));
  Word now=live.opened_ns+2;
  assert(live.apply({2,1,7,10,2,1,1},{Action::Configure,17},sample(now)));
  now=live.opened_ns+9;
  assert(live.apply({3,1,7,20,1,1,1},{Action::Timer},sample(now)));
  assert(live.state.decision==Decision::Wait && !live.state.cancel_requests);
  now=live.opened_ns+17;
  live.clock=sample(now);
  live.timer={&live,{4,1,7,20,2,1,2},{Action::Timer}};
  live.fill={&live,{5,1,7,30,1,1,1},{Action::Fill,4}};
  assert(live.loop.tick().completions==2);
  assert(!live.state.remaining && live.state.cancel_requests==(timer_first ? 1U : 0U));
  assert(live.state.decision==(timer_first ? Decision::Filled : Decision::AlreadyFilled));

  Rows rows;
  assert(recorder.bind_archive());
  for (auto& row:rows) {
    auto item=recorder.take();
    assert(item.value);
    row=*item.value;
  }
  const auto cut=recorder.cut();
  assert(rows[3].owner_ns==rows[4].owner_ns && rows[3].source_ns!=rows[4].source_ns);
  assert(rows[3].expected.decision==(timer_first ? Decision::RequestCancel : Decision::Filled));
  for (unsigned speed:{1U,4U}) {
    Replay replay(scope,cut,rows);
    Order isolated(!timer_first);
    replay.advance(isolated,16/speed,speed);
    assert(isolated.state==rows[2].expected);
    replay.advance(isolated,UINT64_MAX,0);
    assert(isolated.state==rows[2].expected && replay.clock().now_ns()==rows[2].owner_ns);
    replay.advance(isolated,16/speed+1,speed);
    assert(replay.complete() && isolated.state==live.state);
  }
  Replay paused(scope,cut,rows);
  Order stepper(!timer_first);
  assert(paused.warm_to(stepper,4));
  assert(paused.step(stepper) && stepper.state==rows[3].expected);
  assert(paused.step(stepper) && paused.complete() && stepper.state==live.state);

  auto wrong=rows;
  --wrong[3].owner_ns;
  Replay early(scope,cut,wrong);
  Order premature(!timer_first);
  early.advance(premature,17);
  assert(early.difference().ordinal==4 &&
         early.difference().field==(timer_first ? "decision" : "elapsed_ns"));

  wrong=rows;
  wrong[1].input.value=9;
  Replay configuration(scope,cut,wrong);
  Order earlier(!timer_first);
  configuration.advance(earlier,17);
  assert(configuration.difference().ordinal==2 &&
         configuration.difference().field=="timeout_ns");

  wrong=rows;
  std::swap(wrong[3].input,wrong[4].input);
  std::swap(wrong[3].event,wrong[4].event);
  std::swap(wrong[3].source_ns,wrong[4].source_ns);
  Replay reordered(scope,cut,wrong);
  Order other(!timer_first);
  reordered.advance(other,17);
  assert(reordered.difference().ordinal==4 && reordered.difference().field=="decision");
  assert(!reordered.step(other));
  return rows;
}
}

int main() {
  for (bool timer_first:{true,false}) {
    const auto real=exercise(timer_first,BusinessClockV1::steady());
    const Word origin=UINT64_MAX-17;
    const auto shifted=exercise(timer_first,sample(origin));
    for (std::size_t i=0;i<real.size();++i) assert(real[i].expected==shifted[i].expected);
  }
}
