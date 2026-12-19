#ifdef NDEBUG
#undef NDEBUG
#endif
#include <gtrader/runtime/owner_replay_v1.hpp>
#include <gtrader/runtime/in_memory_partition_event_loop_v1.hpp>
#include <array>
#include <cassert>
#include <thread>

using namespace gtrader::runtime;
namespace {
using U=std::uint64_t;
enum class Action { QuoteA,QuoteB,Fill,Cancel,Cancelled };
struct Input {
  Action action{};
  U lots{};
  bool operator==(const Input&) const=default;
};
struct View {
  U now{},sent{},reserved{},filled{},cancelled{},request_remaining{};
};
using Recorder=OwnerRecorderV1<Input,View>;
using Record=OwnerRecordV1<Input,View>;
using Replay=OwnerReplayV1<Input,View>;
constexpr ReplayScopeV1 scope{1,7,11,42};

// Each completion callback checks the recorded turn before consuming.
// Opposite port layouts must not reorder same-time completions.
struct Domain {
  View view{};
  Input pending{};
  EventEnvelopeV1 event{};
  U time{};
  Recorder* sink{};
  bool ready{},simultaneous{};
  struct Port { Domain* owner; bool cancel; };
  Port fill{this,false},cancel{this,true};
  InMemoryPartitionExecutorV1 executor{1,7,9,1,4};
  static CompletionPollStatusV1 poll(void* raw) noexcept {
    auto& p=*static_cast<Port*>(raw);
    auto& d=*p.owner;
    if (d.simultaneous) {
      // Both inputs are already published. Only the actual port poll
      // determines which transition observes the original reservation.
      d.event=p.cancel ? EventEnvelopeV1{1,1,7,20,1,8,0,1}
                       : EventEnvelopeV1{3,1,7,10,3,8,0,1};
      d.pending=p.cancel ? Input{Action::Cancel,0} : Input{Action::Fill,4};
      d.ready=true;
    }
    if (!d.ready || (d.pending.action==Action::Cancel)!=p.cancel)
      return CompletionPollStatusV1::Empty;
    assert(HotPathIoScopeV1::active());
    auto& v=d.view;
    v.now=d.time;
    const auto lots=d.pending.lots;
    switch (d.pending.action) {
    case Action::QuoteA: v.reserved=10; ++v.sent; break;
    case Action::QuoteB: break;
    case Action::Fill: v.filled+=lots; v.reserved-=lots; break;
    case Action::Cancel: v.request_remaining=v.reserved; break;
    case Action::Cancelled: v.cancelled+=lots; v.reserved-=lots; break;
    }
    if (d.sink) assert(d.sink->record(d.event,100-v.now,v.now,d.pending,v));
    d.ready=false;
    return CompletionPollStatusV1::Consumed;
  }
  std::array<CompletionPortV1,2> ports;
  InMemoryPartitionEventLoopV1 loop;
  explicit Domain(bool reverse=false):ports{{{reverse ? &cancel : &fill,poll},
                                            {reverse ? &fill : &cancel,poll}}},
      loop(executor,{this,
          [](void*,const EventEnvelopeV1&) noexcept {return PartitionPrepareStatusV2::Ready;},
          [](void*,const EventEnvelopeV1&) noexcept {assert(false);}},ports) {
    assert(executor.bind_producer() && loop.bind_owner());
  }
  bool apply(EventEnvelopeV1 e,Input input,BusinessClockV1 clock) {
    time=clock.now_ns();
    pending=input;
    event=e;
    ready=true;
    return loop.tick().completions==1 && !ready;
  }
  bool duplicate(EventEnvelopeV1,Input,BusinessClockV1 clock) {
    view.now=clock.now_ns();
    return true;
  }
  std::string_view compare(View expected) const {
    if (view.now!=expected.now) return "now";
    if (view.sent!=expected.sent) return "sent";
    if (view.reserved!=expected.reserved) return "reserved";
    if (view.filled!=expected.filled) return "filled";
    if (view.cancelled!=expected.cancelled) return "cancelled";
    if (view.request_remaining!=expected.request_remaining) return "request_remaining";
    return {};
  }
};

void scenario(bool reverse) {
  Recorder recorder(scope,8);
  Domain live(reverse);
  live.sink=&recorder;
  std::array<Input,6> inputs{{{Action::QuoteA,0},{Action::QuoteB,0},{Action::Fill,4},
                              {Action::Cancel,0},{Action::Fill,2},{Action::Cancelled,4}}};

  const U times[]{10,12,15,15,18,22};
  for (U i=0;i<inputs.size();++i) {
    if (i==2) {
      live.simultaneous=true;
      live.time=times[i];
      assert(live.loop.tick().completions==2);
      live.simultaneous=false;
      ++i;
      continue;
    }
    const EventEnvelopeV1 event{i+1,1,7,10,i+1,8,0,1};
    assert(live.apply(event,inputs[i],{&times[i],[](const void* p) noexcept {
      return *static_cast<const U*>(p);
    }}));
  }
  assert(live.view.request_remaining==(reverse ? 10 : 6));
  std::vector<Record> rows;
  std::thread archive([&] {
    assert(recorder.bind_archive());
    while (auto row=recorder.take().value) rows.push_back(*row);
  });
  archive.join();
  auto cut=recorder.cut();
  for (unsigned speed:{0,1,4}) {
    Replay replay(scope,cut,rows);
    Domain isolated(!reverse);
    replay.advance(isolated,1,speed);
    assert(isolated.view.now==(speed==0 ? 0 : speed==1 ? 10 : 12));
    if (!speed) while (replay.step(isolated)) {}
    else replay.advance(isolated,12,speed);
    assert(replay.complete() && isolated.compare(live.view).empty());
    assert(isolated.view.filled==6 && isolated.view.cancelled==4 && isolated.view.sent==1);
  }
  Replay range(scope,cut,rows);
  Domain warm;
  assert(range.warm_to(warm,4) && warm.view.now==15);
  assert(!range.warm_to(warm,3));
  range.advance(warm,12);
  assert(range.complete() && warm.compare(live.view).empty());
  auto wrong=scope;
  ++wrong.revision;
  assert(Replay(wrong,cut,rows).difference().field=="scope");
  auto bad=rows;
  std::swap(bad[2],bad[3]);
  assert(Replay(scope,cut,bad).difference().ordinal==3);
  bad[2].ordinal=3;
  bad[3].ordinal=4;
  bad[2].expected=rows[2].expected;
  Replay divergence(scope,cut,bad);
  Domain isolated;
  divergence.advance(isolated,100);
  assert(divergence.difference().ordinal==3 && divergence.difference().field=="reserved");
  assert(!divergence.step(isolated));
  bad=rows;
  bad.erase(bad.begin()+1);
  assert(Replay(scope,cut,bad).difference().ordinal==2);
  bad=rows;
  bad.pop_back();
  assert(Replay(scope,cut,bad).difference().field=="coverage");
  bad=rows;
  bad[0].version=0;
  assert(Replay(scope,cut,bad).difference().field=="version");
  bad=rows;
  bad[3].owner_ns=9;
  assert(Replay(scope,cut,bad).difference().field=="owner_ns");
  rows.push_back(rows.back());
  rows.back().ordinal=++cut.attempted;
  ++rows.back().owner_ns;
  Replay stale(scope,cut,rows);
  Domain old;
  stale.advance(old,100);
  assert(stale.difference().ordinal==7 && stale.difference().field=="now");
  rows.back().expected.now=rows.back().owner_ns;
  Replay repeated(scope,cut,rows);
  Domain once;
  repeated.advance(once,100);
  assert(repeated.complete() && once.view.cancelled==4);
  ++rows.back().event.event_id;
  assert(Replay(scope,cut,rows).difference().field=="producer_sequence");
  --rows.back().event.event_id;
  rows.back().input.lots++;
  assert(Replay(scope,cut,rows).difference().field=="identity");
}
}
void concurrent_archive() {
  constexpr U count=4096;
  Recorder recorder(scope,count);
  std::thread archive([&] {
    assert(recorder.bind_archive());
    for (U n=1;n<=count;) {
      auto result=recorder.take();
      if (result.status==QueueStatusV1::Empty) {
        std::this_thread::yield();
        continue;
      }
      assert(result.status==QueueStatusV1::Ok && result.value->ordinal==n);
      assert(result.value->event.event_id==n && result.value->owner_ns==n);
      ++n;
    }
  });
  for (U n=1;n<=count;++n) assert(recorder.record({n,1,7,10,n},n,n,{},{}));
  archive.join();
  assert(!recorder.cut().first_loss && recorder.cut().attempted==count);
}

int main() {
  const auto clock=BusinessClockV1::steady();
  const auto before=clock.now_ns();
  assert(clock.now_ns()>=before);
  Recorder wrong(scope,2);
  assert(wrong.record({1,1,7,10,1},0,1,{},{}));
  std::thread other([&]{ assert(!wrong.record({2,1,7,10,2},0,2,{},{})); });
  other.join();
  assert(wrong.cut().first_loss==1);
  concurrent_archive();
  scenario(false);
  scenario(true);
  Recorder stalled(scope,2);
  for (U i=1;i<=4;++i)
    assert(stalled.record({i,1,7,3,i},0,i,{},{})==(i<=2));
  assert(stalled.cut().attempted==4 && stalled.cut().first_loss==3);
  assert(Replay(scope,stalled.cut(),{}).difference().field=="loss");
}
