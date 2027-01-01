#ifdef NDEBUG
#undef NDEBUG
#endif
#include <gtrader/positions/position_delta_projection.hpp>
#include <gtrader/runtime/in_memory_partition_event_loop_v1.hpp>
#include <gtrader/runtime/replay_source_v1.hpp>
#include <bit>

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <semaphore>
#include <unistd.h>
#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <string_view>
#include <thread>
#include <vector>

namespace {
using namespace gtrader;
using namespace runtime;
using U=std::uint64_t;
using Side=contracts::Side;
using Journal=execution::ExecutionIngressJournal;
constexpr ReplayScopeV1 scope{1,7,42,1};

struct Fill {
  U execution_id{},lots{},source_ns{};
  Side side{};
  bool matches_source(const EventEnvelopeV1& event,U timestamp) const noexcept {
    return source_ns==timestamp && (event.producer_id==90 || event.producer_id==91);
  }
  bool operator==(const Fill&) const=default;
};
struct Observation {
  U time{},facts{};
  std::int64_t delta{};
  bool repeated{};
  bool operator==(const Observation&) const=default;
};

// Signed lots are encoded as an explicit 64-bit word, never a native struct.
struct PositionCodec {
  static constexpr U domain=7,schema=1,width=8;
  std::array<U,width> encode(Fill f,Observation o) const {
    return {f.execution_id,f.lots,f.source_ns,f.side==Side::Buy ? 1U : 2U,
            o.time,o.facts,std::bit_cast<U>(o.delta),o.repeated};
  }
  bool decode(std::span<const U> w,Fill& f,Observation& o) const {
    if (w.size()!=width || !w[0] || !w[1] || (w[3]!=1 && w[3]!=2) || w[7]>1) return false;
    f={w[0],w[1],w[2],w[3]==1 ? Side::Buy : Side::Sell};
    o={w[4],w[5],std::bit_cast<std::int64_t>(w[6]),w[7]!=0};
    return true;
  }
};
using Recorder=OwnerRecorderV1<Fill,Observation>;
using Replay=OwnerReplayV1<Fill,Observation>;

struct Scratch {
  char directory[64]{"/tmp/gt337-position-XXXXXX"};
  Scratch() { assert(::mkdtemp(directory)); }
  ~Scratch() { std::filesystem::remove_all(directory); }
};

// Each run owns two fresh offline journals. The cold stage recomputes
// signed deltas from business-applied facts. Only the completion and its
// original input cross into the in-memory owner callback.
class PositionConsumer {
  Scratch scratch_;
  const std::filesystem::path dir_{scratch_.directory};
  Journal left_{dir_/"left.gtw",{1,90,7,42}},right_{dir_/"right.gtw",{1,91,7,42}};
  Recorder* recorder_;
  struct Completion {
    EventEnvelopeV1 event;
    Fill input;
    Observation result;
  };
  Completion pending_{};
  bool ready_{};
  InMemoryPartitionExecutorV1 executor_{1,7,9,1,4};
  static CompletionPollStatusV1 poll(void* raw) noexcept {
    auto& self=*static_cast<PositionConsumer*>(raw);
    assert(HotPathIoScopeV1::active());
    if (!self.ready_) return CompletionPollStatusV1::Empty;
    const auto& r=self.pending_;
    self.current=r.result;
    if (self.recorder_)
      assert(self.recorder_->record(r.event,r.input.source_ns,r.result.time,r.input,r.result));
    self.ready_=false;
    return CompletionPollStatusV1::Consumed;
  }
  std::array<CompletionPortV1,1> ports_{{{this,poll}}};
  InMemoryPartitionEventLoopV1 loop_{executor_,{this,
      [](void*,const EventEnvelopeV1&) noexcept {return PartitionPrepareStatusV2::Ready;},
      [](void*,const EventEnvelopeV1&) noexcept {assert(false);}},ports_};

