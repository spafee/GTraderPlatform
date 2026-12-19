#ifdef NDEBUG
#undef NDEBUG
#endif
#include "in_memory_execution_fixture.hpp"
#include <gtrader/execution_projection/simulated_counter_v1.hpp>
#include <gtrader/runtime/owner_archive_v1.hpp>
#include <bit>
#include <gtrader/runtime/in_memory_partition_event_loop_v1.hpp>

#include <array>
#include <cstdlib>
#include <cstdio>
#include <fcntl.h>
#include "memory_thread_io.hpp"
#include <thread>

namespace {
using namespace gtrader;
using namespace execution_projection;
using namespace runtime;
using U=std::uint64_t;
using Kind=MemoryRouteKindV1;
using Status=InMemoryExecutionStatusV1;
using Fact=MemoryRouteFactV1;
constexpr MemoryScopeV1 scope{1,10,7,99,31,90,7,42,20241128,300,20,3,7};
constexpr CounterQueryScopeV1 account{1,10,7,99,20241128,31,90,7,42};
constexpr ReplayScopeV1 stream{1,7,42,1};

enum class Action { Quote,Accepted,Fill,Cancel,Cancelled };
struct Input {
  Action action{};
  U lots{};
  strategy_sim::NormalizedTopOfBookV1 quote{};
  Fact report{};
  U source_ns{};
  bool matches_source(const EventEnvelopeV1& e,U time) const {
    if (source_ns!=time || e.correlation_id!=86 || e.causation_id) return false;
    if (action==Action::Quote)
      return e.producer_id==quote.source.feed && e.producer_sequence==quote.sequence &&
             e.event_id==quote.sequence && quote.exchange_time_ns==time && !lots && report==Fact{};
    if (action==Action::Cancel)
      return e.producer_id==91 && e.producer_sequence==1 && e.event_id==91 &&
             !lots && report==Fact{};
    return e.producer_id==scope.producer_id && e.producer_sequence==report.source_sequence &&
           e.event_id==report.event_id && lots==report.lots &&
           ((action==Action::Fill && report.kind==Kind::Fill) ||
            (action==Action::Accepted && report.kind==Kind::Accepted) ||
            (action==Action::Cancelled && report.kind==Kind::Cancelled));
  }
  bool operator==(const Input&) const=default;
};
struct State {
  U now{},reserved{},cancelled{};
  std::int64_t position{};
  Status status{};
  Fact request{};
  bool operator==(const State&) const=default;
};

struct MemoryCodec {
  static constexpr U domain=1,schema=1,width=70;
  std::array<U,width> encode(const Input& i,const State& s) const {
    const auto& q=i.quote;
    std::array<U,width> w{static_cast<U>(i.action),i.lots,i.source_ns,
        q.source.tenant,q.source.feed,q.source.partition,q.source.epoch,
        q.sequence,q.venue,q.instrument,q.exchange_time_ns,q.receive_time_ns,
        q.trading_day.calendar_id,q.trading_day.calendar_revision,q.trading_day.yyyymmdd,
        std::bit_cast<U>(q.bid_ticks),std::bit_cast<U>(q.ask_ticks),q.bid_lots,q.ask_lots,
        s.now,s.reserved,s.cancelled,std::bit_cast<U>(s.position),static_cast<U>(s.status)};
    std::ranges::copy(memory_route_words_v1(i.report),w.begin()+24);
    std::ranges::copy(memory_route_words_v1(s.request),w.begin()+47);
    return w;
  }
  bool decode(std::span<const U> w,Input& i,State& s) const {
    if (w.size()!=width || w[0]>static_cast<U>(Action::Cancelled) ||
        w[14]>UINT32_MAX || w[23]>static_cast<U>(Status::QuoteCapacity)) return false;
    using Signed=std::int64_t;
    i.action=static_cast<Action>(w[0]);
    i.lots=w[1];
    i.source_ns=w[2];
    i.quote={{w[3],w[4],w[5],w[6]},w[7],w[8],w[9],w[10],w[11],
             {w[12],w[13],static_cast<std::uint32_t>(w[14])},
             std::bit_cast<Signed>(w[15]),std::bit_cast<Signed>(w[16]),w[17],w[18]};
    i.report=memory_route_from_words_v1(w.subspan<24,23>());
    s={w[19],w[20],w[21],std::bit_cast<Signed>(w[22]),static_cast<Status>(w[23]),
       memory_route_from_words_v1(w.subspan<47,23>())};
    return true;
  }
};


using Recorder=OwnerRecorderV1<Input,State>;

struct Session : test::MemoryFixture {
  InMemoryExecutionV1 owner;
  SimulatedCounterV1 empty{::scope,10,2,16};
  Fact sent{},cancel{};
  State state{};
  Recorder* recorder{};
  EventEnvelopeV1 event{};
  Input input{};
  U now{};
  bool pending{};
  InMemoryPartitionExecutorV1 executor{1,7,9,1,4};
  struct Port { Session* session; bool reports; };
  Port commands{this,false},reports{this,true};
  std::array<CompletionPortV1,2> ports;
  InMemoryPartitionEventLoopV1 loop;

