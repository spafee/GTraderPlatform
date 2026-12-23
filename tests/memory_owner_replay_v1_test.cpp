#ifdef NDEBUG
#undef NDEBUG
#endif
#include "in_memory_execution_fixture.hpp"
#include <gtrader/execution_projection/memory_sidecar_v1.hpp>
#include <gtrader/execution_projection/simulated_counter_v1.hpp>
#include <gtrader/runtime/replay_source_v1.hpp>
#include <bit>
#include <gtrader/runtime/in_memory_partition_event_loop_v1.hpp>

#include <array>
#include <cerrno>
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

// Preserve the original schema-2 words including the combined exit/quote.
// New writer events have their own producer, separate from quote identity.
enum class Action { Quote,Accepted,Fill,Cancel,Cancelled,Rejected,QuoteAfterWriterExit,
                    WriterExit,WriterSyncFailure };
struct Input {
  Action action{};
  U lots{};
  strategy_sim::NormalizedTopOfBookV1 quote{};
  Fact report{};
  U source_ns{};
  bool is_quote() const { return action==Action::Quote || action==Action::QuoteAfterWriterExit; }
  bool is_writer() const { return action==Action::WriterExit || action==Action::WriterSyncFailure; }
  bool matches_source(const EventEnvelopeV1& e,U time) const {
    if (source_ns!=time || e.correlation_id!=86 || e.causation_id) return false;
    if (is_quote())
      return e.producer_id==quote.source.feed && e.producer_sequence==quote.sequence &&
             e.event_id==quote.sequence && quote.exchange_time_ns==time && !lots && report==Fact{};
    if (is_writer())
      return e.producer_id==92 && e.producer_sequence==1 && e.event_id==92 &&
             !lots && quote==strategy_sim::NormalizedTopOfBookV1{} && report==Fact{};
    if (action==Action::Cancel)
      return e.producer_id==91 && e.producer_sequence==1 && e.event_id==91 &&
             !lots && report==Fact{};
    return e.producer_id==scope.producer_id && e.producer_sequence==report.source_sequence &&
           e.event_id==report.event_id && lots==report.lots &&
           ((action==Action::Rejected && report.kind==Kind::Rejected) ||
            (action==Action::Fill && report.kind==Kind::Fill) ||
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
  MemoryOrderProgressV1 order{};
  bool operator==(const State&) const=default;
};

struct MemoryCodec {
  static constexpr U domain=1,schema=2,width=75;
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
    w[70]=s.order.filled;
    w[71]=s.order.cancel_request_id;
    w[72]=s.order.accepted;
    w[73]=s.order.cancelled;
    w[74]=s.order.rejected;
    return w;
  }
  bool decode(std::span<const U> w,Input& i,State& s) const {
    if (w.size()!=width || w[0]>static_cast<U>(Action::WriterSyncFailure) ||
        w[14]>UINT32_MAX || w[23]>static_cast<U>(Status::SidecarStopped) ||
        w[72]>1 || w[73]>1 || w[74]>1) return false;
    using Signed=std::int64_t;
    i.action=static_cast<Action>(w[0]);
    i.lots=w[1];
    i.source_ns=w[2];
    i.quote={{w[3],w[4],w[5],w[6]},w[7],w[8],w[9],w[10],w[11],
             {w[12],w[13],static_cast<std::uint32_t>(w[14])},
             std::bit_cast<Signed>(w[15]),std::bit_cast<Signed>(w[16]),w[17],w[18]};
    i.report=memory_route_from_words_v1(w.subspan<24,23>());
    s={w[19],w[20],w[21],std::bit_cast<Signed>(w[22]),static_cast<Status>(w[23]),
       memory_route_from_words_v1(w.subspan<47,23>()),
       {w[70],w[71],w[72]!=0,w[73]!=0,w[74]!=0}};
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
                               strategy,reference,MemoryProtectionV1{20241128}.as_storage_control());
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
  // Offline scheduling boundary, outside the owner's event loop. Bind the
  // real writer while idle or drain the single outstanding submission.
  void retire_writer(bool fail) {
    assert(!HotPathIoScopeV1::active());
    std::thread storage([&] {
      char tmp[]="/tmp/gt-retire-XXXXXX";
      assert(::mkdtemp(tmp));
      {
        bool injected{};
        JournalCommitIoV1 io;
        if (fail) io={&injected,nullptr,[](void* context,int) noexcept {
          *static_cast<bool*>(context)=true;
          errno=EIO;
          return -1;
        }};
        MemorySidecarV1 writer(std::filesystem::path(tmp)/"orders.msf",::scope,
                               MemorySidecarOpenModeV1::CreateNew,io);
        const auto step=writer.consume_one(owner);
        assert(injected==fail);
        assert(step==(fail ? MemorySidecarStepV1::Failed :
                      sent.lots ? MemorySidecarStepV1::Stored : MemorySidecarStepV1::Empty));
      }
      std::filesystem::remove_all(tmp);
    });
    storage.join();
    assert(owner.sidecar_stopped()!=fail && owner.sidecar_failed()==fail);
  }
  void transition() noexcept {
    state.request={};
    state.now=now;
    if (input.is_writer()) {
      state.status=owner.sidecar_failed() ? Status::SidecarFault : Status::SidecarStopped;
    } else if (input.is_quote()) {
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
    const auto order=owner.order_progress(sent.plan.plan_id);
    assert(order.has_value()==(sent.plan.plan_id!=0));
    state.order=order.value_or(MemoryOrderProgressV1{});
    if (recorder) assert(recorder->record(event,input.source_ns,now,input,state));
  }
  bool apply(EventEnvelopeV1 e,Input i,BusinessClockV1 clock) {
    if (i.is_writer() || i.action==Action::QuoteAfterWriterExit) {
      const bool fail=i.action==Action::WriterSyncFailure;
      if (owner.sidecar_stopped() || owner.sidecar_failed() || (fail && !sent.lots)) return false;
      retire_writer(fail);
    }
    return dispatch(e,i,clock);
  }
  bool dispatch(EventEnvelopeV1 e,Input i,BusinessClockV1 clock) {
    event=e;
    input=i;
    now=clock.now_ns();
    pending=true;
    return loop.tick().completions==1 && !pending;
  }
  bool duplicate(EventEnvelopeV1 e,Input i,BusinessClockV1 clock) {
    if (i.is_writer()) return false;
    // The legacy combined event retired its writer on first delivery.
    // Preserve the recorded input, but dispatch only the quote again.
    if (i.action==Action::QuoteAfterWriterExit && !owner.sidecar_stopped()) return false;
    // A closed writer gates quotes before the quote evaluator can detect
    // redelivery. Report and cancel duplicates still require Replay.
    auto expected=state;
    expected.now=clock.now_ns();
    expected.request={};
    expected.status=Status::Replay;
    if (i.is_quote() && owner.sidecar_stopped()) expected.status=Status::SidecarStopped;
    if (i.is_quote() && owner.sidecar_failed()) expected.status=Status::SidecarFault;
    const auto capacity=owner.remaining_quote_capacity();
    const auto pending_before=owner.pending();
    return dispatch(e,i,clock) && state==expected &&
           owner.remaining_quote_capacity()==capacity && owner.pending()==pending_before;
  }
  std::string_view compare(const State& expected) const {
    if (state.now!=expected.now) return "time";
    if (state.status!=expected.status) return "decision";
    if (state.request!=expected.request) return "request";
    if (state.order.filled!=expected.order.filled) return "order.filled";
    if (state.order.accepted!=expected.order.accepted) return "order.accepted";
    if (state.order.cancel_request_id!=expected.order.cancel_request_id) return "order.cancel_request_id";
    if (state.order.cancelled!=expected.order.cancelled) return "order.cancelled";
    if (state.order.rejected!=expected.order.rejected) return "order.rejected";
    if (state.reserved!=expected.reserved) return "reservation";
    if (state.position!=expected.position) return "position";
    if (state.cancelled!=expected.cancelled) return "cancelled";
    return {};
  }
};

auto delivery_to(Session& live) {
  return [&live](U time,U producer,U sequence,U id,Input input,Status expected,U original=0) {
    input.source_ns=input.is_quote() ? input.quote.exchange_time_ns :
                    original ? original : time;
    if (producer==90) {
      const auto kind=input.action==Action::Fill ? Kind::Fill :
                      input.action==Action::Accepted ? Kind::Accepted :
                      input.action==Action::Rejected ? Kind::Rejected : Kind::Cancelled;
      input.report={0,kind,live.sent.plan,live.sent.quote_sequence,sequence,id,
          kind==Kind::Fill ? 600+sequence : 0,
          kind==Kind::Cancelled ? live.cancel.cancel_request_id : 0,input.lots,kind==Kind::Fill ? 99 : 0};
    }
    assert(live.apply({id,1,7,producer,sequence,86,0,1},input,
        {&time,[](const void* t) noexcept {return *static_cast<const U*>(t);}}));
    assert(live.state.status==expected);
  };
}

void deliver(Session& live,bool cancel_first,bool reject=false) {
  const auto send=delivery_to(live);
  send(105,20,1,1,{Action::Quote,0,live.quote(1)},Status::HandedOff);
  assert(live.sent.lots==10 && live.state.reserved==10);
  if (reject) {
    send(106,90,2,702,{Action::Rejected},Status::ReportApplied);
    send(107,90,2,702,{Action::Rejected},Status::Replay,106);
    assert(live.state.order.rejected && !live.state.order.accepted &&
           !live.state.order.cancelled && !live.state.order.filled);
    assert(live.state.position==0 && live.state.reserved==10);
    return;
  }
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

constexpr ReplayManifestV1 scenario{stream,1,MemoryCodec::schema,2,3,4,5,0};

auto record_archive(Recorder& recorder,auto run) {
  char tmp[]="/tmp/gt-owner-XXXXXX";
  assert(::mkdtemp(tmp));
  const auto path=std::filesystem::path(tmp)/"owner.goa";
  std::atomic<bool> stopped{};
  ArchiveResultV1 result;
  std::thread archive([&] {
    result=archive_owner_v1(path,scenario,recorder,stopped,MemoryCodec{});
  });
  run();
  stopped.store(true,std::memory_order_release);
  archive.join();
  assert(result.status==ArchiveStatusV1::Sealed && result.seal);
  auto legacy=*result.seal;
  legacy.manifest.schema=1;
  assert((!load_owner_archive_v1<Input,State>(path,legacy.manifest,legacy,MemoryCodec{})));
  auto restored=ReplaySourceV1<Input,State>::load(path,*result.seal,MemoryCodec{});
  assert(restored);
  std::filesystem::remove_all(tmp);
  return restored;
}

void exercise(bool cancel_first,bool reject=false) {
  Recorder recorder(stream,8);
  Session live(&recorder);
  const bool trace=std::getenv("GTRADER_TRACE_HOT_PATH");
  auto restored=record_archive(recorder,[&] {
    const bool inject=trace && std::getenv("GTRADER_TRACE_HOT_PATH_INJECT_IO");
    test::memory_window(trace,"GTRADER_HOT_BEGIN:record_delivery\n");
    if (inject) {
      const int fd=::open("/dev/null",O_RDONLY);
      assert(fd>=0 && !::close(fd));
    }
    deliver(live,cancel_first,reject);
    test::memory_window(trace,"GTRADER_HOT_END:record_delivery\n");
  });
  // Only the fault probes below modify a detached copy.
  auto records=restored->records();
  assert(!live.owner.order_progress(0) && !live.owner.order_progress(99999));
  std::thread other([&] { assert(!live.owner.order_progress(live.sent.plan.plan_id)); });
  other.join();
  if (reject) {
    assert(records.size()==3 && !records[0].expected.order.rejected);
    Session isolated;
    OwnerReplayV1<Input,State> check(scenario,*restored);
    check.advance(isolated,2);
    assert(check.complete() && isolated.compare(live.state).empty());
    records[1].expected.order.rejected=false;
    Session changed;
    OwnerReplayV1<Input,State> bad(stream,recorder.cut(),records);
    bad.advance(changed,2);
    assert(bad.difference().ordinal==2 && bad.difference().field=="order.rejected");
    return;
  }
  assert(records.size()==8 && records[1].expected.order.accepted);
  assert(records[3].expected.order.cancel_request_id==(cancel_first ? 91U : 0U));
  assert(records[3].expected.order.filled==(cancel_first ? 0U : 4U));
  assert(!records[5].expected.order.cancelled && records[6].expected.order.cancelled);
  assert(records[6].expected.order.filled==6 && records[7].expected.order==records[6].expected.order);
  assert(records[3].expected.position==(cancel_first ? 0 : 4));
  for (unsigned speed:{0,1,8}) {
    OwnerReplayV1<Input,State> replay(scenario,*restored);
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
  invalid=records;
  invalid[3].expected.order.cancel_request_id=cancel_first ? 0 : 91;
  Replay wrong_order(stream,recorder.cut(),invalid);
  Session changed;
  wrong_order.advance(changed,6);
  assert(wrong_order.difference().ordinal==4 &&
         wrong_order.difference().field=="order.cancel_request_id");
  ++records[3].expected.reserved;
  OwnerReplayV1<Input,State> corrupted(stream,recorder.cut(),records);
  Session isolated;
  corrupted.advance(isolated,5);
  assert(corrupted.difference().ordinal==4 && corrupted.difference().field=="reservation");
}

void replay_writer_exit(U stopped_at) {
  Recorder recorder(stream,4);
  Session live(&recorder);
  auto restored=record_archive(recorder,[&] {
    for (U seq=1;seq<=stopped_at;++seq) {
      const auto quote=live.quote(seq);
      const U time=104+seq;
      const bool stop=seq==stopped_at;
      const Input input{stop ? Action::QuoteAfterWriterExit : Action::Quote,0,quote,{},
                        quote.exchange_time_ns};
      assert(live.apply({seq,1,7,20,seq,86,0,1},input,
          {&time,[](const void* t) noexcept {return *static_cast<const U*>(t);}}));
      assert(live.state.status==(stop ? Status::SidecarStopped : Status::HandedOff));
      if (stop) {
        // Same legacy event and source time, delivered on a later owner turn.
        assert(live.duplicate({seq,1,7,20,seq,86,0,1},input,
            {nullptr,[](const void*) noexcept -> U {return 107;}}));
        assert(live.state.status==Status::SidecarStopped);
      }
    }
    if (stopped_at==2) {
      // A prior handoff is redelivered after the writer has gone away.
      delivery_to(live)(107,20,1,1,{Action::Quote,0,live.quote(1)},Status::SidecarStopped);
    }
  });
  assert(live.state.request==Fact{} && !live.state.position &&
         live.state.reserved==(stopped_at==1 ? 0U : 10U));
  assert(live.owner.remaining_quote_capacity()==live.strategy.max_sequence-(stopped_at-1));
  assert(live.owner.order_progress(86).has_value()==(stopped_at==2));
  assert(restored->records().size()==stopped_at+1+(stopped_at==2));
  Session isolated;
  OwnerReplayV1<Input,State> replay(scenario,*restored);
  replay.advance(isolated,2);
  assert(replay.complete() && isolated.compare(live.state).empty() && isolated.owner.sidecar_stopped());
  assert(isolated.owner.remaining_quote_capacity()==live.owner.remaining_quote_capacity());
  assert(isolated.owner.order_progress(86)==live.owner.order_progress(86));
  // Keep the recorded observation but omit the external input in a detached
  // fault probe. The owner must recompute a different decision at this turn.
  auto rows=restored->records();
  rows[stopped_at-1].input.action=rows[stopped_at].input.action=Action::Quote;
  Session changed;
  OwnerReplayV1<Input,State> missing(stream,recorder.cut(),rows);
  missing.advance(changed,1);
  assert(!changed.owner.sidecar_stopped() && missing.difference().ordinal==stopped_at &&
         missing.difference().field=="decision");
}

// Exercise both kinds of writer termination with a previously admitted
// quote and one first seen after termination. In-flight protection survives.
void replay_writer_redelivery(bool fail) {
  Recorder recorder(stream,11);
  Session live(&recorder);
  const auto blocked=fail ? Status::SidecarFault : Status::SidecarStopped;
  const auto change=fail ? Action::WriterSyncFailure : Action::WriterExit;
  auto restored=record_archive(recorder,[&] {
    const auto send=delivery_to(live);
    send(105,20,1,1,{Action::Quote,0,live.quote(1)},Status::HandedOff);
    send(106,92,1,92,{change},blocked);
    send(106,20,1,1,{Action::Quote,0,live.quote(1)},blocked);
    send(106,20,2,2,{Action::Quote,0,live.quote(2)},blocked);
    send(107,91,1,91,{Action::Cancel},Status::CancelRequested);
    send(107,91,1,91,{Action::Cancel},Status::Replay);
    send(108,90,2,702,{Action::Cancelled,10},Status::ReportApplied);
    send(109,90,3,703,{Action::Fill,1},Status::ReportApplied);
    send(110,90,2,702,{Action::Cancelled,10},Status::Replay,108);
    send(111,90,3,703,{Action::Fill,1},Status::Replay,109);
    send(112,20,2,2,{Action::Quote,0,live.quote(2)},blocked);
  });
  assert(live.state.position==1 && live.state.reserved==9 && live.state.request==Fact{} &&
         live.state.order.cancelled && live.state.order.filled==1 && !live.owner.order_progress(87));
  assert(restored->records().size()==11);
  Session isolated;
  using Replay=OwnerReplayV1<Input,State>;
  Replay replay(scenario,*restored);
  replay.advance(isolated,7);
  assert(replay.complete() && isolated.compare(live.state).empty());
  assert(isolated.owner.sidecar_failed()==fail && isolated.owner.sidecar_stopped()!=fail);
  assert(isolated.owner.remaining_quote_capacity()==live.strategy.max_sequence-1 &&
         isolated.owner.protected_slots()==9 && isolated.owner.delivered()==(fail ? 0U : 1U) &&
         isolated.owner.pending()==(fail ? 4U : 3U) && !isolated.owner.order_progress(87));
  auto rows=restored->records();
  ++rows.back().input.quote.ask_ticks;
  Replay conflict(stream,recorder.cut(),rows);
  assert(conflict.difference().ordinal==11 && conflict.difference().field=="identity");
  rows=restored->records();
  rows[1].event.producer_id=20;
  assert(Replay(stream,recorder.cut(),rows).difference().field=="source");
  rows=restored->records();
  rows[2].expected.status=Status::Replay;
  Session changed;
  Replay wrong(stream,recorder.cut(),rows);
  wrong.advance(changed,7);
  assert(wrong.difference().ordinal==3 && wrong.difference().field=="decision");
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
          result=archive_owner_v1(file,{stream,1,MemoryCodec::schema,2,3,4,5,0},recorder,stopped,MemoryCodec{});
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
  if (!std::getenv("GTRADER_TRACE_HOT_PATH")) {
    exercise(true);
    exercise(false,true);
    replay_writer_exit(1);
    replay_writer_exit(2);
    replay_writer_redelivery(false);
    replay_writer_redelivery(true);
  }
}