  bool project(EventEnvelopeV1 event,Fill fill,BusinessClockV1 clock,bool repeated) {
    assert(!HotPathIoScopeV1::active());
    if (event.producer_id!=90 && event.producer_id!=91) return false;
    auto& journal=event.producer_id==90 ? left_ : right_;
    const U order=fill.side==Side::Buy ? 101 : 102;
    const execution::TradeReportV1 report{event,fill.execution_id,order,1,10,4001,7,99,
                                          fill.side,fill.lots,100};
    const auto result=journal.append(report);
    if (result.ack!=execution::AckLevel::BusinessApplied ||
        (result.status==execution::IngressAppendStatus::Replay)!=repeated) return false;
    const auto projection=positions::PositionDeltaProjectionV1::rebuild({left_,right_});
    if (!projection) return false;
    const auto delta=projection->delta_lots(1,10,99);
    if (!delta) return false;
    const auto now=clock.now_ns();
    pending_={event,fill,{now,projection->source_fact_count(),*delta,repeated}};
    ready_=true;
    return loop_.tick().completions==1 && !ready_;
  }
public:
  Observation current{};
  explicit PositionConsumer(Recorder* recorder=nullptr):recorder_(recorder) {
    assert(left_.healthy() && right_.healthy());
    assert(executor_.bind_producer() && loop_.bind_owner());
  }
  bool apply(EventEnvelopeV1 event,Fill fill,BusinessClockV1 clock) {
    return project(event,fill,clock,false);
  }
  bool duplicate(EventEnvelopeV1 event,Fill fill,BusinessClockV1 clock) {
    return project(event,fill,clock,true);
  }
  std::string_view compare(Observation expected) const {
    if (current.time!=expected.time) return "time";
    if (current.facts!=expected.facts) return "facts";
    if (current.delta!=expected.delta) return "delta";
    if (current.repeated!=expected.repeated) return "repeated";
    return {};
  }
};

// Keep the recorder live across two blocked syncs. The first flush observes
// an empty queue; the next poll sees the entire projection backlog at once.
void coalesced_positions(U backlog,bool fail_second) {
  using namespace std::chrono_literals;
  using Worker=AsyncArchiveWorkerV1;
  constexpr ReplayManifestV1 scenario{scope,PositionCodec::domain,PositionCodec::schema,2,3,4,5,0};
  const U count=backlog+2;
  Recorder recorder(scope,count);
  PositionConsumer live(&recorder);
  Scratch temporary;
  const auto file=std::filesystem::path{temporary.directory}/"coalesced.goa";
  Worker worker;
  struct Gate {
    std::binary_semaphore entered{0},resume{0};
    bool fail{};
    unsigned calls{};
    static int sync(void* raw,int fd) noexcept {
      auto& gate=*static_cast<Gate*>(raw);
      assert(!HotPathIoScopeV1::active());
      if (++gate.calls<=2) {
        gate.entered.release();
        assert(gate.resume.try_acquire_for(30s));
      }
      if (gate.calls==2 && gate.fail) { errno=EIO;return -1; }
      return ::fsync(fd);
    }
  } gate;
  gate.fail=fail_second;
  ArchiveResultV1 result;
  ArchiveDiagnosticV1 report;
  std::atomic<bool> stopped{};
  U now=100;
  const BusinessClockV1 clock{&now,[](const void* p) noexcept {return *static_cast<const U*>(p);}};
  const EventEnvelopeV1 first{1,1,7,90,1,80,81,1};
  const Fill buy{500,1,90,Side::Buy};
  assert(live.apply(first,buy,clock));
  worker.start([&](Worker& progress) {
    result=archive_owner_v1(file,scenario,recorder,stopped,PositionCodec{},
        {&gate,nullptr,Gate::sync},report,&progress,ArchiveBatchV1::Burst,ArchiveIdleV1::Coalesce);
    return result.status==ArchiveStatusV1::Sealed;
  });
  assert(gate.entered.try_acquire_for(30s));
  std::int64_t expected=1;
  for (U i=1;i<=backlog;++i) {
    ++now;
    const bool sell=i%2;
    const EventEnvelopeV1 event{i+1,1,7,90+i%2,1+i/2,80,81,1};
    const Fill fill{500+i,sell ? 2U : 1U,90+i,sell ? Side::Sell : Side::Buy};
    assert(live.apply(event,fill,clock));
    expected+=sell ? -2 : 1;
    assert(live.current.facts==i+1 && live.current.delta==expected);
  }
  assert(recorder.pending()==backlog && !worker.progress().confirmed);
  gate.resume.release();
  assert(gate.entered.try_acquire_for(30s));
  assert(worker.progress().confirmed==1 && !recorder.pending());
  ++now;
  assert(live.duplicate(first,buy,clock));
  assert(live.current.facts==count-1 && live.current.repeated && live.current.delta==expected);
  stopped.store(true,std::memory_order_release);
  worker.request_stop();
  gate.resume.release();
  worker.join();
  const auto progress=worker.progress();
  assert(!report.first && !report.missing && report.confirmed_through==progress.confirmed);
  if (fail_second) {
    assert(gate.calls==2 && progress.state==Worker::State::Failed);
    assert(result.status==ArchiveStatusV1::Unknown && !result.seal);
    assert(progress.confirmed==1 && !progress.verified && recorder.pending()==1);
    assert(report.uncertain && report.uncertain->first==2 && report.uncertain->last==count-1);
    return;
  }
  assert(gate.calls==3 && progress.state==Worker::State::Drained);
  assert(!report.uncertain && progress.confirmed==count && progress.verified==count);
  assert(!recorder.pending() && result.seal && result.seal->cut.attempted==count);
  const auto restored=ReplaySourceV1<Fill,Observation>::load(file,*result.seal,PositionCodec{});
  assert(restored && restored->records().size()==count);
  PositionConsumer isolated;
  Replay player(scenario,*restored);
  for (U i=0;i<count;++i) assert(player.step(isolated));
  assert(player.complete() && isolated.compare(live.current).empty());
}

void exercise(bool sell_first) {
  Recorder recorder(scope,3);
  PositionConsumer live(&recorder);
  Scratch temporary;
  const auto file=std::filesystem::path{temporary.directory}/"position.goa";
  constexpr ReplayManifestV1 scenario{scope,7,1,2,3,4,5,0};
  ArchiveResultV1 result;
  std::atomic<bool> stopped{};
  std::thread writer([&] {
    result=archive_owner_v1(file,scenario,recorder,stopped,PositionCodec{});
  });
  const EventEnvelopeV1 buy{1,1,7,90,1,80,81,1},sell{1,1,7,91,1,80,81,1};
  const Fill bought{500,4,90,Side::Buy},sold{501,2,89,Side::Sell};
  U now=100;
  const BusinessClockV1 clock{&now,[](const void* p) noexcept {return *static_cast<const U*>(p);}};
  assert(live.apply(sell_first ? sell : buy,sell_first ? sold : bought,clock));
  assert(live.current.delta==(sell_first ? -2 : 4) && live.current.facts==1);
  assert(live.apply(sell_first ? buy : sell,sell_first ? bought : sold,clock));
  assert(live.current.delta==2 && live.current.facts==2);
  now=120;
  assert(live.duplicate(buy,bought,clock));
  assert(live.current.delta==2 && live.current.facts==2 && live.current.repeated);

  stopped.store(true,std::memory_order_release);
  writer.join();
  assert(result.status==ArchiveStatusV1::Sealed && result.seal);
  const auto restored=ReplaySourceV1<Fill,Observation>::load(file,*result.seal,PositionCodec{});
  assert(restored);
  const auto& rows=restored->records();
  const auto cut=result.seal->cut;
  assert(rows.size()==3 && cut.attempted==3 && !cut.first_loss);
  for (unsigned speed:{0,1,4}) {
    PositionConsumer isolated;
    Replay player(scenario,*restored);
    player.advance(isolated,0,speed);
    if (speed==0) {
      assert(!isolated.current.facts && player.step(isolated));
      assert(isolated.current.delta==(sell_first ? -2 : 4));
      assert(player.step(isolated));
    } else player.advance(isolated,20/speed-1,speed);
    assert(isolated.current.time==100 && !isolated.current.repeated);
    if (speed==0) assert(player.step(isolated));
    else player.advance(isolated,20/speed,speed);
    assert(player.complete() && isolated.compare(live.current).empty());
  }

  auto mismatch=[&](const auto& modified,U ordinal,std::string_view field) {
    PositionConsumer isolated;
    Replay player(scope,cut,modified);
    player.advance(isolated,20);
    assert(!player.complete() && !player.step(isolated));
    assert(player.difference().ordinal==ordinal && player.difference().field==field);
  };
  auto bad=rows;
  std::swap(bad[0].input,bad[1].input);
  std::swap(bad[0].event,bad[1].event);
  std::swap(bad[0].source_ns,bad[1].source_ns);
  mismatch(bad,1,"delta");
  bad=rows;
  bad[2].expected.time=100;
  mismatch(bad,3,"time");
  bad=rows;
  bad[2].expected.repeated=false;
  mismatch(bad,3,"repeated");
  bad=rows;
  bad[2].input.lots++;
  mismatch(bad,3,"identity");
  // A distinct producer cannot claim the same venue execution twice.
  bad=rows;
  bad[1].input.execution_id=bad[0].input.execution_id;
  bad.pop_back();
  const ReplayCutV1 shorter{scope,2,0};
  PositionConsumer isolated;
  Replay conflict(scope,shorter,bad);
  assert(conflict.step(isolated) && !conflict.step(isolated));
  assert(conflict.difference().ordinal==2 && conflict.difference().field=="transition");
  assert(isolated.current.facts==1);
}
} // namespace

int main() {
  exercise(false);
  exercise(true);
  for (U backlog:{63,64}) {
    coalesced_positions(backlog,false);
    coalesced_positions(backlog,true);
  }
}