  auto create_owner() {
    strategy.lots=10;
    for (auto& order:orders) order.lots=10;
    return InMemoryExecutionV1(scope,10,stream,31,initial,orders,slots,32,
                               strategy,reference,MemoryProtectionV1{20241128});
  }
  explicit Session(Recorder* sink=nullptr)
      :owner(create_owner()),recorder(sink),
       ports{{{sink ? &commands : &reports,poll},{sink ? &reports : &commands,poll}}},
       loop(executor,{this,
          [](void*,const EventEnvelopeV1&) noexcept {return PartitionPrepareStatusV2::Ready;},
          [](void*,const EventEnvelopeV1&) noexcept {assert(false);}},ports) {
    assert(empty.fence_and_close({0,0,1,0,account}));
    assert(owner.start_empty(empty,99)==MemoryRecoveryV1::Ready);
    assert(executor.bind_producer() && loop.bind_owner());
  }
  static CompletionPollStatusV1 poll(void* raw) noexcept {
    auto& port=*static_cast<Port*>(raw);
    auto& s=*port.session;
    if (!s.pending || port.reports!=(s.event.producer_id==90)) return CompletionPollStatusV1::Empty;
    assert(HotPathIoScopeV1::active());
    s.transition();
    s.pending=false;
    return CompletionPollStatusV1::Consumed;
  }
  void transition() noexcept {
    state.request={};
    state.now=now;
    if (input.action==Action::Quote) {
      state.status=owner.try_route(input.quote,now,state.request);
      if (state.status==Status::HandedOff) sent=state.request;
    } else if (input.action==Action::Cancel) {
      state.status=owner.try_cancel(sent.plan.plan_id,event.event_id,state.request);
      if (state.status==Status::CancelRequested) cancel=state.request;
    } else {
      state.status=owner.try_report(::scope,input.report);
      if (input.action==Action::Cancelled && state.status==Status::ReportApplied)
        state.cancelled=input.lots;
    }
    assert(owner.position_lots() && owner.reserved_lots());
    state.position=*owner.position_lots();
    state.reserved=*owner.reserved_lots();
    if (recorder) assert(recorder->record(event,input.source_ns,now,input,state));
  }
  bool apply(EventEnvelopeV1 e,Input i,BusinessClockV1 clock) {
    event=e;
    input=i;
    now=clock.now_ns();
    pending=true;
    return loop.tick().completions==1 && !pending;
  }
  bool duplicate(EventEnvelopeV1 e,Input i,BusinessClockV1 clock) {
    const auto position=state.position;
    const auto reserved=state.reserved;
    return apply(e,i,clock) && state.status==Status::Replay &&
           state.position==position && state.reserved==reserved && state.request==Fact{};
  }
  std::string_view compare(const State& expected) const {
    if (state.now!=expected.now) return "time";
    if (state.status!=expected.status) return "decision";
    if (state.request!=expected.request) return "request";
    if (state.reserved!=expected.reserved) return "reservation";
    if (state.position!=expected.position) return "position";
    if (state.cancelled!=expected.cancelled) return "cancelled";
    return {};
  }
};

void deliver(Session& live,bool cancel_first) {
  auto send=[&](U time,U producer,U sequence,U id,Input input,Status expected,U original=0) {
    input.source_ns=input.action==Action::Quote ? input.quote.exchange_time_ns :
                    original ? original : time;
    if (producer==90) {
      const auto kind=input.action==Action::Fill ? Kind::Fill :
                      input.action==Action::Accepted ? Kind::Accepted : Kind::Cancelled;
      input.report={0,kind,live.sent.plan,live.sent.quote_sequence,sequence,id,
          kind==Kind::Fill ? 600+sequence : 0,
          kind==Kind::Cancelled ? live.cancel.cancel_request_id : 0,input.lots,kind==Kind::Fill ? 99 : 0};
    }
    assert(live.apply({id,1,7,producer,sequence,86,0,1},input,
        {&time,[](const void* t) noexcept {return *static_cast<const U*>(t);}}));
    assert(live.state.status==expected);
  };
  send(105,20,1,1,{Action::Quote,0,live.quote(1)},Status::HandedOff);
  assert(live.sent.lots==10 && live.state.reserved==10);
  send(106,90,2,702,{Action::Accepted},Status::ReportApplied);
  auto b=live.quote(2);
  b.ask_ticks=101;
  send(107,20,2,2,{Action::Quote,0,b},Status::NoSignal);
  auto cancel=[&] {send(108,91,1,91,{Action::Cancel},Status::CancelRequested);};
  if (cancel_first) cancel();
  send(108,90,3,703,{Action::Fill,4},Status::ReportApplied);
  if (!cancel_first) cancel();
  send(109,90,4,704,{Action::Fill,2},Status::ReportApplied);
  send(110,90,5,705,{Action::Cancelled,4},Status::ReportApplied);
  send(111,90,3,703,{Action::Fill,4},Status::Replay,108);
  assert(live.state.position==6 && live.state.cancelled==4 && live.state.reserved==4);
}

void exercise(bool cancel_first) {
  Recorder recorder(stream,8);
  Session live(&recorder);
  char tmp[]="/tmp/gt-owner-XXXXXX";
  assert(::mkdtemp(tmp));
  const auto path=std::filesystem::path(tmp)/"owner.goa";
  constexpr ReplayManifestV1 scenario{stream,1,1,2,3,4,5,0};
  std::atomic<bool> stopped{};
  ArchiveResultV1 result;
  std::thread archive([&] {
    result=archive_owner_v1(path,scenario,recorder,stopped,MemoryCodec{});
  });
  const bool trace=std::getenv("GTRADER_TRACE_HOT_PATH");
  const bool inject=trace && std::getenv("GTRADER_TRACE_HOT_PATH_INJECT_IO");
  test::memory_window(trace,"GTRADER_HOT_BEGIN:record_delivery\n");
  if (inject) {
    const int fd=::open("/dev/null",O_RDONLY);
    assert(fd>=0 && !::close(fd));
  }
  deliver(live,cancel_first);
  test::memory_window(trace,"GTRADER_HOT_END:record_delivery\n");
  stopped.store(true,std::memory_order_release);
  archive.join();
  assert(result.status==ArchiveStatusV1::Sealed && result.seal);
  auto restored=load_owner_archive_v1<Input,State>(path,scenario,*result.seal,MemoryCodec{});
  assert(restored);
  std::filesystem::remove_all(tmp);
  auto& records=*restored;
  assert(records.size()==8 && records[3].expected.position==(cancel_first ? 0 : 4));
  for (unsigned speed:{0,1,8}) {
    OwnerReplayV1<Input,State> replay(stream,recorder.cut(),records);
    Session isolated;
    if (speed==1) test::memory_window(trace,"GTRADER_HOT_BEGIN:replay_delivery\n");
    replay.advance(isolated,1,speed);
    if (!speed) {
      assert(!isolated.sent.lots && replay.warm_to(isolated,4));
      while (replay.step(isolated)) {}
    } else replay.advance(isolated,6,speed);
    if (speed==1) test::memory_window(trace,"GTRADER_HOT_END:replay_delivery\n");
    assert(replay.complete() && isolated.compare(live.state).empty());
  }
  auto invalid=records;
  invalid[1].event.producer_id=777;
  using Replay=OwnerReplayV1<Input,State>;
  assert(Replay(stream,recorder.cut(),invalid).difference().field=="source");
  invalid=records;
  invalid[0].event.producer_sequence=40;
  assert(Replay(stream,recorder.cut(),invalid).difference().field=="source");
  invalid=records;
  invalid.back().expected=records[6].expected;
  Replay stale(stream,recorder.cut(),invalid);
  Session late;
  stale.advance(late,6);
  assert(stale.difference().ordinal==8 && stale.difference().field=="time");
  ++records[3].expected.reserved;
  OwnerReplayV1<Input,State> corrupted(stream,recorder.cut(),records);
  Session isolated;
  corrupted.advance(isolated,5);
  assert(corrupted.difference().ordinal==4 && corrupted.difference().field=="reservation");
}
// Optional offline measurement. Keep both variants on the same input
// ports and include the same assertions. Do not time setup or teardown.
void measure() {
  using Clock=std::chrono::steady_clock;
  char tmp[]="/tmp/gt-compare-XXXXXX";
  assert(::mkdtemp(tmp));
  const auto file=std::filesystem::path(tmp)/"run.goa";
  std::puts("pair,record_first,cancel_first,record,record_bytes,owner_ns,seal_after_owner_ns,attempted,first_loss");
  for (unsigned i=0;i<840;++i) {
    const bool record_first=i%2,cancel_first=(i/2)%2;
    for (bool enabled:{record_first,!record_first}) {
      Recorder recorder(stream,8);
      Session live(&recorder);
      if (!enabled) live.recorder=nullptr;
      ArchiveResultV1 result;
      std::atomic<bool> ready{},stopped{};
      std::thread writer;
      if (enabled) {
        writer=std::thread([&] {
          assert(recorder.bind_archive());
          ready.store(true);
          result=archive_owner_v1(file,{stream,1,1,2,3,4,5,0},recorder,stopped,MemoryCodec{});
        });
        while (!ready.load()) std::this_thread::yield();
      }
      const auto begin=Clock::now();
      deliver(live,cancel_first);
      const auto end=Clock::now();
      if (enabled) {
        stopped.store(true,std::memory_order_release);
        writer.join();
        assert(result.status==ArchiveStatusV1::Sealed && result.seal);
      }
      const auto done=Clock::now();
      const auto cut=recorder.cut();
      assert(cut.attempted==(enabled ? 8U : 0U) && !cut.first_loss);
      if (enabled) assert(std::filesystem::remove(file));
      if (i<40) continue;
      const auto ns=[](auto delta) {
        return static_cast<long long>(std::chrono::duration_cast<std::chrono::nanoseconds>(delta).count());
      };
      std::printf("%u,%d,%d,%d,%zu,%lld,%lld,%llu,%llu\n",i-39,record_first,cancel_first,
          enabled,sizeof(OwnerRecordV1<Input,State>),ns(end-begin),enabled ? ns(done-end) : 0,
          static_cast<unsigned long long>(cut.attempted),static_cast<unsigned long long>(cut.first_loss));
    }
  }
  std::filesystem::remove_all(tmp);
}
}

int main(int argc,char** argv) {
  if (argc==2 && std::string_view(argv[1])=="--measure") {
    measure();
    return 0;
  }
  assert(argc==1);
  exercise(false);
  if (!std::getenv("GTRADER_TRACE_HOT_PATH")) exercise(true);
}
