#include <gtrader/ems/gro2_sealed_store_v1.hpp>
#include <gtrader/execution/durable_correction_journal_v2.hpp>
#include <gtrader/settlement/durable_settlement_inbox_v1.hpp>
#include <gtrader/execution/trade_report_message_v1.hpp>
#include <gtrader/execution_projection/grc2_route_outbox_v1.hpp>
#include <gtrader/execution_projection/grc2_trade_stream_ingress_v1.hpp>
#include <gtrader/execution_projection/grc2_commit_gate_v1.hpp>
#include <gtrader/execution_projection/owner_causal_execution_loop_v1.hpp>
#include <gtrader/execution_projection/in_memory_execution_v1.hpp>
#include <gtrader/execution_projection/causal_recovery_v1.hpp>
#include <gtrader/execution_projection/durable_cancel_verifier_factory_v1.hpp>
#include <gtrader/risk/external_correction_reconciler_v1.hpp>
#include <gtrader/risk/external_fill_reconciler_v1.hpp>
#include <gtrader/ems/durable_grc1_route_outbox_v1.hpp>
#include <gtrader/ems/gro2_process_store_v1.hpp>
#include <gtrader/gateway_sim/async_simulated_gateway_v1.hpp>
#include <gtrader/gateway_sim/simulated_gateway_v1.hpp>
#include <gtrader/market_reference/durable_market_reference_v1.hpp>
#include <gtrader/strategy_sim/detail/quote_signal_sha256_v1.hpp>
#include <gtrader/strategy_sim/durable_quote_decision_v1.hpp>
#include <gtrader/strategy_sim/durable_plugin_decision_v1.hpp>
#include <gtrader/strategy_sim/durable_common_plugin_decision_v1.hpp>
#include <gtrader/strategy_sim/durable_rollout_approval_v1.hpp>
#include <gtrader/strategy_sim/quote_message_v1.hpp>
#include <gtrader/strategy_sim/strategy_quote_event_loop_v1.hpp>
#include <gtrader/trading_sim/commit_gate_v1.hpp>
#include <gtrader/trading_sim/grc2_source_witness_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>
#include <gtrader/runtime/in_memory_partition_scheduler_v1.hpp>
#include <gtrader/runtime/in_process_message_bus_v1.hpp>
#include <gtrader/runtime/plugin_digest_v1.hpp>
#include <gtrader/runtime/retirement_publication_fence.hpp>
#include <gtrader/runtime/source_bound_unix_receiver_v1.hpp>
#include <gtrader/runtime/trading_application_host_group_v1.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include "durable_risk_trace_window.hpp"
#include "in_memory_execution_fixture.hpp"
#include <semaphore>
#include "trading_host_group_load.hpp"

#include <array>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <fcntl.h>
#include <functional>
#include <memory>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <string_view>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <sys/resource.h>
#if defined(__APPLE__)
#include <sys/random.h>
#endif
#include <sys/wait.h>
#include <thread>
#include <type_traits>
#include <unistd.h>
#include <vector>

namespace gtrader::ems {
// The fixture owns the reopened WAL exclusively. Bracket the entire index
// audit with complete byte checks, outside the measured workload.
struct Gro2SoakRecoveryAuditV1 {
  // Excludes map links, keys, allocator overhead and the separate token index.
  static constexpr auto plan_value_bytes=sizeof(Gro2WalV1::Entry);
  static bool matches(const Gro2WalV1& wal,std::size_t first_seed,
                      std::size_t history,std::size_t appended) {
    if (!wal.healthy() || wal.entries_.size()!=history+appended) return false;
    constexpr auto frame_bytes=Gro2FrameV1{}.size();
    for (std::size_t i=0;i<history+appended;++i) {
      const auto id=i<history ? first_seed+i : 86+(i-history);
      const auto found=wal.entries_.find(id);
      if (found==wal.entries_.end()) return false;
      const auto& entry=found->second;
      // Cold replay inserts only canonical Ready keys and verifies the
      // corresponding Unknown version. Check the expected seed/live version.
      if (entry.ready_version!=(i<history ? 1 : 3) ||
          entry.ready_offset!=2*i*frame_bytes ||
          entry.unknown_offset!=(2*i+1)*frame_bytes) return false;
    }
    return wal.healthy();
  }
};
} // namespace gtrader::ems

using namespace gtrader;
static_assert(std::is_trivially_copyable_v<
    execution_projection::Grc2RoutePermitV1>);
template<class Proof>
concept CanSubmitProof=requires(execution_projection::AsyncPartitionStorageOwnerV1& storage,
    const execution_projection::Grc2RoutePermitV1& permit,Proof&& proof) {
  storage.try_submit_route_ready(1,permit,0,31,std::forward<Proof>(proof));
};
static_assert(CanSubmitProof<const strategy_sim::TrustedDurableCandidateReceiptV1&>);
static_assert(!CanSubmitProof<strategy_sim::TrustedDurableCandidateReceiptV1>);
template<class Promoted,class Raw>
concept CanSubmitPromotedProof=requires(
    execution_projection::AsyncPartitionStorageOwnerV1& storage,
    const execution_projection::Grc2RoutePermitV1& permit,
    Promoted&& promoted,Raw&& raw) {
  storage.try_submit_promoted_route_ready(1,permit,0,31,
      std::forward<Promoted>(promoted),std::forward<Raw>(raw));
};
static_assert(CanSubmitPromotedProof<
    const strategy_sim::TrustedPromotedDecisionReceiptV1&,
    const strategy_sim::TrustedDurableQuoteRecordReceiptV1&>);
static_assert(!CanSubmitPromotedProof<
    strategy_sim::TrustedPromotedDecisionReceiptV1,
    strategy_sim::TrustedDurableQuoteRecordReceiptV1>);
template<class Common,class Raw>
concept CanSubmitCommonProof=requires(
    execution_projection::AsyncPartitionStorageOwnerV1& storage,
    const execution_projection::Grc2RoutePermitV1& permit,
    Common&& common,Raw&& raw) {
  storage.try_submit_common_plugin_route_ready(1,permit,0,31,
      std::forward<Common>(common),std::forward<Raw>(raw));
};
static_assert(CanSubmitCommonProof<
    const strategy_sim::TrustedCommonPluginDecisionReceiptV1&,
    const strategy_sim::TrustedDurableQuoteRecordReceiptV1&>);
static_assert(!CanSubmitCommonProof<
    strategy_sim::TrustedCommonPluginDecisionReceiptV1,
    strategy_sim::TrustedDurableQuoteRecordReceiptV1>);
static_assert(!CanSubmitCommonProof<
    const strategy_sim::TrustedPromotedDecisionReceiptV1&,
    const strategy_sim::TrustedDurableQuoteRecordReceiptV1&>);
namespace gtrader::test {
extern thread_local bool count_owner_allocations;
extern thread_local std::size_t owner_allocations;
}

namespace {
using test::count_owner_allocations;
using test::owner_allocations;

template<class T,class Poll>
std::optional<T> wait_for(Poll&& poll,bool yield=true) {
  const auto deadline=std::chrono::steady_clock::now()+
      std::chrono::seconds(5);
  std::optional<T> value;
  while (!(value=poll()) && std::chrono::steady_clock::now()<deadline)
    if (yield) std::this_thread::yield();
  return value;
}

void kill_at_child_witness(pid_t child,int reader,std::uint8_t expected) {
  struct pollfd ready{reader,POLLIN,0};
  using Clock=std::chrono::steady_clock;
  const auto deadline=Clock::now()+std::chrono::seconds(10);
  bool readable=false;
  for (;;) {
    const auto remaining=std::chrono::ceil<std::chrono::milliseconds>(deadline-Clock::now());
    if (remaining.count()<=0) break;
    const auto observed=::poll(&ready,1,static_cast<int>(remaining.count()));
    if (observed<0 && errno==EINTR) continue;
    readable=observed==1 && (ready.revents&POLLIN);
    break;
  }
  ssize_t bytes{};
  std::uint8_t witness{};
  if (readable) {
    do { bytes=::read(reader,&witness,1); } while (bytes<0 && errno==EINTR);
  }
  const auto closed=::close(reader);
  const auto killed=::kill(child,SIGKILL);
  int status{};
  pid_t reaped{};
  do { reaped=::waitpid(child,&status,0); } while (reaped<0 && errno==EINTR);
  assert(bytes==1 && witness==expected && "child did not reach the selected crash boundary");
  assert(closed==0 && killed==0 && reaped==child &&
         WIFSIGNALED(status) && WTERMSIG(status)==SIGKILL);
}

std::uint32_t frame_crc(const std::uint8_t* data,std::size_t size) {
  std::uint32_t result=0xffffffffU;
  for (std::size_t i=0;i<size;++i) {
    result^=data[i];
    for (int bit=0;bit<8;++bit)
      result=(result>>1U)^((result&1U)?0xedb88320U:0U);
  }
  return ~result;
}
template<class Check>
void with_in_place_change(const std::filesystem::path& path,
                          std::size_t offset,bool valid_frame,
                          Check&& check) {
  const int fd=::open(path.c_str(),O_RDWR|O_CLOEXEC);
  assert(fd>=0);
  const auto size=std::filesystem::file_size(path);
  assert(size>offset && size<=4096);
  std::vector<std::uint8_t> original(size),changed(size);
  assert(::pread(fd,original.data(),size,0)==static_cast<ssize_t>(size));
  changed=original;
  changed[offset]^=1;
  if (valid_frame) {
    assert(size>=8);
    const auto checksum=frame_crc(changed.data(),size-8);
    for (std::size_t i=0;i<4;++i)
      changed[size-8+i]=static_cast<std::uint8_t>(
          checksum>>(8*(3-i)));
  }
  assert(::pwrite(fd,changed.data(),size,0)==static_cast<ssize_t>(size));
  assert(::fsync(fd)==0);
  check();
  assert(::pwrite(fd,original.data(),size,0)==static_cast<ssize_t>(size));
  assert(::fsync(fd)==0);
  assert(::close(fd)==0);
}
enum class TraceWindowKind : std::size_t {
  ClassifiedProjection,Grc2Submit,Grc2Completion,
  RouteReady,RouteClaim,RouteBackpressure,ScheduledCausalTick,
  HostGroupExecution,HostGroupStrategy,MemoryExecution
};
constexpr std::array<std::string_view,10> trace_begins{
    "GTRADER_HOT_BEGIN:classified_projection\n",
    "GTRADER_HOT_BEGIN:grc2_submit\n",
    "GTRADER_HOT_BEGIN:grc2_completion\n",
    "GTRADER_HOT_BEGIN:route_ready\n",
    "GTRADER_HOT_BEGIN:route_claim\n",
    "GTRADER_HOT_BEGIN:route_backpressure\n",
    "GTRADER_HOT_BEGIN:scheduled_causal_tick\n",
    "GTRADER_HOT_BEGIN:host_group_execution\n",
    "GTRADER_HOT_BEGIN:host_group_strategy\n",
    "GTRADER_HOT_BEGIN:memory_execution\n"};
constexpr std::array<std::string_view,10> trace_ends{
    "GTRADER_HOT_END:classified_projection\n",
    "GTRADER_HOT_END:grc2_submit\n",
    "GTRADER_HOT_END:grc2_completion\n",
    "GTRADER_HOT_END:route_ready\n",
    "GTRADER_HOT_END:route_claim\n",
    "GTRADER_HOT_END:route_backpressure\n",
    "GTRADER_HOT_END:scheduled_causal_tick\n",
    "GTRADER_HOT_END:host_group_execution\n",
    "GTRADER_HOT_END:host_group_strategy\n",
    "GTRADER_HOT_END:memory_execution\n"};
class TraceHotWindow {
  bool enabled_{std::getenv("GTRADER_TRACE_HOT_PATH")!=nullptr};
  std::size_t index_{};
public:
  explicit TraceHotWindow(TraceWindowKind kind)
      :index_(static_cast<std::size_t>(kind)) {
    if (!enabled_) return;
    assert(index_<trace_begins.size());
    const auto marker=trace_begins[index_];
    assert(::write(STDERR_FILENO,marker.data(),marker.size())==
           static_cast<ssize_t>(marker.size()));
    static bool injected{};
    if (!injected && std::getenv("GTRADER_TRACE_HOT_PATH_INJECT_IO")) {
      injected=true;
      const int fd=::open("/dev/null",O_RDONLY|O_CLOEXEC);
      assert(fd>=0 && ::close(fd)==0);
    }
  }
  ~TraceHotWindow() {
    if (!enabled_) return;
    const auto marker=trace_ends[index_];
    assert(::write(STDERR_FILENO,marker.data(),marker.size())==
           static_cast<ssize_t>(marker.size()));
  }
};
void trade_report_wire_bytes() {
  const execution::TradeReportV1 original{
      {10,20,30,40,50,60,70},2,3,4,5,6,7,8,contracts::Side::Sell,9,-17};
  std::array<std::uint8_t,execution::kTradeReportMessagePayloadSizeV1> bytes{};
  constexpr std::array<std::uint8_t,execution::kTradeReportMessagePayloadSizeV1> golden{
      0,0,0,0,0,0,0,1,
      0,0,0,0,0,0,0,2,
      0,0,0,0,0,0,0,3,
      0,0,0,0,0,0,0,4,
      0,0,0,0,0,0,0,5,
      0,0,0,0,0,0,0,6,
      0,0,0,0,0,0,0,7,
      0,0,0,0,0,0,0,8,
      2,
      0,0,0,0,0,0,0,9,
      0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xef};
  const auto encoded=execution::encode_trade_report_message_v1(original,1,bytes);
  assert(encoded && bytes==golden);
  const auto decoded=execution::decode_trade_report_message_v1(
      {original.envelope,execution::kTradeReportMessageKindV1,golden});
  assert(decoded && decoded->source_epoch==1 &&
         decoded->report.venue_session_id==6 && decoded->report.price_ticks==-17 &&
         decoded->report.side==contracts::Side::Sell && decoded->report.quantity_lots==9 &&
         decoded->report.envelope.causation_id==70);
  auto invalid=*encoded;
  ++invalid.kind;
  assert(!execution::decode_trade_report_message_v1(invalid));
  invalid=*encoded;
  invalid.payload=invalid.payload.first(bytes.size()-1);
  assert(!execution::decode_trade_report_message_v1(invalid));
  assert(!execution::encode_trade_report_message_v1(original,0,bytes) && bytes==golden);
  bytes[7]=0;
  assert(!execution::decode_trade_report_message_v1(*encoded));
}

enum class WorkerFlow {
  Manual,OwnerSuccess,OwnerRecovery,OwnerLive,OwnerLiveRecovery,OwnerLiveRecoveryReplaced,
  OwnerHosted,OwnerHostedEarlyProducer,OwnerHostedBackpressure,OwnerHostedExecutionFault,
  OwnerHostedExecutionFaultWithoutReport,OwnerGroupLoad,OwnerGroupLoadPaused,
  OwnerGroupProcessCrash,OwnerGroupProcessCrashLoad,OwnerGroupRotationCrash,OwnerGroup,OwnerGroupRestart,
  OwnerBatched,OwnerProcessFaultBeforeGateway,OwnerQuorumFaultBeforeIngressCompletion,
  OwnerGroupExecutionRecovery,OwnerGroupDurableRouteBackpressure,
  OwnerGroupDualExecution,OwnerGroupDualExecutionFaultRecovery,OwnerGroupDualRecoveredFill,
  OwnerWrongLiveScope,OwnerWrongCandidate,OwnerWrongBinding,OwnerRevokedHandoff
};
constexpr std::size_t kPersistentWorkerPairCount=12;
std::size_t g_persistent_worker_pairs=kPersistentWorkerPairCount;
bool g_compare_memory{};
std::size_t g_soak_active_segment_frames=1;
std::size_t g_soak_history_pairs=1;
std::size_t g_soak_archive_frames=1;
bool g_checked_monitor{},g_timer_monitor{},g_revoke_offer{};
enum class QueuedEvent { None, Source, Replica, Seal, Mirror };
QueuedEvent g_queued_event{};
bool g_seal_timeout{},g_track_soak{},g_monitor_seal{},g_monitor_lease{},g_monitor_stall{},g_monitor_completion{},g_monitor_soak{},g_external_monitor{},g_monitor_loss{},g_monitor_event{},g_monitor_recovery{};
bool g_local_storage_fault{};
bool g_local_owner_crash{};
bool g_defer_refresh{},g_storage_trace{};
std::atomic<unsigned> g_last_storage_kind{},g_last_storage_stage{};
bool g_tip_soak{},g_storage_phases{},g_parallel_history{};
bool g_protected_fault{},g_sealed_fault{},g_protected_soak{};
bool g_packed_history{},g_varied_history{},g_soak_witness{},g_soak_process{};
std::optional<ems::Gro2QuorumConfigV1> g_soak_quorum;
std::uint64_t g_soak_rate_pps{};

int configure_soak_quorum(std::string_view port_text,std::string_view cluster_text) {
  const auto positive=[](std::string_view text,std::uint64_t& value) {
    const auto last=text.data()+text.size();
    const auto result=std::from_chars(text.data(),last,value);
    return result.ec==std::errc{} && result.ptr==last && value!=0;
  };
  std::uint64_t port{},cluster_id{};
  if (!positive(port_text,port) || port>65535 || !positive(cluster_text,cluster_id)) return 2;
  std::array<std::uint8_t,32> nonce{};
  if (::getentropy(nonce.data(),nonce.size())!=0 || nonce==decltype(nonce){}) return 1;
  g_soak_quorum=ems::Gro2QuorumConfigV1{cluster_id,port,nonce};
  return 0;
}

class ScheduledCausalOwner {
  using SchedulerStatus=runtime::PartitionSchedulerStatusV1;
  static constexpr runtime::PartitionKeyV1 causal_key{1,7},second_key{1,8};
  runtime::InMemoryPartitionExecutorV1 second_executor_{1,8,20,1,2};
  std::size_t second_commits_{};
  runtime::InMemoryPartitionEventLoopV1 second_loop_{
      second_executor_,{this,
        [](void*,const runtime::EventEnvelopeV1&) noexcept {
          return runtime::PartitionPrepareStatusV2::Ready;
        },
        [](void* context,const runtime::EventEnvelopeV1&) noexcept {
          ++static_cast<ScheduledCausalOwner*>(context)->second_commits_;
        }},
      std::array{runtime::CompletionPortV1{nullptr,
        [](void*) noexcept { return runtime::CompletionPollStatusV1::Empty; },
        [](void*) noexcept { return true; }}}};
  runtime::InMemoryPartitionSchedulerV1 scheduler_{2};
public:
  explicit ScheduledCausalOwner(
      execution_projection::OwnerCausalExecutionLoopV1& causal) {
    assert(causal.register_with(scheduler_)==SchedulerStatus::Ready);
    assert(second_executor_.bind_producer() && second_loop_.bind_owner());
    assert(scheduler_.register_loop(second_loop_)==SchedulerStatus::Ready);
    assert(second_executor_.try_submit({1,1,8,20,1})==
           runtime::PartitionSubmitStatusV1::Accepted);
  }

  void request_stop() {
    assert(scheduler_.request_stop(causal_key)==SchedulerStatus::Ready);
    assert(scheduler_.request_stop(second_key)==SchedulerStatus::Ready);
  }

  runtime::EventLoopTickResultV1 tick() {
    std::array<runtime::PartitionVisitV1,2> visits{};
    const auto round=scheduler_.run(visits);
    assert(round.status==SchedulerStatus::Ready && round.visited==2);
    assert(visits[0].key==causal_key && visits[1].key==second_key);
    assert(second_commits_==1);
    return visits[0].tick;
  }
};

// Stop a real journal before sync. Its consumer cannot release the
// first slot until the complete quote-to-fill batch has finished.
using MemoryResult=execution_projection::InMemoryExecutionResultV1;
std::vector<MemoryResult> run_memory_stream(const std::filesystem::path& path) {
  using Status=execution_projection::InMemoryExecutionStatusV1;
  using Ack=execution::AckLevel;
  test::MemoryFixture fixture;
  auto memory=fixture.make();
  assert(memory.healthy());
  std::vector<MemoryResult> saved;
  std::binary_semaphore stalled(0),resume(0);
  std::thread consumer([&] {
    assert(memory.bind_consumer() &&
           memory.try_quote(fixture.quote(1),105)==Status::WrongThread);
    bool pause=false;
    execution::ExecutionIngressJournal journal(path,fixture.stream,[&](int) {
      if (pause) {
        pause=false;
        stalled.release();
        resume.acquire();
      }
      return 0;
    });
    assert(journal.healthy());
    pause=true;
    assert(journal.append_non_economic(fixture.initial).ack==Ack::BusinessApplied);
    while (const auto* result=memory.front()) {
      assert(journal.append(result->fill).ack==Ack::BusinessApplied &&
             journal.last_durable_sequence()==result->source_sequence);
      saved.push_back(*result);
      assert(memory.discard_front());
    }
  });
  // Test coordination occurs entirely outside the measured trading path.
  assert(stalled.try_acquire_for(std::chrono::seconds(10)));
  owner_allocations=0;
  count_owner_allocations=true;
  {
    const TraceHotWindow trace(TraceWindowKind::MemoryExecution);
    runtime::HotPathIoScopeV1 hot;
    fixture.submit_all(memory);
    assert(memory.try_quote(fixture.quote(fixture.count+1),170)==Status::SlotsExhausted);
  }
  count_owner_allocations=false;
  assert(!owner_allocations && memory.completed_commands()==fixture.count &&
         memory.pending()==fixture.count);
  resume.release();
  consumer.join();
  assert(memory.healthy() && !memory.pending() && saved.size()==fixture.count);
  execution::ExecutionIngressJournal recovered(path,fixture.stream,{},
      execution::IngressOpenMode::RecoverExisting);
  assert(recovered.healthy() && recovered.last_durable_sequence()==fixture.count+1 &&
         recovered.ledger().size()==fixture.count);
  for (const auto& item:saved)
    assert(recovered.append(item.fill).status==execution::IngressAppendStatus::Replay);
  assert(recovered.ledger().size()==fixture.count);
  return saved;
}

void check_memory_result(const execution_projection::InMemoryExecutionResultV1& m,
    const execution_projection::CausalSimulationCompletionV1& c,
    std::uint64_t index,std::uint64_t plan,std::uint64_t source,
    const trading_sim::PreallocatedRiskOmsV1& state) {
  assert(m.command_sequence==index+1 && m.source_sequence==source &&
         m.plan_id==plan && m.event_id==c.event_id && c.fill &&
         m.business.status==c.business.status && m.business.admission &&
         c.business.admission && m.business.hold && c.business.hold);
  const auto& a=*m.business.admission;
  const auto& b=*c.business.admission;
  const auto& h=*m.business.hold;
  const auto& k=*c.business.hold;
  assert(a.command_id==b.command_id && a.token==b.token &&
         a.intent.intent_id==b.intent.intent_id && h.order==k.order &&
         h.revision==k.revision && h.lots==k.lots && h.route==k.route &&
         m.position_lots==state.position_lots(1,10,99) &&
         m.reserved_lots==state.reserved_lots({1,10,99}) &&
         m.executed_lots==state.order_view(1,c.fill->order_id)->executed);
  const auto& x=m.fill.envelope;
  const auto& y=c.fill->envelope;
  std::array<std::uint8_t,execution::kTradeReportMessagePayloadSizeV1> left{},right{};
  assert(runtime::identity_of(x)==runtime::identity_of(y) &&
         x.producer_sequence==y.producer_sequence && x.schema_version==y.schema_version &&
         x.correlation_id==y.correlation_id && x.causation_id==y.causation_id &&
         execution::encode_trade_report_message_v1(m.fill,42,left) &&
         execution::encode_trade_report_message_v1(*c.fill,42,right) && left==right);
}

struct SteadyPairTiming {
  std::int64_t scheduled_ns,started_ns,completed_ns;
  std::chrono::steady_clock::time_point origin;
};

void owner_causal_execution_flow(
    execution_projection::Grc2CommitGateV1& gate,
    execution_projection::AsyncPartitionStorageOwnerV1& storage,
    execution_projection::AppliedIngressProjectionV1& projection,
    gateway_sim::AsyncSimulatedGatewayV1& gateway,
    trading_sim::PreallocatedRiskOmsV1& state,
    const strategy_sim::StrategyQuoteCompletionV1& candidate,
    const strategy_sim::StrategyQuoteCompletionV1& second_candidate,
    std::atomic<bool>& pause_worker,std::atomic<bool>& pause_observed,
    std::atomic<bool>& pause_ingress_handoff,
    std::atomic<bool>& ingress_handoff_entered,
    WorkerFlow scenario,
    std::span<const strategy_sim::StrategyQuoteCompletionV1>
        additional_candidates={},
    const std::function<void(std::size_t,std::int64_t,std::int64_t,SteadyPairTiming,
        ems::Gro2ReadMetricsV1,ems::Gro2WriteMetricsV1)>& observe_pair={},
    std::span<const MemoryResult> memory={}) {
  using namespace execution_projection;
  using Submit=runtime::PartitionSubmitStatusV1;
  using Tick=runtime::EventLoopTickStatusV1;
  const runtime::EventEnvelopeV1 classified{701,1,7,90,1,86,0,1};
  const runtime::EventEnvelopeV1 first{301,1,7,20,1,301,201,1};
  const runtime::EventEnvelopeV1 second{302,1,7,20,2,302,202,1};
  std::array commands{
      CausalSimulationCommandV1{
          first,{1,11,*candidate.decision.intent,902,1,802},86,0,31,702,602,4,100},
      CausalSimulationCommandV1{
          second,{2,12,*second_candidate.decision.intent,903,2,803},87,1,31,703,603,4,100}};
  if (scenario==WorkerFlow::OwnerBatched) {
    commands[1].command.order_revision=1;
  }
  if (scenario==WorkerFlow::OwnerWrongCandidate) commands[0].candidate_index=1;
  runtime::InMemoryPartitionExecutorV1 executor(1,7,20,1,2);
  assert(executor.bind_producer());
  if (scenario==WorkerFlow::OwnerLive || scenario==WorkerFlow::OwnerLiveRecovery ||
      scenario==WorkerFlow::OwnerLiveRecoveryReplaced ||
      scenario==WorkerFlow::OwnerWrongLiveScope) {
    OwnerCausalExecutionLoopV1 missing_proof(executor,gate,storage,gateway,
        projection,classified,commands);
    assert(!missing_proof.bind_owner() && !storage.try_poll() &&
           !projection.applied_cut());
    const auto& first_proof=*candidate.fresh_candidate;
    const auto& second_proof=*second_candidate.fresh_candidate;
    assert(first_proof.candidate_index==commands[0].candidate_index &&
           second_proof.candidate_index==commands[1].candidate_index);
    commands[0].live_candidate=second_proof.receipt;
    commands[1].live_candidate=second_proof.receipt;
    OwnerCausalExecutionLoopV1 wrong_proof(executor,gate,storage,gateway,
        projection,classified,commands);
    assert(!wrong_proof.bind_owner() && !storage.try_poll() &&
           state.reserved_lots({1,10,99})==0);
    commands[0].live_candidate=first_proof.receipt;
  }
  OwnerCausalExecutionLoopV1 loop(executor,gate,storage,gateway,projection,
      classified,commands);
  if (scenario==WorkerFlow::OwnerWrongLiveScope) {
    assert(!loop.bind_owner() && loop.tick().status==Tick::InvalidConfig &&
           !storage.try_poll() && !projection.applied_cut() &&
           state.reserved_lots({1,10,99})==0 && !gateway.try_poll());
    return;
  }
  if (scenario==WorkerFlow::OwnerWrongBinding) {
    assert(!loop.bind_owner() && loop.tick().status==Tick::WrongThread);
    assert(!storage.try_poll() && !projection.applied_cut() && !gateway.try_poll());
    return;
  }
  if (scenario==WorkerFlow::OwnerSuccess) {
    runtime::InMemoryPartitionExecutorV1 wrong_partition(1,8,20,1,2);
    OwnerCausalExecutionLoopV1 mismatch(wrong_partition,gate,storage,gateway,
        projection,classified,commands);
    assert(mismatch.bind_owner());
    runtime::InMemoryPartitionSchedulerV1 scheduler(1);
    assert(mismatch.register_with(scheduler)==
           runtime::PartitionSchedulerStatusV1::InvalidLoop);
  }
  if (scenario==WorkerFlow::OwnerRecovery) {
    OwnerCausalExecutionLoopV1 premature(executor,gate,storage,gateway,
        projection,std::nullopt,commands);
    assert(!premature.bind_owner() && !storage.try_poll());
  }
  if (scenario==WorkerFlow::OwnerBatched) {
    const auto run_batch=[&](runtime::InMemoryPartitionExecutorV1& batch_executor,
        const CausalSimulationCommandV1& command,
        std::optional<runtime::EventEnvelopeV1> initial_source) {
      const std::array one{command};
      OwnerCausalExecutionLoopV1 batch(batch_executor,gate,storage,gateway,
          projection,initial_source,one);
      assert(batch.bind_owner());
      ScheduledCausalOwner batch_schedule(batch);
      assert(batch.tick().status==Tick::Scheduled);
      assert(batch.try_submit(command.event)==Submit::Accepted);
      batch_schedule.request_stop();
      const auto waiting_since=std::chrono::steady_clock::now();
      auto last_tick=Tick::Scheduled;
      const auto report_failure=[&](const char* reason) {
        // Do not wait for teardown to recover the owner's original phase.
        // The queue snapshot alone cannot prove what the worker was doing.
        const auto elapsed=std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now()-waiting_since);
        const auto queues=storage.queue_snapshot();
        const auto stage=batch.current_stage();
        std::fprintf(stderr,"persistent owner batch failure reason=%s index=%zu "
            "event=%llu plan=%llu request_depth=%zu completion_depth=%zu "
            "owner_stage=%d storage_faulted=%d gate_pending=%d completed=%zu "
            "stopped=%d tick=%d elapsed_ns=%lld acquiring_claim_fence=%u\n",
            reason,static_cast<std::size_t>(command.plan_id-86),
            static_cast<unsigned long long>(command.event.event_id),
            static_cast<unsigned long long>(command.plan_id),queues.requests,queues.completions,
            static_cast<int>(stage),queues.faulted,
            gate.pending(),static_cast<std::size_t>(batch.completed_commands()),
            last_tick==Tick::Stopped,static_cast<int>(last_tick),
            static_cast<long long>(elapsed.count()),
            execution_projection::detail::grc2_acquiring_fence.load());
        if (g_storage_trace) {
          const auto reads=ems::gro2_archive_progress_v1();
          std::fprintf(stderr,"last storage kind=%u stage=%u archive_bytes=%llu validation_ns=%llu\n",
              g_last_storage_kind.load(),g_last_storage_stage.load(),
              static_cast<unsigned long long>(reads.archive_bytes_returned),
              static_cast<unsigned long long>(reads.archive_validation_ns));
        }
        std::fflush(stderr);
      };
      const auto stopped=wait_for<bool>([&]() -> std::optional<bool> {
        last_tick=batch_schedule.tick().status;
        if (last_tick==Tick::Faulted) report_failure("fault");
        assert(last_tick!=Tick::Faulted);
        if (last_tick==Tick::Stopped) return true;
        return std::nullopt;
      });
      if (!stopped) report_failure("deadline");
      else if (batch.completed_commands()!=1 || batch.unresolved_current())
        report_failure("incomplete_stop");
      assert(stopped && batch.completed_commands()==1 &&
             !batch.unresolved_current());
      assert(batch.current_stage()==execution_projection::CausalSimulationStageV1::Idle);
      return batch.last_completion() ?
          std::optional{*batch.last_completion()} :
          std::optional<CausalSimulationCompletionV1>{};
    };
    std::vector<CausalSimulationCommandV1> batched_commands(commands.begin(),
                                                             commands.begin()+std::min(commands.size(),g_persistent_worker_pairs));
    for (const auto& candidate:additional_candidates) {
      const auto index=batched_commands.size();
      const std::uint64_t event_id=301+index;
      batched_commands.push_back({
          {event_id,1,7,20,index+1,event_id,201+index,1},
          {index+1,11+index,*candidate.decision.intent,902+index,1,802+index},
          86+index,index,31,702+index,602+index,4,100});
    }
    if (!memory.empty())
      assert(memory.size()==batched_commands.size() && !projection.applied_cut() && !gateway.claim_queue().pending() &&
             !storage.queue_snapshot().requests && !storage.queue_snapshot().completions);
    const auto workload_started=std::chrono::steady_clock::now();
    const auto workload_epoch_ms=std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    std::fprintf(stdout,"{\"type\":\"steady_start\",\"utc_ms\":%lld}\n",
        static_cast<long long>(workload_epoch_ms));
    std::fflush(stdout);
    for (std::size_t index=0;index<batched_commands.size();++index) {
      const auto scheduled=std::chrono::nanoseconds(
          g_soak_rate_pps ? 1'000'000'000ULL*index/g_soak_rate_pps : 0);
      if (g_soak_rate_pps!=0) std::this_thread::sleep_until(workload_started+scheduled);
      const auto started=std::chrono::steady_clock::now()-workload_started;
      ems::reset_gro2_read_metrics_v1();
      ems::reset_gro2_write_metrics_v1();
      execution_projection::detail::grc2_acquire_ns.store(0);
      auto command=batched_commands[index];
      if (index==1) command.command.order_revision=1;
      std::optional<CausalSimulationCompletionV1> completion;
      if (index==0) {
        completion=run_batch(executor,command,classified);
      } else {
        runtime::InMemoryPartitionExecutorV1 next_executor(
            1,7,20,index+1,2);
        assert(next_executor.bind_producer());
        completion=run_batch(next_executor,command,std::nullopt);
      }
      assert(completion && completion->event_id==command.event.event_id &&
             completion->business.status==trading_sim::RiskOmsStatusV1::Applied &&
             completion->fill &&
             completion->fill->execution_id==602+index &&
             projection.applied_cut() &&
             projection.applied_cut()->source.prefix.sequence==index+2 &&
             state.position_lots(1,10,99)==4*(index+1) &&
             state.order_view(1,902+index)->executed==4);
      if (!memory.empty()) {
        const auto& item=memory[index];
        assert(item.command.risk_command_id==command.command.risk_command_id &&
               item.command.oms_command_id==command.command.oms_command_id &&
               item.command.reservation_id==command.command.reservation_id &&
               item.plan.plan_id==command.plan_id && item.plan.risk_token==
                   completion->business.admission->token);
        check_memory_result(item,*completion,index,command.plan_id,
            projection.applied_cut()->source.prefix.sequence,state);
      }
      if (observe_pair) {
        const auto completed=std::chrono::steady_clock::now()-workload_started;
        const auto elapsed=std::chrono::duration_cast<std::chrono::milliseconds>(completed).count();
        observe_pair(index+1,workload_epoch_ms+elapsed,elapsed,
                     {scheduled.count(),
                      std::chrono::duration_cast<std::chrono::nanoseconds>(started).count(),
                      std::chrono::duration_cast<std::chrono::nanoseconds>(completed).count(),workload_started},
                     ems::gro2_read_metrics_v1(),
                     ems::gro2_write_metrics_v1());
      }
    }
    assert(loop.completed_commands()==0 &&
           state.reserved_lots({1,10,99})==0 &&
           gateway.claim_queue().pending()==0);
    return;
  }
  assert(loop.bind_owner());
  ScheduledCausalOwner schedule(loop);
  assert(loop.tick().status==Tick::Scheduled);
  auto altered=first;
  ++altered.causation_id;
  assert(loop.try_submit(altered)==Submit::InvalidEnvelope);
  assert(loop.try_submit(first)==Submit::Accepted);
  assert(loop.try_submit(second)==Submit::Accepted);
  schedule.request_stop();
  assert(loop.try_submit(first)==Submit::Closed);
  if (scenario==WorkerFlow::OwnerRevokedHandoff)
    pause_ingress_handoff.store(true,std::memory_order_release);
  const auto tick_without_allocations=[&] {
    owner_allocations=0;
    count_owner_allocations=true;
    const auto result=[&] {
      if (scenario!=WorkerFlow::OwnerSuccess) return schedule.tick();
      const TraceHotWindow trace(TraceWindowKind::ScheduledCausalTick);
      return schedule.tick();
    }();
    count_owner_allocations=false;
    assert(owner_allocations==0);
    return result;
  };
  if (scenario==WorkerFlow::OwnerWrongCandidate) {
    const auto faulted=wait_for<bool>([&]() -> std::optional<bool> {
      if (tick_without_allocations().status==Tick::Faulted) return true;
      return std::nullopt;
    });
    const auto unresolved=loop.unresolved_current();
    assert(faulted && unresolved && unresolved->event.event_id==first.event_id &&
           unresolved->event.producer_sequence==first.producer_sequence &&
           unresolved->stage==CausalSimulationStageV1::WaitReady);
    assert(projection.applied_cut() &&
           projection.applied_cut()->source.prefix.sequence==1 &&
           !loop.last_completion() && loop.completed_commands()==0 &&
           state.position_lots(1,10,99)==0 && state.reserved_lots({1,10,99})==4 &&
           !gateway.try_poll());
    return;
  }
  pause_worker.store(true,std::memory_order_release);
  // Confirm the worker pause before the owner can enqueue the first request.
  const auto paused=wait_for<bool>([&]() -> std::optional<bool> {
    if (pause_observed.load(std::memory_order_acquire)) return true;
    return std::nullopt;
  });
  assert(paused);
  const auto paused_status=tick_without_allocations().status;
  assert(paused_status!=Tick::Stopped && paused_status!=Tick::Faulted);
  assert(!projection.applied_cut() && !loop.last_completion() &&
         state.position_lots(1,10,99)==0 && state.reserved_lots({1,10,99})==0);
  pause_worker.store(false,std::memory_order_release);

  if (scenario==WorkerFlow::OwnerRevokedHandoff) {
    const auto resolved=wait_for<bool>([&]() -> std::optional<bool> {
      if (ingress_handoff_entered.load(std::memory_order_acquire)) return true;
      const auto status=tick_without_allocations().status;
      assert(status!=Tick::Faulted && status!=Tick::Stopped);
      return std::nullopt;
    });
    assert(resolved && projection.applied_cut() &&
           projection.authority_generation()==1 &&
           state.position_lots(1,10,99)==0 &&
           state.order_view(1,902)->executed==0);
    const auto cut=projection.applied_cut();
    assert(cut && projection.revoke_authority(
        {cut->source.stream,cut->source.file,
         projection.authority_generation()}));
    assert(!projection.applied_cut());
    pause_ingress_handoff.store(false,std::memory_order_release);
    const auto faulted=wait_for<bool>([&]() -> std::optional<bool> {
      if (tick_without_allocations().status==Tick::Faulted) return true;
      return std::nullopt;
    });
    assert(faulted && loop.completed_commands()==0 &&
           state.position_lots(1,10,99)==0 &&
           state.order_view(1,902)->executed==0 &&
           state.reserved_lots({1,10,99})==4 &&
           !projection.applied_cut());
    return;
  }

  bool saw_fill=false;
  const auto stopped=wait_for<bool>([&]() -> std::optional<bool> {
    const auto result=tick_without_allocations();
    assert(result.status!=Tick::Faulted);
    const auto& completion=loop.last_completion();
    if (completion && completion->event_id==301) {
      assert(completion->business.status==trading_sim::RiskOmsStatusV1::Applied &&
             completion->fill && completion->fill->execution_id==602 &&
             completion->fill->envelope.producer_sequence==2 &&
             completion->projection && completion->projection->cut &&
             completion->projection->cut->source.prefix.sequence==2);
      saw_fill=true;
    }
    if (result.status==Tick::Stopped) return true;
    return std::nullopt;
  });
  assert(stopped && saw_fill && loop.completed_commands()==2 &&
         !loop.unresolved_current());
  const auto& rejected=loop.last_completion();
  assert(rejected && rejected->event_id==302 &&
         rejected->business.status==trading_sim::RiskOmsStatusV1::StaleRevision &&
         !rejected->fill && !rejected->projection);
  assert(projection.applied_cut()->source.prefix.sequence==2 &&
         state.position_lots(1,10,99)==4 && state.reserved_lots({1,10,99})==0 &&
         state.order_view(1,902)->executed==4 &&
         state.order_view(1,903)->executed==0);
}

constexpr std::size_t kHostedPressureQuoteCount=64;

void verify_hosted_backpressure(runtime::TradingApplicationHostV1& host,
    const execution_projection::Grc2CommitGateV1& gate,
    strategy_sim::StrategyQuoteEventLoopV1& strategy,
    const strategy_sim::NormalizedTopOfBookV1& first_quote) {
  using Clock=std::chrono::steady_clock;
  using Submit=runtime::PartitionSubmitStatusV1;
  constexpr auto quote_count=kHostedPressureQuoteCount;
  std::array<Clock::time_point,quote_count> accepted_at{};
  std::array<std::chrono::nanoseconds,quote_count> latency{};
  std::size_t submitted{},completed{},backpressure{},visits{};
  bool execution_blocked=false;
  const auto start=Clock::now();
  const auto finished=wait_for<bool>([&]() -> std::optional<bool> {
    while (submitted<quote_count) {
      auto quote=first_quote;
      quote.sequence+=submitted;
      quote.exchange_time_ns+=submitted;
      quote.receive_time_ns+=submitted;
      const auto accepted=Clock::now();
      const auto status=strategy.try_submit(quote,105+submitted);
      if (status==Submit::Backpressure) {
        ++backpressure;
        break;
      }
      if (status!=Submit::Accepted)
        std::fprintf(stderr,"Hosted Strategy submit failed: status=%u submitted=%zu completed=%zu\n",
            static_cast<unsigned>(status),submitted,completed);
      assert(status==Submit::Accepted);
      accepted_at[submitted++]=accepted;
    }

    runtime::PartitionVisitV1 sample;
    owner_allocations=0;
    count_owner_allocations=true;
    const auto run=host.run(std::span(&sample,1));
    const auto result=strategy.try_take();
    count_owner_allocations=false;
    assert(run.status==runtime::TradingApplicationStatusV1::Ok &&
           run.visited==1 && owner_allocations==0);
    const auto expected_partition=visits++%2==0 ? 7U : first_quote.source.partition;
    assert(sample.key==(runtime::PartitionKeyV1{first_quote.source.tenant,
                                                expected_partition}));
    assert(sample.tick.status!=runtime::EventLoopTickStatusV1::Faulted);
    if (sample.key.partition==7)
      execution_blocked|=sample.tick.command==runtime::PartitionDrainStatusV1::Backpressure;
    if (result) {
      assert(gate.pending());
      assert(completed<submitted && result->submission_id==completed+1 &&
             result->quote_sequence==first_quote.sequence+completed &&
             result->durability==strategy_sim::StrategyQuoteDurabilityV1::Recorded);
      latency[completed]=Clock::now()-accepted_at[completed];
      ++completed;
    }
    if (completed==quote_count) return true;
    return std::nullopt;
  });
  assert(finished && submitted==quote_count && backpressure>0 && execution_blocked);
  const auto elapsed=std::chrono::duration_cast<std::chrono::nanoseconds>(
      Clock::now()-start);
  if (std::getenv("GTRADER_HOST_BACKPRESSURE_REPORT")) {
    std::printf("host_backpressure elapsed_ns=%lld visits=%zu strategy_backpressure=%zu",
        static_cast<long long>(elapsed.count()),visits,backpressure);
    for (const auto duration:latency)
      std::printf(" %lld",static_cast<long long>(duration.count()));
    std::printf("\n");
  }
}

struct HostedStoragePause {
  std::atomic<bool>& requested;
  const std::atomic<bool>& observed;
};

void hosted_cross_domain_flow(
    execution_projection::Grc2CommitGateV1& gate,
    execution_projection::AsyncPartitionStorageOwnerV1& storage,
    execution_projection::AppliedIngressProjectionV1& projection,
    ems::GatewayClaimQueueV1& claims,
    gateway_sim::AsyncSimulatedGatewayV1& gateway,
    trading_sim::PreallocatedRiskOmsV1& risk,
    const strategy_sim::StrategyQuoteCompletionV1& candidate,
    const strategy_sim::StrategyQuoteCompletionV1& second_candidate,
    strategy_sim::StrategyQuoteEventLoopV1& strategy,
    const strategy_sim::NormalizedTopOfBookV1& quote,bool early_producer,
    bool execution_fault,const HostedStoragePause* pause,
    std::optional<gateway_sim::AsyncGatewayResponseV1>* delayed_handoff) {
  using namespace execution_projection;
  using Status=runtime::TradingApplicationStatusV1;
  using State=runtime::TradingApplicationStateV1;
  using Exit=runtime::TradingApplicationExitV1;
  using Submit=runtime::PartitionSubmitStatusV1;
  using Tick=runtime::EventLoopTickStatusV1;
  struct Workers {
    AsyncPartitionStorageOwnerV1& storage;
    gateway_sim::AsyncSimulatedGatewayV1& gateway;
    Grc2CommitGateV1& gate;
    runtime::InMemoryPartitionExecutorV1& executor;
    runtime::EventEnvelopeV1 first;
    bool early_producer{};
    std::optional<Exit> execution_exit;
    std::optional<Exit> strategy_exit;
    std::optional<CausalSimulationUnresolvedV1> execution_unresolved;
    std::optional<strategy_sim::StrategyQuoteUnresolvedV1> strategy_unresolved;
  };
  const runtime::EventEnvelopeV1 source{701,1,7,90,1,86,0,1};
  const runtime::EventEnvelopeV1 first{301,1,7,20,1,301,201,1};
  const runtime::EventEnvelopeV1 second{302,1,7,20,2,302,202,1};
  const runtime::EventEnvelopeV1 third{303,1,7,20,3,303,203,1};
  std::array commands{
      CausalSimulationCommandV1{
          first,{1,11,*candidate.decision.intent,902,1,802},86,0,31,702,602,4,100},
      CausalSimulationCommandV1{
          second,{2,12,*second_candidate.decision.intent,903,2,803},87,1,31,703,603,4,100},
      CausalSimulationCommandV1{
          third,{3,13,*second_candidate.decision.intent,903,1,804},88,2,31,704,604,4,100}};
  if (execution_fault && !delayed_handoff) commands[0].candidate_index=1;
  runtime::InMemoryPartitionExecutorV1 executor(1,7,20,1,2);
  Workers workers{storage,gateway,gate,executor,first,early_producer,{},{},{},{}};
  OwnerCausalExecutionLoopV1 execution(executor,gate,storage,gateway,projection,
      source,commands);
  runtime::TradingApplicationHostV1 host(2);
  const auto producer_stopped=[](void*) noexcept { return true; };
  assert(execution.register_with(host,{&workers,
      [](void* context) noexcept {
        auto& state=*static_cast<Workers*>(context);
        const bool ready=state.gateway.start()==gateway_sim::AsyncGatewayStartStatusV1::Ready &&
            state.gateway.bind_response_owner() &&
            state.storage.start()==PartitionStorageStartStatusV1::Ready &&
            state.storage.bind_owner() &&
            state.gate.initialize()==Grc2GateInitStatusV1::Ready;
        if (ready && state.early_producer)
          assert(state.executor.bind_producer() &&
                 state.executor.try_submit(state.first)==Submit::Accepted);
        return ready;
      },producer_stopped,
      [](void* context,Exit exit,std::optional<CausalSimulationUnresolvedV1> unresolved)
          noexcept {
        auto& state=*static_cast<Workers*>(context);
        state.execution_exit=exit;
        state.execution_unresolved=unresolved;
      },std::chrono::seconds(5)})==Status::Ok);
  assert(strategy.register_with(host,{&workers,producer_stopped,
      [](void* context,Exit exit,
         std::optional<strategy_sim::StrategyQuoteUnresolvedV1> unresolved) noexcept {
        auto& state=*static_cast<Workers*>(context);
        state.strategy_exit=exit;
        state.strategy_unresolved=unresolved;
      }})==Status::Ok);
  const auto started=host.start();
  if (early_producer) {
    assert(started==Status::StartFailed && workers.execution_exit==Exit::StartupRollback &&
           !workers.strategy_exit && executor.submissions_closed());
    assert(!execution.completed_commands() && risk.position_lots(1,10,99)==0 &&
           risk.reserved_lots({1,10,99})==0 && risk.order_view(1,902)->executed==0);
    return;
  }
  assert(started==Status::Ok);
  assert(projection.applied_cut() && projection.applied_cut()->source.prefix.sequence==1);
  assert(executor.bind_producer() && strategy.bind_producer());
  if (pause) {
    pause->requested.store(true,std::memory_order_release);
    assert(wait_for<bool>([&]() -> std::optional<bool> {
      if (pause->observed.load(std::memory_order_acquire)) return true;
      return std::nullopt;
    }));
  } else {
    assert(strategy.try_submit(quote,105)==Submit::Accepted);
  }
  assert(execution.try_submit(first)==Submit::Accepted);
  if (!execution_fault) assert(execution.try_submit(second)==Submit::Accepted);
  if (pause) {
    assert(executor.pending()==2 && execution.try_submit(third)==Submit::Backpressure);
    verify_hosted_backpressure(host,gate,strategy,quote);
    // The first command has left the executor queue and awaits a durable Risk result.
    assert(executor.pending()==1 && gate.pending());
    assert(execution.completed_commands()==0 && !execution.last_completion() &&
           projection.applied_cut()->source.prefix.sequence==1 &&
           risk.position_lots(1,10,99)==0 && risk.reserved_lots({1,10,99})==0 &&
           !gateway.try_poll());
  }
  assert(host.request_stop()==Status::Ok);
  if (pause) {
    assert(host.finish()==Status::Pending);
    pause->requested.store(false,std::memory_order_release);
  }
  assert(execution.try_submit(first)==Submit::Closed);
  bool saw_strategy_fault=false,saw_execution_fault=false,saw_fill=false;
  const auto drained=wait_for<bool>([&]() -> std::optional<bool> {
    if (host.state()==State::Drained) return true;
    std::array<runtime::PartitionVisitV1,2> samples{};
    owner_allocations=0;
    count_owner_allocations=true;
    const auto result=[&] {
      const TraceHotWindow trace(TraceWindowKind::ScheduledCausalTick);
      return host.run(samples);
    }();
    count_owner_allocations=false;
    assert(result.status==Status::Ok && result.visited==2 && owner_allocations==0);
    if (execution_fault) {
      if (delayed_handoff && claims.pending()==1) {
        gateway.stop();
        *delayed_handoff=gateway.try_poll();
        assert(*delayed_handoff && (*delayed_handoff)->plan.plan_id==86);
      }
      saw_execution_fault|=samples[0].tick.status==Tick::Faulted;
      assert(samples[1].tick.status!=Tick::Faulted);
    } else {
      assert(samples[0].tick.status!=Tick::Faulted);
      saw_strategy_fault|=samples[1].tick.status==Tick::Faulted;
    }
    if (const auto completion=strategy.try_take())
      assert(completion->durability==(execution_fault
          ? strategy_sim::StrategyQuoteDurabilityV1::Recorded
          : strategy_sim::StrategyQuoteDurabilityV1::Unresolved));
    if (const auto& completion=execution.last_completion();
        completion && completion->event_id==first.event_id) {
      assert(completion->fill && completion->fill->execution_id==602 &&
             completion->projection && completion->projection->cut);
      saw_fill=true;
    }
    return std::nullopt;
  });
  if (execution_fault) {
    assert(drained && saw_execution_fault && !saw_fill &&
           execution.completed_commands()==0);
    assert(host.finish()==Status::PartitionFaulted);
    assert(workers.execution_exit==Exit::Faulted && workers.execution_unresolved &&
           workers.execution_unresolved->event.event_id==301 &&
           workers.execution_unresolved->event.producer_sequence==1 &&
           workers.execution_unresolved->stage==(delayed_handoff ?
               CausalSimulationStageV1::WaitGateway : CausalSimulationStageV1::WaitReady));
    assert(workers.strategy_exit==Exit::Drained && !workers.strategy_unresolved &&
           risk.position_lots(1,10,99)==0 &&
           risk.reserved_lots({1,10,99})==4 && claims.pending()==0 &&
           !gateway.try_poll());
    return;
  }
  assert(drained && saw_fill && execution.completed_commands()==2);
  if (pause) {
    assert(!saw_strategy_fault && host.finish()==Status::Ok &&
           workers.strategy_exit==Exit::Drained && !workers.strategy_unresolved);
  } else {
    assert(saw_strategy_fault && host.finish()==Status::PartitionFaulted &&
           workers.strategy_exit==Exit::Faulted && workers.strategy_unresolved &&
           workers.strategy_unresolved->first==1 && workers.strategy_unresolved->last==1);
  }
  assert(workers.execution_exit==Exit::Drained);
  assert(risk.position_lots(1,10,99)==4 && risk.reserved_lots({1,10,99})==0 &&
         risk.order_view(1,902)->executed==4 && risk.order_view(1,903)->executed==0);
}

void preload_economic_route_state(trading_sim::PreallocatedRiskOmsV1& state,
                                  std::uint64_t max_lots=4,
                                  std::size_t order_count=2) {
  assert(state.preload_limit({1,10,99},max_lots));
  for (std::size_t i=0;i<order_count;++i)
    assert(state.preload_order({1,902+i,1,10,7,99,8,contracts::Side::Buy}));
  assert(state.seal());
}

// The controller requests a boundary. Only the selected owner writes markers,
// and acknowledges each boundary before the controller advances the fixture.
class GroupOwnerTraceWindow {
  enum class Phase {Idle,Armed,Open,Closing,Closed};
  const TraceWindowKind kind_;
  std::atomic<Phase> phase_{Phase::Idle};
  std::optional<TraceHotWindow> window_;

  void request(Phase phase,Phase acknowledged) {
    phase_.store(phase,std::memory_order_release);
    assert(wait_for<bool>([&]() -> std::optional<bool> {
      if (phase_.load(std::memory_order_acquire)==acknowledged) return true;
      return {};
    }));
  }
public:
  explicit GroupOwnerTraceWindow(TraceWindowKind kind) noexcept :kind_(kind) {}

  void arm() { request(Phase::Armed,Phase::Open); }
  void close() { request(Phase::Closing,Phase::Closed); }

  void observe_visit() noexcept {
    const auto phase=phase_.load(std::memory_order_acquire);
    if (phase==Phase::Armed) {
      window_.emplace(kind_);
      phase_.store(Phase::Open,std::memory_order_release);
    } else if (phase==Phase::Closing) {
      window_.reset();
      phase_.store(Phase::Closed,std::memory_order_release);
    }
  }
};

struct HostGroupCrashCut {
  static constexpr std::uint8_t kWitness=0x6b;
  static constexpr std::size_t kLoadQuoteRecords=256;
  static constexpr std::size_t kLoadRouteHistoryPairs=128;
  int writer;
  std::size_t quote_records_before_crash{2};
  bool load_route_wal{},rotation_crash{};
  std::atomic<bool> seal_entered{};
  std::atomic<bool> quote_load_recorded{};
  std::atomic<bool> route_partial_write_armed{};
  std::atomic<bool> route_partial_write_entered{};
  std::atomic<std::size_t> route_write_calls{};
  std::atomic<std::size_t> route_full_writes_before_torn{};
};

ssize_t crash_route_wal_write(void* context,int descriptor,
    const void* bytes,std::size_t size) noexcept {
  auto* const crash=*static_cast<HostGroupCrashCut**>(context);
  if (crash) crash->route_write_calls.fetch_add(1,std::memory_order_relaxed);
  if (!crash || !crash->route_partial_write_armed.load(std::memory_order_acquire))
    return ::write(descriptor,bytes,size);
  const auto remaining=crash->route_full_writes_before_torn.load(
      std::memory_order_relaxed);
  if (remaining>0) {
    crash->route_full_writes_before_torn.fetch_sub(1,std::memory_order_relaxed);
    return ::write(descriptor,bytes,size);
  }
  crash->route_partial_write_armed.store(false,std::memory_order_release);
  if (size==0) { errno=EINVAL; return -1; }
  const auto written=::write(descriptor,bytes,1);
  if (written!=1) return written;
  crash->route_partial_write_entered.store(true,std::memory_order_release);
  for (;;) ::pause();
}

struct HostGroupStrategyRestart {
  const strategy_sim::StrategyIntentConfigV1& config;
  const market_reference::TrustedMarketReferenceCutV1& reference;
};

template<class Operation>
decltype(auto) with_group_submission(runtime::TradingApplicationHostGroupV1& group,
    runtime::TradingApplicationOwnerTicketV1 ticket,Operation&& operation) {
  const auto guard=group.try_begin_submission(ticket);
  assert(guard);
  return std::forward<Operation>(operation)();
}

void restart_group_strategy(runtime::TradingApplicationHostGroupV1& group,
    runtime::TradingApplicationOwnerTicketV1 original_ticket,
    runtime::TradingApplicationOwnerTicketV1 execution_ticket,
    const HostGroupStrategyRestart& recovery,const std::filesystem::path& decision_path,
    const std::filesystem::path& reference_path,
    const strategy_sim::NormalizedTopOfBookV1& original_quote,
    const strategy_sim::NormalizedTopOfBookV1& unresolved_quote,std::uint64_t original_intent) {
  using Status=runtime::TradingApplicationStatusV1;
  using Exit=runtime::TradingApplicationExitV1;
  using Submit=runtime::PartitionSubmitStatusV1;
  using Durability=strategy_sim::StrategyQuoteDurabilityV1;
  strategy_sim::StrategyQuoteEventLoopV1 loop(decision_path,recovery.config,reference_path,
      strategy_sim::DecisionJournalOpenModeV1::RecoverExisting,recovery.reference,2);
  struct RestartedStrategy {
    strategy_sim::StrategyQuoteEventLoopV1& loop;
    std::uint64_t original_intent;
    std::atomic<std::size_t> completed{};
    std::atomic<bool> producer_detached{};
    std::atomic<bool> configuration_entered{},configure_allowed{};
    std::optional<Exit> exit{};
    std::optional<strategy_sim::StrategyQuoteUnresolvedV1> unresolved{};
  } owner{loop,original_intent};
  const auto requested=group.request_owner_restart(1,{&owner,
      [](void* context,runtime::TradingApplicationHostV1& host) noexcept {
        auto& owner=*static_cast<RestartedStrategy*>(context);
        owner.configuration_entered.store(true,std::memory_order_release);
        owner.configure_allowed.wait(false,std::memory_order_acquire);
        return owner.loop.register_with(host,{context,
            [](void* context) noexcept {
              return static_cast<RestartedStrategy*>(context)->producer_detached.load(
                  std::memory_order_acquire);
            },
            [](void* context,Exit exit,
               std::optional<strategy_sim::StrategyQuoteUnresolvedV1> unresolved) noexcept {
              auto& owner=*static_cast<RestartedStrategy*>(context);
              owner.exit=exit;
              owner.unresolved=unresolved;
            }});
      },
      [](void* context,std::span<const runtime::PartitionVisitV1> visits) noexcept {
        auto& owner=*static_cast<RestartedStrategy*>(context);
        assert(runtime::HotPathIoScopeV1::active() && visits.size()==1 &&
               visits[0].tick.status!=runtime::EventLoopTickStatusV1::Faulted);
        if (const auto done=owner.loop.try_take()) {
          const auto sequence=owner.completed.load(std::memory_order_relaxed)+1;
          assert(done->submission_id==sequence && done->quote_sequence==sequence);
          if (sequence==1)
            assert(done->durability==Durability::Replay && done->decision.intent &&
                   done->decision.intent->intent_id==owner.original_intent);
          else
            assert(sequence==2 && done->durability==Durability::Recorded);
          owner.completed.store(sequence,std::memory_order_release);
        }
      }});
  assert(requested==Status::Ok && wait_for<bool>([&]() -> std::optional<bool> {
    if (owner.configuration_entered.load(std::memory_order_acquire)) return true;
    return {};
  }));
  assert(group.finish_owner_restart(1)==Status::Pending && !group.owner_submission_ticket(1) &&
         !group.try_begin_submission(original_ticket) && group.owner_submission_ticket(0) &&
         group.try_begin_submission(execution_ticket));
  owner.configure_allowed.store(true,std::memory_order_release);
  owner.configure_allowed.notify_one();
  const auto prepared=wait_for<Status>([&]() -> std::optional<Status> {
    const auto status=group.finish_owner_restart(1);
    return status==Status::Pending ? std::nullopt : std::optional{status};
  });
  assert(prepared==Status::Ok && !group.owner_accepting_submissions(original_ticket) &&
         !group.owner_accepting_submissions(1) && group.owner_accepting_submissions(0));
  const auto ticket=group.owner_submission_ticket(1);
  assert(ticket && !group.try_begin_submission(original_ticket));
  assert(with_group_submission(group,*ticket,[&] { return loop.bind_producer(); }));
  const auto await_completion=[&](std::size_t expected) {
    assert(wait_for<bool>([&]() -> std::optional<bool> {
      if (owner.completed.load(std::memory_order_acquire)==expected) return true;
      return {};
    }));
  };
  const auto original_bytes=std::filesystem::file_size(decision_path);
  assert(with_group_submission(group,*ticket,[&] {
    return loop.try_submit(original_quote,105);
  })==Submit::Accepted);
  await_completion(1);
  assert(std::filesystem::file_size(decision_path)==original_bytes);
  assert(with_group_submission(group,*ticket,[&] {
    return loop.try_submit(unresolved_quote,106);
  })==Submit::Accepted);
  await_completion(2);
  assert(std::filesystem::file_size(decision_path)>original_bytes);
  assert(group.request_owner_stop(1)==Status::Ok && !group.try_begin_submission(*ticket));
  owner.producer_detached.store(true,std::memory_order_release);
  const auto stopped=wait_for<Status>([&]() -> std::optional<Status> {
    const auto status=group.finish_owner(1);
    if (status==Status::Pending) return {};
    return status;
  });
  assert(stopped==Status::Ok && owner.exit==Exit::Drained && !owner.unresolved);
}

struct ExecutionRecoveryFixture {
  using Config=execution_projection::PartitionStorageConfigV1;
  ems::GatewayClaimQueueV1 claims{1};
  Config config;
  trading_sim::PreallocatedRiskOmsV1 state;
  trading_sim::AsyncRiskOmsJournalWorkerV1 grc1;
  trading_sim::CommitGateV1 old_gate;
  execution_projection::AsyncPartitionStorageOwnerV1 storage;
  execution_projection::AppliedIngressProjectionV1 projection;
  execution_projection::Grc2CommitGateV1 gate;
  execution_projection::CausalRecoveryV1 recovery;

  ExecutionRecoveryFixture(Config requested,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const execution_flow::DurableSourceManifestV1& manifest,std::size_t capacity,
      std::uint64_t max_lots=4,std::size_t order_count=2)
      :config([&] {
         assert(requested.route);
         requested.mode=execution_projection::PartitionStorageOpenModeV1::RecoverExisting;
         requested.route->gateway_queue=&claims;
         return std::move(requested);
       }()),state(1,order_count,order_count+1,order_count+1,
                  2*order_count+1,1,capacity,1),
       grc1(config.grc1_path,{config.binding.identity.partition,config.binding.identity.epoch,
                            config.binding.identity.preload_fingerprint},2,2,4),
       old_gate(state,trading_sim::make_grc1_worker_port(grc1),
                config.binding.identity.partition,config.binding.identity.epoch),
       storage(config,registry,manifest),
       projection(state,config.binding.ingress_genesis.stream,config.binding.ingress_genesis.file),
       gate(state,projection,storage,config.binding,config.binding.predecessor),
       recovery(state,old_gate,grc1,storage,projection,gate,config.binding,config.route->gro2_path,
                registry,manifest) {
    preload_economic_route_state(state,max_lots,order_count);
  }
};

struct HostGroupExecutionRecovery {
  const execution_flow::DurableIngressSourceRegistry& registry;
  const execution_flow::DurableSourceManifestV1& manifest;
  execution_projection::CausalSimulationCommandV1 next;
  bool retain_route_history{};
};

constexpr std::uint64_t kGroupRetainedSeedPlan=100'001;
constexpr std::size_t kGroupInitialSealedGenerations=2;
constexpr std::size_t kGroupFreshReadyFrame=2+kGroupInitialSealedGenerations+1;

constexpr std::size_t group_recovery_quote_count(bool retained) noexcept {
  return retained ? 4 : 3;
}

execution_projection::PartitionRouteContinuationV1 retain_group_route_history(
    const std::filesystem::path& routes,std::uint64_t previous_plan) {
  constexpr auto frame_bytes=ems::Gro2FrameV1{}.size();
  const auto directory=routes.parent_path();
  std::optional<ems::Gro2WriterRetirementV1> retired;
  ems::Gro2RecordV1 seed{};
  {
    ems::Gro2WalV1 writer(routes,ems::Gro2WalOpenModeV1::RecoverExisting);
    const auto previous=writer.ready(previous_plan);
    assert(previous);
    seed=*previous;
    const auto prefix=ems::publish_gro2_prefix_checkpoint_v1(directory/"group-route-prefix.g2p",writer);
    assert(prefix && prefix->cut.byte_cut==2*frame_bytes);
    const auto archive=ems::publish_gro2_segment_archive_v1(
        directory/"group-route-archive",128,*prefix,writer);
    assert(archive && archive->segments.size()==1);
    const auto split=ems::publish_gro2_split_snapshot_v1(
        directory/"group-route-frozen.gro2",*archive,writer,1);
    assert(split && split->continuation_bytes==0);
    retired=ems::retire_gro2_writer_v1(*split,writer);
    assert(retired);
  }
  const auto manifest_path=directory/"group-route-history.g2m";
  std::optional<ems::Gro2ContinuationCutStoreReceiptV1> initial;
  {
    ems::Gro2WalV1 active(*retired,ems::Gro2WalOpenModeV1::CreateNew);
    initial=ems::publish_gro2_continuation_cut_store_v1(
        ems::gro2_manifest_cut_path_v1(manifest_path,0),active);
    assert(initial && initial->initial.logical_base==2*frame_bytes &&
           initial->initial.active.byte_cut==0);
  }
  const auto receipt=ems::publish_gro2_continuation_manifest_v1(manifest_path,*retired,*initial);
  assert(receipt);

  ems::Gro2ContinuationManifestV1 manifest(*receipt,*retired);
  std::optional<ems::Gro2ContinuationCutStoreV1> store(std::in_place,*initial);
  std::optional<ems::Gro2WalV1> active;
  active.emplace(ems::Gro2ContinuationWriterV1{*retired,initial->initial,
      [&](const ems::Gro2ContinuationCutV1& cut) { return store->retain(cut); }});
  const auto rotate=[&] {
    assert(ems::seal_gro2_continuation_v1(*store,*active));
    active.reset();
    store.reset();
    assert(manifest.recover_rotated_writer(store,active));
  };
  // Leave one historical terminal pair in two sealed generations, then fill
  // the selected generation with a separate synthetic Ready. The worker must
  // rotate once to write its new Ready and again to write its Unknown.
  seed.fields[0]=kGroupRetainedSeedPlan;
  seed.fields[10]=kGroupRetainedSeedPlan;
  assert(active->append_ready(seed)==ems::Gro2ReadyStatusV1::Appended);
  rotate();
  assert(active->append_unknown(kGroupRetainedSeedPlan)==ems::Gro2UnknownStatusV1::Appended);
  rotate();
  ++seed.fields[0];
  ++seed.fields[10];
  assert(active->append_ready(seed)==ems::Gro2ReadyStatusV1::Appended);
  return {*retired,{},{},*receipt};
}

void verify_group_route_coordinates(const ems::Gro2SplitSnapshotV1& snapshot,
    const ems::Gro2UnknownEvidenceV1& previous,const ems::Gro2UnknownEvidenceV1& fresh) {
  constexpr auto frame_bytes=ems::Gro2FrameV1{}.size();
  assert(previous.ready_offset==0 && previous.unknown_offset==frame_bytes &&
         fresh.ready_offset==kGroupFreshReadyFrame*frame_bytes &&
         fresh.unknown_offset==(kGroupFreshReadyFrame+1)*frame_bytes &&
         fresh.path==snapshot.source_path && fresh.path==previous.path &&
         fresh.device==snapshot.archive.source.device && fresh.device==previous.device &&
         fresh.inode==snapshot.archive.source.inode && fresh.inode==previous.inode);
}

void verify_group_route_rotation(const execution_projection::PartitionRouteContinuationV1& route,
    std::uint64_t previous_plan,std::uint64_t fresh_plan) {
  constexpr auto frame_bytes=ems::Gro2FrameV1{}.size();
  assert(route.manifest);
  const ems::Gro2ContinuationManifestV1 manifest(*route.manifest,route.retirement);
  const auto selected=manifest.latest();
  constexpr auto selected_generation=kGroupInitialSealedGenerations+2;
  assert(selected && selected->chain.sealed.size()==selected_generation &&
         selected->store.path==ems::gro2_manifest_cut_path_v1(
             route.manifest->path,selected_generation));
  for (std::size_t generation=0;generation<selected_generation;++generation) {
    const auto& cut=selected->chain.sealed[generation].cut;
    assert(cut.logical_base==(generation+2)*frame_bytes && cut.active.byte_cut==frame_bytes);
  }
  const ems::Gro2ContinuationCutStoreV1 store(selected->store);
  const auto committed=store.latest();
  assert(committed && committed->logical_base==(kGroupFreshReadyFrame+1)*frame_bytes &&
         committed->active.byte_cut==frame_bytes);
  const ems::Gro2WalV1 verified(selected->chain,*committed);
  const auto old=verified.capture_unknown(previous_plan);
  const auto fresh=verified.capture_unknown(fresh_plan);
  const auto seed=verified.capture_unknown(kGroupRetainedSeedPlan);
  assert(old && fresh && seed && seed->ready_offset==2*frame_bytes &&
         seed->unknown_offset==3*frame_bytes && seed->path==old->path &&
         seed->device==old->device && seed->inode==old->inode &&
         verified.plan_status(kGroupRetainedSeedPlan+1)==ems::Gro2PlanStatusV1::Ready);
  verify_group_route_coordinates(route.retirement.snapshot,*old,*fresh);
}

std::vector<char> read_fixture_bytes(const std::filesystem::path& path) {
  std::ifstream input(path,std::ios::binary);
  assert(input);
  std::vector<char> bytes(std::istreambuf_iterator<char>(input),{});
  assert(bytes.size()==std::filesystem::file_size(path));
  return bytes;
}

void verify_retained_worker_crash_before_gateway(
    execution_projection::PartitionStorageConfigV1 config,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_projection::CausalSimulationCommandV1& command,
    std::uint64_t expected_ready_offset) {
  using namespace execution_projection;
  using Submit=PartitionStorageSubmitStatusV1;
  using Done=PartitionStorageCompletionStatusV1;
  constexpr std::uint8_t at_publication=0x5b;
  constexpr auto frame_bytes=ems::Gro2FrameV1{}.size();
  const auto routes=config.route->gro2_path;
  const auto& retained=*config.route->continuation;
  assert(retained.manifest);
  const auto source_before=read_fixture_bytes(config.ingress_path);
  const auto routes_before=read_fixture_bytes(routes);
  const auto causal_before=read_fixture_bytes(config.grc2_path);
  config.hooks={};

  int witness_pipe[2]{};
  assert(::pipe(witness_pipe)==0);
  const auto child=::fork();
  assert(child>=0);
  if (child==0) {
    assert(::close(witness_pipe[0])==0);
    std::atomic<bool> pause_publication{true},entered_publication{};
    config.hooks.pause_before_gateway_publish=&pause_publication;
    config.hooks.gateway_publication_entered=&entered_publication;
    ExecutionRecoveryFixture data(std::move(config),registry,manifest,2);
    // The session is active, but the consumer cannot hide an early publish
    // by dequeuing it before the witness inspects the queue.
    std::atomic<bool> pause_gateway_pop{true};
    gateway_sim::AsyncSimulatedGatewayV1 gateway(
        data.claims,1,&pause_gateway_pop,nullptr,nullptr,command.venue_session_id);
    assert(gateway.start()==gateway_sim::AsyncGatewayStartStatusV1::Ready &&
           gateway.bind_response_owner());
    assert(data.recovery.recover(CausalRecoveryCaptureV1::SettlementEvidence)==
           CausalRecoveryStatusV1::Ready);
    const auto source=data.projection.applied_cut();
    assert(source && source->source.prefix.sequence==2 && data.storage.recovered_grc2().size()==2);
    assert(data.gate.submit(command.command,source).status==Grc2GateSubmitStatusV1::TransportAccepted);
    const auto take=[&] {
      return wait_for<PartitionStorageCompletionV1>([&] { return data.storage.try_poll(); });
    };
    const auto causal=take();
    assert(causal && causal->status==Done::CausalDurable);
    const auto applied=data.gate.on_completion(*causal);
    assert(applied.status==Grc2GateCompletionStatusV1::BusinessApplied && applied.route_permit);
    assert(data.storage.try_submit_route_ready(command.plan_id,*applied.route_permit,
           command.candidate_index,command.venue_session_id)==Submit::Accepted);
    const auto ready=take();
    assert(ready && ready->status==Done::RouteReady);
    assert(data.storage.try_submit_route_claim(command.plan_id,*applied.route_permit,
           command.candidate_index,command.venue_session_id)==Submit::Accepted);
    assert(wait_for<bool>([&]() -> std::optional<bool> {
      if (entered_publication.load(std::memory_order_acquire)) return true;
      return {};
    }));
    assert(data.claims.pending()==0 && !gateway.try_poll() && !data.storage.try_poll() &&
           data.state.position_lots(1,10,99)==4 &&
           data.state.reserved_lots({1,10,99})==4);
    ssize_t written{};
    do { written=::write(witness_pipe[1],&at_publication,1); } while (written<0 && errno==EINTR);
    assert(written==1);
    for (;;) ::pause();
  }
  assert(::close(witness_pipe[1])==0);
  kill_at_child_witness(child,witness_pipe[0],at_publication);

  std::filesystem::path retained_cut;
  {
    const ems::Gro2ContinuationManifestV1 publication(*retained.manifest,retained.retirement);
    const auto selected=publication.latest();
    assert(selected && selected->chain.sealed.size()==1 &&
           selected->store.path==ems::gro2_manifest_cut_path_v1(retained.manifest->path,1));
    retained_cut=selected->store.path;
    const ems::Gro2ContinuationCutStoreV1 store(selected->store);
    const auto durable=store.latest();
    assert(durable && durable->logical_base==expected_ready_offset+frame_bytes &&
           durable->active.byte_cut==frame_bytes);
    const ems::Gro2WalV1 wal(selected->chain,*durable);
    const auto unknown=wal.capture_unknown(command.plan_id);
    const auto& snapshot=retained.retirement.snapshot;
    assert(unknown && unknown->ready_offset==expected_ready_offset &&
           unknown->unknown_offset==expected_ready_offset+frame_bytes &&
           unknown->path==routes && unknown->device==snapshot.archive.source.device &&
           unknown->inode==snapshot.archive.source.inode);
  }
  const auto causal_after=read_fixture_bytes(config.grc2_path);
  assert(read_fixture_bytes(config.ingress_path)==source_before &&
         read_fixture_bytes(routes)==routes_before &&
         causal_after.size()>causal_before.size() &&
         std::equal(causal_before.begin(),causal_before.end(),causal_after.begin()));
  const std::array retained_files{retained.manifest->path,retained_cut,
      ems::gro2_continuation_path_v1(routes,0),ems::gro2_continuation_path_v1(routes,1)};
  const auto route_bytes=[&] {
    std::array<std::vector<char>,retained_files.size()> bytes;
    for (std::size_t i=0;i<bytes.size();++i) bytes[i]=read_fixture_bytes(retained_files[i]);
    return bytes;
  };
  const auto at_crash=route_bytes();

  ExecutionRecoveryFixture recovered(config,registry,manifest,2);
  gateway_sim::AsyncSimulatedGatewayV1 gateway(
      recovered.claims,1,nullptr,nullptr,nullptr,command.venue_session_id);
  assert(gateway.start()==gateway_sim::AsyncGatewayStartStatusV1::Ready &&
         gateway.bind_response_owner());
  assert(recovered.recovery.recover(CausalRecoveryCaptureV1::SettlementEvidence)==
         CausalRecoveryStatusV1::Ready);
  const auto pending_order=recovered.state.order_view(1,903);
  assert(recovered.storage.recovered_grc2().size()==3 &&
         recovered.state.position_lots(1,10,99)==4 &&
         recovered.state.reserved_lots({1,10,99})==4 &&
         pending_order && pending_order->external==4 && pending_order->executed==0);
  const auto* settlement=recovered.recovery.settlement_evidence();
  assert(settlement && settlement->source_cut().sequence==2 &&
         settlement->fills().size()==1 && settlement->fills().front().report.execution_id==602);
  const auto applied_cut=recovered.projection.applied_cut();
  assert(applied_cut);
  const auto replay=recovered.gate.submit(command.command,applied_cut);
  assert(replay.status==Grc2GateSubmitStatusV1::Replay && replay.business &&
         replay.business->status==trading_sim::RiskOmsStatusV1::Applied &&
         replay.business->hold && replay.business->hold->lots==4 &&
         replay.replay_reservation && replay.replay_reservation->hold.lots==4 &&
         replay.replay_reservation->reservation_id==command.command.reservation_id &&
         replay.replay_reservation->observed_ingress.sequence==2 &&
         replay.replay_reservation->grc2_sequence==3);
  const auto replay_without_cut=recovered.gate.submit(command.command,std::nullopt);
  assert(replay_without_cut.status==Grc2GateSubmitStatusV1::Replay &&
         replay_without_cut.business && replay_without_cut.business->hold &&
         replay_without_cut.business->hold->lots==4 && !replay_without_cut.replay_reservation);
  auto stale_cut=*applied_cut;
  ++stale_cut.generation;
  const auto replay_with_stale_cut=recovered.gate.submit(command.command,stale_cut);
  assert(replay_with_stale_cut.status==Grc2GateSubmitStatusV1::Replay &&
         replay_with_stale_cut.business && !replay_with_stale_cut.replay_reservation);
  const auto permit=recovered.recovery.recovered_route_permit(3);
  const auto older_permit=recovered.recovery.recovered_route_permit(1);
  assert(permit && older_permit && gateway.response_owner_ready() && !gateway.stopping() &&
         !recovered.claims.admission_closed());
  const auto retry=[&](const Grc2RoutePermitV1& supplied,std::size_t index,
                       std::uint64_t session,Done expected) {
    assert(recovered.storage.try_submit_route_claim(command.plan_id,supplied,index,session)==
           Submit::Accepted);
    const auto retried=wait_for<PartitionStorageCompletionV1>(
        [&] { return recovered.storage.try_poll(); });
    assert(retried && retried->kind==PartitionStorageRequestKindV1::RouteClaim &&
           retried->request_id==command.plan_id && retried->status==expected &&
           recovered.claims.pending()==0 && !gateway.try_poll());
  };
  retry(*permit,command.candidate_index,command.venue_session_id,Done::RouteAlreadyUnknown);
  retry(*permit,command.candidate_index,command.venue_session_id+1,Done::RouteUnavailable);
  retry(*permit,command.candidate_index+1,command.venue_session_id,Done::RouteUnavailable);
  retry(*older_permit,command.candidate_index,command.venue_session_id,Done::RouteUnavailable);
  recovered.storage.stop();
  gateway.stop();
  assert(recovered.claims.pending()==0 && !gateway.try_poll() &&
         route_bytes()==at_crash && read_fixture_bytes(config.grc2_path)==causal_after &&
         read_fixture_bytes(config.ingress_path)==source_before);
}

void restart_group_execution(runtime::TradingApplicationHostGroupV1& group,
    runtime::TradingApplicationOwnerTicketV1 old_ticket,
    const execution_projection::PartitionStorageConfigV1& config,
    std::span<const execution_projection::CausalSimulationCommandV1> prior,
    const HostGroupExecutionRecovery& recovery,const std::function<void()>& advance_strategy) {
  using namespace execution_projection;
  using Status=runtime::TradingApplicationStatusV1;
  using Exit=runtime::TradingApplicationExitV1;
  using Submit=runtime::PartitionSubmitStatusV1;
  using Tick=runtime::EventLoopTickStatusV1;
  using RiskStatus=trading_sim::RiskOmsStatusV1;
  assert(prior.size()==2);
  const std::array commands{prior.front(),prior.back(),recovery.next};
  struct RecoveryOwner {
    const PartitionStorageConfigV1& config;
    const HostGroupExecutionRecovery& setup;
    std::span<const CausalSimulationCommandV1> commands;
    std::optional<ExecutionRecoveryFixture> data{};
    std::optional<gateway_sim::AsyncSimulatedGatewayV1> gateway{};
    std::optional<runtime::InMemoryPartitionExecutorV1> executor{};
    std::optional<OwnerCausalExecutionLoopV1> loop{};
    std::atomic<bool> prepare_entered{},prepare_allowed{},producer_detached{};
    std::atomic<std::size_t> completed{},gateway_handoffs{};
    std::optional<CausalRecoveryStatusV1> recovered{};
    std::optional<Exit> exit{};
  };
  auto launch=[&](RecoveryOwner& owner) {
    assert(group.request_owner_restart(0,{&owner,
        [](void* context,runtime::TradingApplicationHostV1& host) noexcept {
          auto& owner=*static_cast<RecoveryOwner*>(context);
          auto recovery_config=owner.config;
          recovery_config.hooks={};
          auto& data=owner.data.emplace(std::move(recovery_config),
                                        owner.setup.registry,owner.setup.manifest,2);
          owner.gateway.emplace(data.claims,1,nullptr,nullptr,nullptr,31,gateway_sim::AsyncGatewayTraceHookV1{
              nullptr,[](void* context,bool claimed) noexcept {
                if (claimed)
                  static_cast<RecoveryOwner*>(context)->gateway_handoffs.fetch_add(
                      1,std::memory_order_release);
              },context});
          const auto& first=owner.commands.front().event;
          owner.executor.emplace(first.tenant_id,first.partition_key,first.producer_id,
                                 first.producer_sequence,2);
          auto& loop=owner.loop.emplace(*owner.executor,data.gate,data.storage,*owner.gateway,
                                        data.projection,std::nullopt,owner.commands);
          return loop.register_with(host,{context,
              [](void* context) noexcept {
                auto& owner=*static_cast<RecoveryOwner*>(context);
                assert(!runtime::HotPathIoScopeV1::active());
                owner.prepare_entered.store(true,std::memory_order_release);
                owner.prepare_allowed.wait(false,std::memory_order_acquire);
                if (owner.gateway->start()!=gateway_sim::AsyncGatewayStartStatusV1::Ready ||
                    !owner.gateway->bind_response_owner()) return false;
                owner.recovered=owner.data->recovery.recover(
                    CausalRecoveryCaptureV1::SettlementEvidence);
                return owner.recovered==CausalRecoveryStatusV1::Ready;
              },
              [](void* context) noexcept {
                return static_cast<RecoveryOwner*>(context)->producer_detached.load(
                    std::memory_order_acquire);
              },
              [](void* context,Exit exit,
                 std::optional<CausalSimulationUnresolvedV1> unresolved) noexcept {
                assert(!unresolved);
                auto& owner=*static_cast<RecoveryOwner*>(context);
                owner.exit=exit;
                assert(owner.gateway_handoffs.load(std::memory_order_acquire)==
                    (exit==Exit::Drained ? 1U : 0U) && owner.data->claims.pending()==0);
                if (exit==Exit::Drained) {
                  const auto& data=*owner.data;
                  assert(data.state.position_lots(1,10,99)==8 &&
                         data.state.reserved_lots({1,10,99})==0 &&
                         data.state.order_view(1,902)->executed==4 &&
                         data.state.order_view(1,903)->executed==4);
                }
              },{}});
        },
        [](void* context,std::span<const runtime::PartitionVisitV1> visits) noexcept {
          auto& owner=*static_cast<RecoveryOwner*>(context);
          assert(runtime::HotPathIoScopeV1::active() && visits.size()==1 &&
                 visits.front().tick.status!=Tick::Faulted &&
                 owner.recovered==CausalRecoveryStatusV1::Ready);
          const auto count=owner.loop->completed_commands();
          if (count==owner.completed.load(std::memory_order_relaxed)) return;
          assert(count==owner.completed.load(std::memory_order_relaxed)+1 &&
                 count<=owner.commands.size());
          const auto& result=owner.loop->last_completion();
          const auto& expected=owner.commands[count-1];
          auto& data=*owner.data;
          assert(result && result->event_id==expected.event.event_id &&
                 data.claims.pending()==0 && !owner.gateway->try_poll() &&
                 data.projection.applied_cut());
          if (count<=2) {
            assert(result->replayed && !result->fill &&
                   owner.gateway_handoffs.load(std::memory_order_acquire)==0 &&
                   result->business.status==(count==1 ? RiskStatus::Applied : RiskStatus::StaleRevision) &&
                   data.projection.applied_cut()->source.prefix.sequence==2 &&
                   data.state.position_lots(1,10,99)==4);
            if (count==1) {
              assert(result->business.hold && result->business.hold->lots==4 &&
                     result->replay_reservation && result->replay_reservation->hold.lots==0 &&
                     result->replay_reservation->reservation_id==
                         expected.command.reservation_id &&
                     result->replay_reservation->observed_ingress.sequence==2 &&
                     result->replay_reservation->grc2_sequence==2);
            } else {
              assert(!result->replay_reservation);
            }
          } else {
            assert(!result->replayed && !result->replay_reservation &&
                   result->business.status==RiskStatus::Applied && result->fill &&
                   result->fill->execution_id==expected.execution_id &&
                   result->fill->envelope.producer_sequence==3 &&
                   data.projection.applied_cut()->source.prefix.sequence==3 &&
                   data.state.position_lots(1,10,99)==8);
          }
          owner.completed.store(count,std::memory_order_release);
        },
        [](void* context) noexcept {
          auto& owner=*static_cast<RecoveryOwner*>(context);
          owner.loop.reset();
          owner.executor.reset();
          owner.gateway.reset();
          owner.data.reset();
        }})==Status::Ok);
    assert(wait_for<bool>([&]() -> std::optional<bool> {
      if (owner.prepare_entered.load(std::memory_order_acquire)) return true;
      return {};
    }));
    assert(group.finish_owner_restart(0)==Status::Pending && !group.owner_submission_ticket(0) &&
           !group.try_begin_submission(old_ticket));
    advance_strategy();
    owner.prepare_allowed.store(true,std::memory_order_release);
    owner.prepare_allowed.notify_one();
    return wait_for<Status>([&]() -> std::optional<Status> {
      const auto status=group.finish_owner_restart(0);
      return status==Status::Pending ? std::nullopt : std::optional{status};
    });
  };

  const auto& routes=config.route->gro2_path;
  const auto& retained=config.route->continuation;
  auto recovery_gate=routes;
  std::vector<std::filesystem::path> paths{config.ingress_path,config.grc2_path,routes};
  if (retained) {
    assert(retained->manifest);
    const ems::Gro2ContinuationManifestV1 manifest(*retained->manifest,retained->retirement);
    const auto selected=manifest.latest();
    assert(selected && selected->chain.sealed.size()==kGroupInitialSealedGenerations);
    const auto& snapshot=retained->retirement.snapshot;
    auto retirement_marker=routes;
    retirement_marker+=".g2w";
    recovery_gate=selected->store.path;
    paths.insert(paths.end(),{retained->manifest->path,retirement_marker,
                              snapshot.archive.path/"catalog.g2a",
                              snapshot.continuation_path,snapshot.archive.path/"0.gro2"});
    for (std::size_t generation=0;generation<=selected->chain.sealed.size();++generation) {
      const auto segment=ems::gro2_continuation_path_v1(routes,generation);
      auto activation=segment;
      activation+=".g2w";
      paths.insert(paths.end(),{segment,activation,
          ems::gro2_manifest_cut_path_v1(retained->manifest->path,generation)});
      if (generation<selected->chain.sealed.size()) {
        auto seal=segment;
        seal+=".g2r";
        paths.push_back(std::move(seal));
      }
    }
  }
  const auto journals=[&] {
    std::vector<std::vector<char>> bytes;
    bytes.reserve(paths.size());
    for (const auto& path:paths) bytes.push_back(read_fixture_bytes(path));
    return bytes;
  };
  const auto committed=journals();
  const auto reject_restart=[&] {
    RecoveryOwner rejected{config,recovery,commands};
    assert(launch(rejected)==Status::StartFailed &&
           rejected.recovered==CausalRecoveryStatusV1::SourceUnavailable &&
           rejected.exit==Exit::StartupRollback && !rejected.data &&
           rejected.completed==0 && group.owner_result(0)==Status::Ok &&
           !group.owner_submission_ticket(0));
  };
  auto displaced=recovery_gate;
  displaced+=".restart-displaced";
  std::filesystem::rename(recovery_gate,displaced);
  reject_restart();
  assert(!std::filesystem::exists(recovery_gate));
  std::filesystem::rename(displaced,recovery_gate);
  assert(journals()==committed);

  if (retained) {
    const auto old_segment=ems::gro2_continuation_path_v1(routes,0);
    const int fd=::open(old_segment.c_str(),O_RDWR|O_NOFOLLOW|O_CLOEXEC);
    ems::Gro2FrameV1 original{},observed{};
    struct stat identity{},named{};
    const auto read_frame=[&](ems::Gro2FrameV1& frame) {
      assert(::pread(fd,frame.data(),frame.size(),0)==static_cast<ssize_t>(frame.size()));
    };
    const auto write_frame=[&](const ems::Gro2FrameV1& frame) {
      assert(::pwrite(fd,frame.data(),frame.size(),0)==static_cast<ssize_t>(frame.size()) &&
             ::fsync(fd)==0);
    };
    assert(fd>=0 && ::fstat(fd,&identity)==0 &&
           identity.st_size==static_cast<off_t>(original.size()));
    read_frame(original);
    auto ready=ems::decode_gro2(original);
    assert(ready && ready->kind==ems::Gro2KindV1::Ready &&
           ready->fields[0]==kGroupRetainedSeedPlan);
    ++ready->fields[12];
    const auto changed=ems::encode_gro2(*ready);
    assert(changed && *changed!=original && ems::decode_gro2(*changed));
    write_frame(*changed);
    reject_restart();
    read_frame(observed);
    assert(observed==*changed && ::lstat(old_segment.c_str(),&named)==0 &&
           identity.st_dev==named.st_dev && identity.st_ino==named.st_ino &&
           identity.st_size==named.st_size);
    write_frame(original);
    assert(::close(fd)==0 && journals()==committed);
  }

  RecoveryOwner resumed{config,recovery,commands};
  assert(launch(resumed)==Status::Ok && journals()==committed);
  const auto ticket=group.owner_submission_ticket(0);
  assert(ticket && !group.try_begin_submission(old_ticket));
  assert(with_group_submission(group,*ticket,[&] { return resumed.executor->bind_producer(); }));
  for (std::size_t i=0;i<commands.size();++i) {
    assert(with_group_submission(group,*ticket,[&] {
      return resumed.loop->try_submit(commands[i].event);
    })==Submit::Accepted);
    assert(wait_for<bool>([&]() -> std::optional<bool> {
      if (resumed.completed.load(std::memory_order_acquire)==i+1) return true;
      return {};
    }));
    if (i<2) assert(journals()==committed);
  }
  assert(group.request_owner_stop(0)==Status::Ok && !group.try_begin_submission(*ticket));
  resumed.producer_detached.store(true,std::memory_order_release);
  assert(wait_for<Status>([&]() -> std::optional<Status> {
    const auto status=group.finish_owner(0);
    return status==Status::Pending ? std::nullopt : std::optional{status};
  })==Status::Ok);
  assert(resumed.exit==Exit::Drained && !resumed.data);
  if (retained) {
    for (std::size_t i=0;i<paths.size();++i) {
      const auto& path=paths[i];
      const auto bytes=read_fixture_bytes(path);
      if (path==config.ingress_path || path==config.grc2_path || path==retained->manifest->path)
        assert(bytes.size()>committed[i].size() &&
               std::equal(committed[i].begin(),committed[i].end(),bytes.begin()));
      else
        assert(bytes==committed[i]);
    }
    verify_group_route_rotation(*retained,commands.front().plan_id,commands.back().plan_id);
  }
}

struct ParallelExecutionOwner {
  using Clock=std::chrono::steady_clock;
  static constexpr std::size_t kCommands=64;
  runtime::InMemoryPartitionExecutorV1 executor;
  std::optional<runtime::InMemoryPartitionEventLoopV1> loop;
  std::array<Clock::time_point,kCommands> submitted{},completed{};
  std::atomic<std::size_t> count{};
  std::atomic<bool> producer_detached{};
  std::thread::id thread{};
  unsigned partition{};

  explicit ParallelExecutionOwner(unsigned value)
      :executor(1,value,20,1,kCommands),partition(value) {}

  static runtime::PartitionPrepareStatusV2 prepare_command(
      void*,const runtime::EventEnvelopeV1&) noexcept {
    return runtime::PartitionPrepareStatusV2::Ready;
  }
  static void commit_command(void* context,
      const runtime::EventEnvelopeV1&) noexcept {
    auto& owner=*static_cast<ParallelExecutionOwner*>(context);
    const auto index=owner.count.fetch_add(1,std::memory_order_relaxed);
    assert(index<kCommands);
    owner.completed[index]=Clock::now();
  }
  static runtime::CompletionPollStatusV1 poll_empty(void*) noexcept {
    return runtime::CompletionPollStatusV1::Empty;
  }
  static bool port_drained(void*) noexcept { return true; }
  static runtime::TradingApplicationStatusV1 configure(
      void* context,runtime::TradingApplicationHostV1& host) noexcept {
    auto& owner=*static_cast<ParallelExecutionOwner*>(context);
    owner.thread=std::this_thread::get_id();
    const runtime::PartitionTransitionV2 command{
        &owner,&prepare_command,&commit_command};
    const std::array ports{runtime::CompletionPortV1{
        nullptr,&poll_empty,&port_drained}};
    owner.loop.emplace(owner.executor,command,ports);
    return host.add(*owner.loop,{&owner,
        [](void* state) noexcept {
          auto& owner=*static_cast<ParallelExecutionOwner*>(state);
          return owner.loop->bind_owner();
        },
        [](void* state) noexcept {
          return static_cast<ParallelExecutionOwner*>(state)->producer_detached.load(
              std::memory_order_acquire);
        },
        [](void*,runtime::TradingApplicationExitV1) noexcept {}});
  }
  static void on_visits(void* context,
      std::span<const runtime::PartitionVisitV1> visits) noexcept {
    auto& owner=*static_cast<ParallelExecutionOwner*>(context);
    assert(runtime::HotPathIoScopeV1::active() &&
           owner.thread==std::this_thread::get_id() && visits.size()==1 &&
           visits[0].key==(runtime::PartitionKeyV1{1,owner.partition}) &&
           visits[0].tick.status!=runtime::EventLoopTickStatusV1::Faulted);
  }
};

void owner_group_parallel_execution_load() {
  using Clock=ParallelExecutionOwner::Clock;
  using Status=runtime::TradingApplicationStatusV1;
  using Submit=runtime::PartitionSubmitStatusV1;
  ParallelExecutionOwner first(7),second(10);
  runtime::TradingApplicationHostGroupV1 group;
  assert(group.add_owner(1,{&first,&ParallelExecutionOwner::configure,
      &ParallelExecutionOwner::on_visits})==Status::Ok);
  assert(group.add_owner(1,{&second,&ParallelExecutionOwner::configure,
      &ParallelExecutionOwner::on_visits})==Status::Ok);
  const auto group_started=group.start();
  if (group_started!=Status::Ok)
    std::fprintf(stderr,"parallel Execution Host group startup status=%u\n",
                 static_cast<unsigned>(group_started));
  assert(group_started==Status::Ok);
  const auto first_ticket=group.owner_submission_ticket(0);
  const auto second_ticket=group.owner_submission_ticket(1);
  assert(first_ticket && second_ticket && first.thread!=second.thread &&
         first.thread!=std::this_thread::get_id() &&
         second.thread!=std::this_thread::get_id());
  assert(with_group_submission(group,*first_ticket,[&] {
           return first.executor.bind_producer();
         }) &&
         with_group_submission(group,*second_ticket,[&] {
           return second.executor.bind_producer();
         }));
  const auto submit=[&](ParallelExecutionOwner& owner,
                        runtime::TradingApplicationOwnerTicketV1 ticket,
                        std::size_t index) {
    owner.submitted[index]=Clock::now();
    return with_group_submission(group,ticket,[&] {
      return owner.executor.try_submit({index+1,1,owner.partition,20,index+1,
                                         index+1});
    });
  };
  for (std::size_t index=0;index<ParallelExecutionOwner::kCommands;++index) {
    assert(submit(first,*first_ticket,index)==Submit::Accepted);
    assert(submit(second,*second_ticket,index)==Submit::Accepted);
  }
  assert(wait_for<bool>([&]() -> std::optional<bool> {
    if (first.count.load(std::memory_order_acquire)==ParallelExecutionOwner::kCommands &&
        second.count.load(std::memory_order_acquire)==ParallelExecutionOwner::kCommands)
      return true;
    return {};
  }));
  first.producer_detached.store(true,std::memory_order_release);
  second.producer_detached.store(true,std::memory_order_release);
  assert(group.request_stop()==Status::Ok);
  assert(wait_for<Status>([&]() -> std::optional<Status> {
    const auto result=group.finish();
    if (result==Status::Pending) return {};
    return result;
  })==Status::Ok);
  assert(group.owner_result(0)==Status::Ok && group.owner_result(1)==Status::Ok);
  first.loop.reset();
  second.loop.reset();
  const auto first_start=std::chrono::duration_cast<std::chrono::nanoseconds>(
      first.submitted.front().time_since_epoch()).count();
  const auto first_end=std::chrono::duration_cast<std::chrono::nanoseconds>(
      first.completed.back().time_since_epoch()).count();
  const auto second_start=std::chrono::duration_cast<std::chrono::nanoseconds>(
      second.submitted.front().time_since_epoch()).count();
  const auto second_end=std::chrono::duration_cast<std::chrono::nanoseconds>(
      second.completed.back().time_since_epoch()).count();
  const auto overlap=std::min(first_end,second_end)-std::max(first_start,second_start);
  assert(overlap>0);
  std::size_t command_interval_overlaps{};
  for (std::size_t left=0;left<ParallelExecutionOwner::kCommands;++left)
    for (std::size_t right=0;right<ParallelExecutionOwner::kCommands;++right)
      if (first.submitted[left]<second.completed[right] &&
          second.submitted[right]<first.completed[left])
        ++command_interval_overlaps;
  assert(command_interval_overlaps>0);
  const auto group_start=std::min(first_start,second_start);
  const auto group_end=std::max(first_end,second_end);
  const auto first_thread=std::hash<std::thread::id>{}(first.thread);
  const auto second_thread=std::hash<std::thread::id>{}(second.thread);
  assert(first_thread!=second_thread);
  std::printf("{\"owners\":2,\"group_window_start_ns\":%lld,"
              "\"group_window_end_ns\":%lld,\"execution_window_overlap_ns\":%lld,"
              "\"parallel_command_interval_overlaps\":%zu,"
              "\"partitions\":[{\"partition\":7,\"accepted\":%zu,"
              "\"owner_thread_token\":%zu,\"window_start_ns\":%lld,"
              "\"window_end_ns\":%lld},{\"partition\":10,\"accepted\":%zu,"
              "\"owner_thread_token\":%zu,\"window_start_ns\":%lld,"
              "\"window_end_ns\":%lld}]}\n",
      static_cast<long long>(group_start),static_cast<long long>(group_end),
      static_cast<long long>(overlap),command_interval_overlaps,
      ParallelExecutionOwner::kCommands,
      first_thread,static_cast<long long>(first_start),static_cast<long long>(first_end),
      ParallelExecutionOwner::kCommands,second_thread,
      static_cast<long long>(second_start),static_cast<long long>(second_end));
}

struct HostGroupExecutionPeerV1 {
  execution_projection::AsyncPartitionStorageOwnerV1& storage;
  gateway_sim::AsyncSimulatedGatewayV1& gateway;
  execution_projection::PartitionStorageConfigV1& config;
  const execution_flow::DurableIngressSourceRegistry& registry;
  const execution_flow::DurableSourceManifestV1& manifest;
  runtime::InMemoryPartitionExecutorV1& executor;
  runtime::EventEnvelopeV1 source;
  std::span<const execution_projection::CausalSimulationCommandV1> commands;
  std::atomic<bool>& pause_requested;
  std::atomic<bool>& pause_observed;
  std::atomic<std::size_t>& gateway_handoffs;
  bool inject_execution_fault{},resume_fill{};
  std::atomic<bool>& defer_response;
};

void owner_group_cross_domain_flow(
    execution_projection::AsyncPartitionStorageOwnerV1& storage,
    gateway_sim::AsyncSimulatedGatewayV1& gateway,
    execution_projection::PartitionStorageConfigV1& config,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const execution_flow::DurableSourceManifestV1& manifest,
    std::span<const execution_projection::CausalSimulationCommandV1> commands,
    strategy_sim::StrategyQuoteEventLoopV1& strategy,
    const strategy_sim::NormalizedTopOfBookV1& quote,
    const std::filesystem::path& decision_path,const HostedStoragePause& pause,
    strategy_sim::StrategyQuoteEventLoopV1* cold_strategy=nullptr,
    bool measure_paused_load=false,HostGroupCrashCut* crash=nullptr,
    const HostGroupStrategyRestart* restart=nullptr,
    const HostGroupExecutionRecovery* execution_recovery=nullptr,
    std::atomic<bool>* pause_gateway_consumer=nullptr,
    HostGroupExecutionPeerV1* second_execution=nullptr) {
  using namespace execution_projection;
  using Status=runtime::TradingApplicationStatusV1;
  using Exit=runtime::TradingApplicationExitV1;
  using Submit=runtime::PartitionSubmitStatusV1;
  using Tick=runtime::EventLoopTickStatusV1;
  using Durability=strategy_sim::StrategyQuoteDurabilityV1;
  using Clock=std::chrono::steady_clock;
  std::optional<test::HostGroupLoad> load;
  if (cold_strategy) load.emplace();
  auto* const measurement=load ? &*load : nullptr;
  const runtime::EventEnvelopeV1 source{701,1,7,90,1,86,0,1};
  runtime::InMemoryPartitionExecutorV1 executor(1,7,20,1,2);
  struct ExecutionOwner {
    AsyncPartitionStorageOwnerV1& storage;
    gateway_sim::AsyncSimulatedGatewayV1& gateway;
    const PartitionStorageConfigV1& config;
    const execution_flow::DurableIngressSourceRegistry& registry;
    const execution_flow::DurableSourceManifestV1& manifest;
    runtime::InMemoryPartitionExecutorV1& executor;
    runtime::EventEnvelopeV1 source;
    std::span<const CausalSimulationCommandV1> commands;
    runtime::PartitionKeyV1 key{1,7};
    std::optional<trading_sim::PreallocatedRiskOmsV1> risk{};
    std::optional<AppliedIngressProjectionV1> projection{};
    std::optional<Grc2CommitGateV1> gate{};
    std::optional<OwnerCausalExecutionLoopV1> loop{};
    std::thread::id thread{};
    std::optional<Exit> exit{};
    std::optional<CausalSimulationUnresolvedV1> unresolved{};
    std::size_t completions{};
    std::uint64_t fill_lots{};
    std::chrono::steady_clock::time_point submitted_at{},completed_at{};
    bool expect_fault{},allow_reserved_on_drain{},use_recovered_source_cut{};
    std::atomic<bool> fill_completed{},producer_detached{},awaiting_producer{};
    std::atomic<bool> prepare_entered{},prepare_allowed{true};
    std::atomic<bool> stale_completed{};
    std::atomic<bool> recovery_ready{},recovered_route_permit{};
    bool resume_fill{},two_orders{};
    std::atomic<bool>* defer_response{};
    std::optional<gateway_sim::AsyncGatewayResponseV1> delayed_handoff{};
    std::atomic<bool> next_fill_completed{};
    runtime::EventEnvelopeV1 report_event{};
    bool observe_pending_storage{};
    std::atomic<bool> execution_pending{};
    std::atomic<bool> command_submitted{};
    std::atomic<bool> publication_snapshot{};
    std::atomic<std::int64_t> pending_position{},completed_position{};
    std::atomic<std::uint64_t> pending_reserved{},completed_reserved{};
    const std::atomic<bool>* publication_observed{};
    GroupOwnerTraceWindow* trace{};
    test::HostGroupLoad* load{};
    std::size_t round{};
  } execution{storage,gateway,config,registry,manifest,executor,source,commands};
  std::unique_ptr<ExecutionOwner> second;
  if (second_execution) {
    second.reset(new ExecutionOwner{
        second_execution->storage,second_execution->gateway,
        second_execution->config,second_execution->registry,second_execution->manifest,
        second_execution->executor,
        second_execution->source,second_execution->commands.first(1),{1,10}});
    second->two_orders=second_execution->resume_fill;
    if (second_execution->resume_fill) second->defer_response=&second_execution->defer_response;
    second->observe_pending_storage=true;
    second->expect_fault=second_execution->inject_execution_fault;
    second->publication_observed=&second_execution->pause_observed;
  }
  struct StrategyOwner {
    strategy_sim::StrategyQuoteEventLoopV1& loop;
    runtime::PartitionKeyV1 key;
    std::thread::id thread{};
    std::optional<Exit> exit{};
    std::optional<strategy_sim::StrategyQuoteUnresolvedV1> unresolved{};
    std::size_t completions{};
    std::uint64_t first_intent{};
    std::atomic<std::size_t> recorded{};
    std::atomic<bool> producer_detached{};
    GroupOwnerTraceWindow* trace{};
    strategy_sim::StrategyQuoteEventLoopV1* cold{};
    test::HostGroupLoad* load{};
    HostGroupCrashCut* crash{};
    std::size_t recovery_quote_count{};
    std::size_t round{};
    bool cold_drained{};
    bool peer_can_continue{};
  } peer{strategy,{quote.source.tenant,quote.source.partition}};
  execution.load=measurement;
  execution.observe_pending_storage=crash || restart;
  if (pause_gateway_consumer) {
    assert(measurement && measure_paused_load && config.route && config.route->continuation &&
           config.route->continuation->manifest);
    execution.publication_observed=&pause.observed;
  }
  peer.load=measurement;
  peer.crash=crash;
  peer.peer_can_continue=second_execution &&
      second_execution->inject_execution_fault;
  if (execution_recovery)
    peer.recovery_quote_count=group_recovery_quote_count(execution_recovery->retain_route_history);
  peer.cold=cold_strategy;

  std::optional<GroupOwnerTraceWindow> trace;
  if (const auto* selected=std::getenv("GTRADER_TRACE_HOST_GROUP_OWNER");
      !measurement && !crash && selected && std::getenv("GTRADER_TRACE_HOT_PATH")) {
    if (std::string_view(selected)=="execution") {
      execution.trace=&trace.emplace(TraceWindowKind::HostGroupExecution);
    } else {
      assert(std::string_view(selected)=="strategy");
      peer.trace=&trace.emplace(TraceWindowKind::HostGroupStrategy);
    }
  }

  runtime::TradingApplicationHostGroupV1 group;
  const auto execution_owner_callbacks=[&](ExecutionOwner& owner_context) {
    return runtime::TradingApplicationOwnerCallbacksV1{&owner_context,
      [](void* context,runtime::TradingApplicationHostV1& host) noexcept {
        auto& owner=*static_cast<ExecutionOwner*>(context);
        owner.thread=std::this_thread::get_id();
        const auto& binding=owner.config.binding;
        const auto& genesis=binding.ingress_genesis;
        owner.risk.emplace(1,2,3,3,5,1,2,1);
        preload_economic_route_state(*owner.risk,owner.two_orders ? 8 : 4);
        owner.projection.emplace(*owner.risk,genesis.stream,genesis.file);
        owner.gate.emplace(*owner.risk,*owner.projection,owner.storage,
                           binding,binding.predecessor);
        const auto initial_source=owner.use_recovered_source_cut ?
            std::optional<runtime::EventEnvelopeV1>{} :
            std::optional<runtime::EventEnvelopeV1>{owner.source};
        owner.loop.emplace(owner.executor,*owner.gate,owner.storage,owner.gateway,
                           *owner.projection,initial_source,owner.commands);
        const auto registered=owner.loop->register_with(host,{&owner,
            [](void* context) noexcept {
              auto& owner=*static_cast<ExecutionOwner*>(context);
              assert(owner.thread==std::this_thread::get_id());
              owner.prepare_entered.store(true,std::memory_order_release);
              owner.prepare_entered.notify_all();
              owner.prepare_allowed.wait(false,std::memory_order_acquire);
              const auto& binding=owner.config.binding;
              const auto& identity=binding.identity;
              const auto start_gateway=[&] {
                return owner.gateway.start()==gateway_sim::AsyncGatewayStartStatusV1::Ready &&
                       owner.gateway.bind_response_owner();
              };
              {
                trading_sim::AsyncRiskOmsJournalWorkerV1 grc1(owner.config.grc1_path,
                    {identity.partition,identity.epoch,identity.preload_fingerprint},2,2,4);
                trading_sim::CommitGateV1 old_gate(*owner.risk,
                    trading_sim::make_grc1_worker_port(grc1),identity.partition,identity.epoch);
                if (owner.config.mode==PartitionStorageOpenModeV1::RecoverExisting) {
                  CausalRecoveryV1 recovery(*owner.risk,old_gate,grc1,owner.storage,
                      *owner.projection,*owner.gate,binding,owner.config.route->gro2_path,
                      owner.registry,owner.manifest);
                  if (!start_gateway() ||
                      recovery.recover()!=CausalRecoveryStatusV1::Ready) return false;
                  owner.recovered_route_permit.store(
                      recovery.recovered_route_permit(1).has_value(),std::memory_order_release);
                  if (owner.resume_fill) {
                    const auto permit=recovery.recovered_route_permit(1);
                    const auto& command=owner.commands.front();
                    if (!permit || owner.risk->reserved_lots({1,10,99})!=4 ||
                        owner.risk->position_lots(1,10,99)!=0) return false;
                    // Only the original Gateway observed this route. A restart
                    // can compare persisted Unknown, never publish a second claim.
                    if (owner.storage.try_submit_route_claim(command.plan_id,*permit,
                          command.candidate_index,command.venue_session_id)!=
                        PartitionStorageSubmitStatusV1::Accepted) return false;
                    const auto claim=wait_for<PartitionStorageCompletionV1>(
                        [&] { return owner.storage.try_poll(); });
                    const auto& response=owner.delayed_handoff;
                    if (!claim || claim->status!=PartitionStorageCompletionStatusV1::RouteAlreadyUnknown ||
                        owner.gateway.try_poll() || !response ||
                        response->plan.risk_token!=permit->admission().token ||
                        response->plan.plan_id!=command.plan_id) return false;
                    const auto fill=gateway_sim::SimulatedGatewayV1::fill(response->plan,
                        binding.ingress_genesis.stream,2,command.fill_event_id,
                        command.execution_id,command.venue_session_id,
                        command.fill_lots,command.fill_price_ticks);
                    if (!fill || !owner.loop->accept_recovered_trade(owner.report_event,*fill,*permit) ||
                        owner.loop->accept_recovered_trade(owner.report_event,*fill,*permit))
                      return false;
                  }
                  owner.recovery_ready.store(true,std::memory_order_release);
                  return true;
                }
                assert(grc1.start()==trading_sim::Grc1WorkerStartStatusV1::Ready &&
                       grc1.bind_owner());
                assert(old_gate.initialize()==trading_sim::CommitGateInitStatusV1::Ready &&
                       old_gate.freeze_for_causal()==binding.predecessor);
              }
              if (!start_gateway()) {
                std::fprintf(stderr,"Execution gateway prepare failed partition=%llu\n",
                    static_cast<unsigned long long>(owner.source.partition_key));
                return false;
              }
              const auto storage_status=owner.storage.start();
              if (storage_status!=PartitionStorageStartStatusV1::Ready) {
                std::fprintf(stderr,"Execution storage prepare failed partition=%llu status=%u\n",
                    static_cast<unsigned long long>(owner.source.partition_key),
                    static_cast<unsigned>(storage_status));
                return false;
              }
              if (!owner.storage.bind_owner()) return false;
              const auto gate_status=owner.gate->initialize();
              if (gate_status!=Grc2GateInitStatusV1::Ready)
                std::fprintf(stderr,"Execution gate prepare failed partition=%llu status=%u\n",
                    static_cast<unsigned long long>(owner.source.partition_key),
                    static_cast<unsigned>(gate_status));
              return gate_status==Grc2GateInitStatusV1::Ready;
            },
            [](void* context) noexcept {
              auto& owner=*static_cast<ExecutionOwner*>(context);
              assert(owner.thread==std::this_thread::get_id());
              const bool detached=owner.producer_detached.load(std::memory_order_acquire);
              if (!detached)
                owner.awaiting_producer.store(true,std::memory_order_release);
              return detached;
            },
            [](void* context,Exit exit,
               std::optional<CausalSimulationUnresolvedV1> unresolved) noexcept {
              auto& owner=*static_cast<ExecutionOwner*>(context);
              assert(owner.thread==std::this_thread::get_id());
              owner.exit=exit;
              owner.unresolved=unresolved;
              if (exit==Exit::Faulted && owner.expect_fault && owner.two_orders) {
                owner.delayed_handoff=owner.gateway.try_poll();
                assert(owner.delayed_handoff && !owner.gateway.try_poll() &&
                       unresolved && unresolved->stage==CausalSimulationStageV1::WaitGateway);
              }
              if (exit==Exit::Drained && owner.allow_reserved_on_drain) {
                assert(owner.risk->position_lots(1,10,99)==0 &&
                       owner.risk->reserved_lots({1,10,99})==4 &&
                       owner.risk->order_view(1,902)->executed==0);
              } else if (exit==Exit::Drained && !owner.expect_fault) {
                const auto& risk=*owner.risk;
                assert(risk.position_lots(1,10,99)==(owner.two_orders ? 8 : 4) &&
                       risk.reserved_lots({1,10,99})==0 &&
                       risk.order_view(1,902)->executed==4 &&
                       risk.order_view(1,903)->executed==(owner.two_orders ? 4 : 0));
              }
            },std::chrono::seconds(5)});
        if (registered!=Status::Ok)
          std::fprintf(stderr,"Execution loop registration failed partition=%llu status=%u\n",
              static_cast<unsigned long long>(owner.source.partition_key),
              static_cast<unsigned>(registered));
        return registered;
      },
      [](void* context,std::span<const runtime::PartitionVisitV1> visits) noexcept {
        auto& owner=*static_cast<ExecutionOwner*>(context);
        assert(runtime::HotPathIoScopeV1::active() &&
               owner.thread==std::this_thread::get_id());
        assert(visits.size()==1 && visits[0].key==owner.key);
        if (visits[0].tick.status==Tick::Faulted) {
          assert(owner.expect_fault);
          if (owner.defer_response) owner.defer_response->store(false,std::memory_order_release);
          return;
        }
        if (owner.trace) owner.trace->observe_visit();
        if (owner.load) {
          owner.load->execution.visit(visits[0],++owner.round);
          if (visits[0].tick.command==runtime::PartitionDrainStatusV1::Backpressure &&
              !owner.load->execution_backpressured.load(std::memory_order_relaxed) &&
              (!owner.publication_observed ||
               owner.publication_observed->load(std::memory_order_acquire))) {
            if (owner.publication_observed) {
              const auto cut=owner.projection->applied_cut();
              assert(cut && cut->source.prefix.sequence==1 &&
                     owner.loop->completed_commands()==0 &&
                     owner.risk->position_lots(1,10,99)==0 &&
                     owner.risk->reserved_lots({1,10,99})==4 &&
                     owner.gateway.claim_queue().pending()==0);
            }
            owner.load->execution_backpressured.store(true,std::memory_order_release);
          }
        }
        const auto count=owner.loop->completed_commands();
        if (owner.observe_pending_storage && count==1 && owner.gate->pending())
          owner.execution_pending.store(true,std::memory_order_release);
        if (owner.observe_pending_storage && owner.gate->pending()) {
          owner.pending_position.store(owner.risk->position_lots(1,10,99).value_or(0),
                                       std::memory_order_relaxed);
          owner.pending_reserved.store(owner.risk->reserved_lots({1,10,99}).value_or(0),
                                       std::memory_order_relaxed);
          owner.execution_pending.store(true,std::memory_order_release);
        }
        if (owner.publication_observed &&
            owner.publication_observed->load(std::memory_order_acquire)) {
          owner.pending_position.store(owner.risk->position_lots(1,10,99).value_or(0),
                                       std::memory_order_relaxed);
          owner.pending_reserved.store(owner.risk->reserved_lots({1,10,99}).value_or(0),
                                       std::memory_order_relaxed);
          owner.execution_pending.store(true,std::memory_order_release);
          // A pending command can precede reservation. Publish only after
          // this owner observes the gateway pause and samples its risk state.
          if (owner.command_submitted.load(std::memory_order_acquire))
            owner.publication_snapshot.store(true,std::memory_order_release);
        }
        if (count==owner.completions) return;
        assert(count==owner.completions+1 && count<=owner.commands.size());
        owner.completions=count;
        owner.completed_at=std::chrono::steady_clock::now();
        const auto& completion=owner.loop->last_completion();
        assert(completion && completion->event_id==(owner.resume_fill && count==1 ? owner.report_event.event_id :
               owner.commands[count-1].event.event_id) &&
               !completion->replayed);
        if (count==1 || owner.resume_fill) {
          // A recovered report applies ingress without resubmitting the risk command.
          if (!owner.resume_fill || count>1)
            assert(completion->business.status==trading_sim::RiskOmsStatusV1::Applied);
          assert(completion->fill && completion->fill->execution_id==
                     owner.commands[count-1].execution_id &&
                 completion->fill->envelope.producer_sequence==count+1 &&
                 completion->projection && completion->projection->cut &&
                 completion->projection->status==ApplyIngressStatusV1::Applied &&
                 completion->projection->cut->source.prefix.sequence==count+1);
          owner.fill_lots=completion->fill->quantity_lots;
          owner.completed_position.store(owner.risk->position_lots(1,10,99).value_or(0),
                                          std::memory_order_relaxed);
          owner.completed_reserved.store(owner.risk->reserved_lots({1,10,99}).value_or(0),
                                          std::memory_order_relaxed);
          (count==1 ? owner.fill_completed : owner.next_fill_completed).store(
              true,std::memory_order_release);
        } else {
          assert(completion->business.status==trading_sim::RiskOmsStatusV1::StaleRevision &&
                 !completion->fill && !completion->projection);
          owner.stale_completed.store(true,std::memory_order_release);
        }
        if (owner.load) owner.load->execution.complete(count);
      },
      [](void* context) noexcept {
        auto& owner=*static_cast<ExecutionOwner*>(context);
        assert(owner.thread==std::this_thread::get_id());
        owner.loop.reset();
        owner.gate.reset();
        owner.projection.reset();
        owner.risk.reset();
      }};
  };
  const auto register_execution_owner=[&](ExecutionOwner& owner_context) {
    return group.add_owner(1,execution_owner_callbacks(owner_context));
  };
  assert(register_execution_owner(execution)==Status::Ok);
  if (second) assert(register_execution_owner(*second)==Status::Ok);
  assert(group.add_owner(1,{&peer,
      [](void* context,runtime::TradingApplicationHostV1& host) noexcept {
        auto& owner=*static_cast<StrategyOwner*>(context);
        owner.thread=std::this_thread::get_id();
        const auto quiesced=[](void* context) noexcept {
          return static_cast<StrategyOwner*>(context)->producer_detached.load(
              std::memory_order_acquire);
        };
        const auto registered=owner.loop.register_with(host,{&owner,quiesced,
            [](void* context,Exit exit,
               std::optional<strategy_sim::StrategyQuoteUnresolvedV1> unresolved) noexcept {
              auto& owner=*static_cast<StrategyOwner*>(context);
              assert(owner.thread==std::this_thread::get_id());
              owner.exit=exit;
              owner.unresolved=unresolved;
            }});
        if (registered!=Status::Ok || !owner.cold) return registered;
        return owner.cold->register_with(host,{&owner,quiesced,
            [](void* context,Exit exit,
               std::optional<strategy_sim::StrategyQuoteUnresolvedV1> unresolved) noexcept {
              auto& owner=*static_cast<StrategyOwner*>(context);
              assert(owner.thread==std::this_thread::get_id());
              owner.cold_drained=exit==Exit::Drained && !unresolved;
            }});
      },
      [](void* context,std::span<const runtime::PartitionVisitV1> visits) noexcept {
        auto& owner=*static_cast<StrategyOwner*>(context);
        assert(runtime::HotPathIoScopeV1::active() &&
               owner.thread==std::this_thread::get_id());
        assert(visits.size()==1);
        if (owner.load) {
          const bool hot=visits[0].key==owner.key;
          assert((hot || visits[0].key==(runtime::PartitionKeyV1{owner.key.tenant,9})) &&
                 visits[0].tick.status!=Tick::Faulted);
          auto& stats=hot ? owner.load->hot : owner.load->cold;
          auto& strategy=hot ? owner.loop : *owner.cold;
          stats.visit(visits[0],++owner.round);
          if (const auto done=strategy.try_take()) {
            assert(done->durability==Durability::Recorded &&
                   done->quote_sequence==done->submission_id);
            stats.complete(done->submission_id);
          }
          return;
        }
        assert(visits[0].key==owner.key);
        if (owner.trace) owner.trace->observe_visit();
        if (const auto done=owner.loop.try_take()) {
          assert(done->submission_id==++owner.completions &&
                 done->quote_sequence==owner.completions);
          if (owner.completions==1) {
            assert(done->durability==Durability::Recorded && done->decision.intent);
            owner.first_intent=done->decision.intent->intent_id;
            owner.recorded.store(1,std::memory_order_release);
          } else if (owner.crash) {
            assert(owner.completions<=owner.crash->quote_records_before_crash &&
                   done->durability==Durability::Recorded);
            owner.recorded.store(owner.completions,std::memory_order_release);
            if (owner.completions==owner.crash->quote_records_before_crash)
              owner.crash->quote_load_recorded.store(true,std::memory_order_release);
          } else if (owner.recovery_quote_count) {
            assert(owner.completions<=owner.recovery_quote_count && done->durability==Durability::Recorded);
            owner.recorded.store(owner.completions,std::memory_order_release);
          } else if (owner.peer_can_continue) {
            assert(owner.completions==2 && done->durability==Durability::Recorded &&
                   done->decision.intent);
            owner.recorded.store(owner.completions,std::memory_order_release);
          } else {
            assert(owner.completions==2 && done->durability==Durability::Unresolved &&
                   done->decision.reason==strategy_sim::QuoteDecisionReasonV1::JournalUnavailable);
          }
        }
      }})==Status::Ok);

  const auto await=[](const std::atomic<bool>& flag) {
    assert(wait_for<bool>([&]() -> std::optional<bool> {
      if (flag.load(std::memory_order_acquire)) return true;
      return {};
    }));
  };
  assert(!group.accepting_submissions());
  const auto started=group.start();
  if (started!=Status::Ok) {
    std::fprintf(stderr,"owner group start failed status=%u owners=%u\n",
        static_cast<unsigned>(started),second ? 3U : 2U);
    if (const auto snapshot=group.snapshot())
      for (std::size_t i=0;i<snapshot->owner_count;++i)
        std::fprintf(stderr,"owner[%zu] configured=%u prepared=%u result=%u stage=%u\n",
            i,static_cast<unsigned>(snapshot->owners[i].configured),
            static_cast<unsigned>(snapshot->owners[i].prepared),
            static_cast<unsigned>(snapshot->owners[i].result),
            static_cast<unsigned>(snapshot->owners[i].stage));
  }
  assert(started==Status::Ok && group.accepting_submissions());
  const auto execution_ticket=group.owner_submission_ticket(0);
  const auto second_ticket=second ? group.owner_submission_ticket(1) : std::nullopt;
  const auto original_ticket=group.owner_submission_ticket(second ? 2 : 1);
  assert(execution_ticket && original_ticket);
  if (second) assert(second_ticket && second->thread!=execution.thread &&
                     second->thread!=peer.thread && second->thread!=std::this_thread::get_id());
  assert(execution.thread!=peer.thread && execution.thread!=std::this_thread::get_id() &&
         peer.thread!=std::this_thread::get_id());
  assert(with_group_submission(group,*execution_ticket,[&] { return executor.bind_producer(); }));
  if (second)
    assert(with_group_submission(group,*second_ticket,[&] {
      return second->executor.bind_producer();
    }));
  assert(with_group_submission(group,*original_ticket,[&] { return strategy.bind_producer(); }));
  const auto submit_execution=[&](const auto& command) {
    return with_group_submission(group,*execution_ticket,[&] {
      return execution.loop->try_submit(command.event);
    });
  };
  const auto submit_second_execution=[&](const auto& command) {
    assert(second && second_ticket);
    return with_group_submission(group,*second_ticket,[&] {
      return second->loop->try_submit(command.event);
    });
  };
  const auto submit_quote=[&](const auto& next,auto now) {
    return with_group_submission(group,*original_ticket,[&] { return strategy.try_submit(next,now); });
  };
  if (second) {
    std::filesystem::path displaced_decision;
    assert(second_execution->commands.size()==(second_execution->resume_fill ? 2U : 1U) && commands.size()==2 &&
           config.grc2_path!=second_execution->config.grc2_path &&
           config.grc1_path!=second_execution->config.grc1_path &&
           config.route->gro2_path!=second_execution->config.route->gro2_path &&
           config.route->decision_path!=second_execution->config.route->decision_path &&
           config.ingress_path!=second_execution->config.ingress_path &&
           commands.front().plan_id!=second_execution->commands.front().plan_id &&
           manifest.required().size()==1 &&
           second_execution->manifest.required().size()==1 &&
           manifest.file_identity()!=second_execution->manifest.file_identity());
    assert(submit_quote(quote,105)==Submit::Accepted);
    assert(wait_for<bool>([&]() -> std::optional<bool> {
      if (peer.recorded.load(std::memory_order_acquire)==1) return true;
      return {};
    }));
    if (second_execution->inject_execution_fault && !second_execution->resume_fill) {
      // The GRC2 command commits before GRO2 verifies its durable QD source.
      // Removing only this partition's QD pathname faults route preparation
      // while leaving the sibling chain and the recovery authority untouched.
      displaced_decision=second_execution->config.route->decision_path;
      displaced_decision+=".dual-fault-displaced";
      assert(!std::filesystem::exists(displaced_decision));
      std::filesystem::rename(second_execution->config.route->decision_path,
                              displaced_decision);
    } else if (!second_execution->inject_execution_fault) {
      second_execution->pause_requested.store(true,std::memory_order_release);
    }
    const auto submit_healthy_order=[&] {
      execution.submitted_at=Clock::now();
      assert(submit_execution(commands.front())==Submit::Accepted);
    };
    if (!second_execution->inject_execution_fault) submit_healthy_order();
    second->submitted_at=Clock::now();
    assert(submit_second_execution(second_execution->commands.front())==Submit::Accepted);
    second->command_submitted.store(true,std::memory_order_release);
    if (!second_execution->inject_execution_fault)
      await(second_execution->pause_observed);
    if (second_execution->inject_execution_fault) {
      if (second_execution->resume_fill) {
        // Shutdown consumes the published claim while the response is still
        // unavailable to the old owner. Recovery receives that response only.
        assert(wait_for<bool>([&]() -> std::optional<bool> {
          if (second_execution->gateway.claim_queue().pending()==1) return true;
          return std::nullopt;
        }));
        second_execution->gateway.stop();
      }
      assert(wait_for<bool>([&]() -> std::optional<bool> {
        if (group.owner_has_faulted_partition(1)==true) return true;
        return std::nullopt;
      }));
      assert(!execution.fill_completed.load(std::memory_order_acquire) &&
             second_execution->gateway.claim_queue().pending()==0 &&
             second_execution->gateway_handoffs.load(std::memory_order_acquire)==
                 (second_execution->resume_fill ? 1U : 0U) &&
             second->completed_position.load(std::memory_order_relaxed)==0);
      second->producer_detached.store(true,std::memory_order_release);
      assert(group.request_owner_stop(1)==Status::Ok);
      assert(wait_for<Status>([&]() -> std::optional<Status> {
        const auto status=group.finish_owner(1);
        return status==Status::Pending ? std::nullopt : std::optional{status};
      })==Status::PartitionFaulted);
      assert(group.owner_result(1)==Status::PartitionFaulted &&
             group.owner_accepting_submissions(0) &&
             group.owner_accepting_submissions(2) && second->exit==Exit::Faulted);
      second_execution->storage.stop();
      second_execution->gateway.stop();
      if (!second_execution->resume_fill)
        std::filesystem::rename(displaced_decision,
                                second_execution->config.route->decision_path);
      auto recovered_config=second_execution->config;
      recovered_config.mode=PartitionStorageOpenModeV1::RecoverExisting;
      recovered_config.hooks={};
      ems::GatewayClaimQueueV1 recovered_claims(1);
      recovered_config.route->gateway_queue=&recovered_claims;
      AsyncPartitionStorageOwnerV1 recovered_storage(
          recovered_config,second_execution->registry,second_execution->manifest);
      std::atomic<std::size_t> recovered_handoffs{};
      const gateway_sim::AsyncGatewayTraceHookV1 count_recovered_handoffs{
          nullptr,[](void* context,bool consumed) noexcept {
            if (consumed)
              static_cast<std::atomic<std::size_t>*>(context)->fetch_add(
                  1,std::memory_order_release);
          },&recovered_handoffs};
      gateway_sim::AsyncSimulatedGatewayV1 recovered_gateway(
          recovered_claims,1,nullptr,nullptr,nullptr,31,count_recovered_handoffs);
      runtime::InMemoryPartitionExecutorV1 recovered_executor(1,10,20,second_execution->resume_fill ? 2 : 1,2);
      ExecutionOwner recovered_owner{recovered_storage,recovered_gateway,recovered_config,
          second_execution->registry,second_execution->manifest,recovered_executor,
          second->source,second_execution->commands,{1,10}};
      recovered_owner.two_orders=second_execution->resume_fill;
      recovered_owner.resume_fill=second_execution->resume_fill;
      recovered_owner.delayed_handoff=second->delayed_handoff;
      recovered_owner.report_event={404,1,10,20,2,87,1702,1};
      recovered_owner.allow_reserved_on_drain=!recovered_owner.resume_fill;
      recovered_owner.use_recovered_source_cut=true;
      recovered_owner.prepare_allowed.store(false,std::memory_order_relaxed);
      assert(group.request_owner_restart(1,execution_owner_callbacks(recovered_owner))==Status::Ok);
      assert(wait_for<bool>([&]() -> std::optional<bool> {
        if (recovered_owner.prepare_entered.load(std::memory_order_acquire)) return true;
        return {};
      }));
      const auto old_second_ticket=*second_ticket;
      assert(group.finish_owner_restart(1)==Status::Pending &&
             !group.owner_submission_ticket(1) &&
             !group.try_begin_submission(old_second_ticket) &&
             group.try_begin_submission(*execution_ticket));
      submit_healthy_order();
      await(execution.fill_completed);
      assert(execution.completed_position.load()==4 &&
             execution.completed_reserved.load()==0 &&
             execution.gateway.claim_queue().pending()==0 &&
             !recovered_owner.prepare_allowed.load() &&
             group.finish_owner_restart(1)==Status::Pending);
      assert(with_group_submission(group,*execution_ticket,[&] {
        return execution.loop->try_submit(commands.back().event);
      })==Submit::Accepted);
      assert(wait_for<bool>([&]() -> std::optional<bool> {
        if (execution.stale_completed.load(std::memory_order_acquire)) return true;
        return {};
      }));
      auto next_peer_quote=quote;
      ++next_peer_quote.sequence;
      ++next_peer_quote.exchange_time_ns;
      ++next_peer_quote.receive_time_ns;
      assert(submit_quote(next_peer_quote,106)==Submit::Accepted);
      assert(wait_for<bool>([&]() -> std::optional<bool> {
        if (peer.recorded.load(std::memory_order_acquire)==2) return true;
        return {};
      }));
      recovered_owner.prepare_allowed.store(true,std::memory_order_release);
      recovered_owner.prepare_allowed.notify_one();
      const auto restarted=wait_for<Status>([&]() -> std::optional<Status> {
        const auto status=group.finish_owner_restart(1);
        return status==Status::Pending ? std::nullopt : std::optional{status};
      });
      assert(restarted==Status::Ok && group.owner_accepting_submissions(0) &&
             group.owner_accepting_submissions(2));
      const auto recovered_ticket=group.owner_submission_ticket(1);
      assert(recovered_ticket && group.owner_accepting_submissions(*recovered_ticket) &&
             !group.try_begin_submission(old_second_ticket) &&
             with_group_submission(group,*recovered_ticket,[&] {
               return recovered_executor.bind_producer();
             }));
      assert(recovered_owner.recovery_ready.load(std::memory_order_acquire) &&
             recovered_owner.recovered_route_permit.load(std::memory_order_acquire) &&
             recovered_owner.risk && recovered_owner.loop &&
             recovered_handoffs.load(std::memory_order_acquire)==0 &&
             recovered_claims.pending()==0 &&
             recovered_storage.unresolved().empty());
      if (recovered_owner.resume_fill) {
        assert(with_group_submission(group,*recovered_ticket,[&] {
          return recovered_owner.loop->try_submit(recovered_owner.report_event);
        })==Submit::Accepted);
        await(recovered_owner.fill_completed);
        assert(recovered_owner.completed_position.load()==4 &&
               recovered_owner.completed_reserved.load()==0);
        // Only the new generation may submit the independent order.
        assert(!group.try_begin_submission(old_second_ticket));
        assert(with_group_submission(group,*recovered_ticket,[&] {
          return recovered_owner.loop->try_submit(recovered_owner.commands.back().event);
        })==Submit::Accepted);
        await(recovered_owner.next_fill_completed);
        assert(recovered_owner.completed_position.load()==8 &&
               recovered_owner.completed_reserved.load()==0);
      }
      execution.producer_detached.store(true,std::memory_order_release);
      recovered_owner.producer_detached.store(true,std::memory_order_release);
      peer.producer_detached.store(true,std::memory_order_release);
      assert(group.request_stop()==Status::Ok);
      const auto stopped=wait_for<Status>([&]() -> std::optional<Status> {
        const auto status=group.finish();
        return status==Status::Pending ? std::nullopt : std::optional{status};
      });
      assert(stopped==Status::PartitionFaulted && group.owner_result(0)==Status::Ok &&
             group.owner_result(1)==Status::Ok && group.owner_result(2)==Status::Ok &&
             execution.exit==Exit::Drained && recovered_owner.exit==Exit::Drained &&
             peer.exit==Exit::Drained && storage.unresolved().empty() &&
             recovered_owner.completions==(recovered_owner.resume_fill ? 2U : 0U) &&
             recovered_handoffs.load()==(recovered_owner.resume_fill ? 1U : 0U) &&
             recovered_claims.pending()==0 &&
             recovered_storage.unresolved().empty() &&
             execution.completed_position.load(std::memory_order_relaxed)==4 &&
             execution.completions==2 && peer.completions==2);
      return;
    }
    await(execution.fill_completed);
    await(second->publication_snapshot);
    const auto pending_position=second->pending_position.load(std::memory_order_relaxed);
    const auto pending_reserved=second->pending_reserved.load(std::memory_order_relaxed);
    const auto completed_position=second->completed_position.load(std::memory_order_relaxed);
    const auto second_gateway_pending=second_execution->gateway.claim_queue().pending();
    const auto first_completed_position=execution.completed_position.load(std::memory_order_relaxed);
    const auto first_completed_reserved=execution.completed_reserved.load(std::memory_order_relaxed);
    if (pending_position!=0 || pending_reserved!=4 || completed_position!=0 ||
        second_gateway_pending!=0 || first_completed_position!=4 || first_completed_reserved!=0)
      std::fprintf(stderr,
          "dual Execution pause snapshot mismatch: pending_position=%lld "
          "pending_reserved=%llu completed_position=%lld second_gateway_pending=%zu "
          "first_completed_position=%lld first_completed_reserved=%llu\n",
          static_cast<long long>(pending_position),
          static_cast<unsigned long long>(pending_reserved),
          static_cast<long long>(completed_position),second_gateway_pending,
          static_cast<long long>(first_completed_position),
          static_cast<unsigned long long>(first_completed_reserved));
    assert(pending_position==0 && pending_reserved==4 && completed_position==0 &&
           second_gateway_pending==0 && first_completed_position==4 &&
           first_completed_reserved==0);
    second_execution->pause_requested.store(false,std::memory_order_release);
    await(second->fill_completed);
    const auto first_end=std::chrono::duration_cast<std::chrono::nanoseconds>(
        execution.completed_at.time_since_epoch()).count();
    const auto second_end=std::chrono::duration_cast<std::chrono::nanoseconds>(
        second->completed_at.time_since_epoch()).count();
    const auto first_begin=std::chrono::duration_cast<std::chrono::nanoseconds>(
        execution.submitted_at.time_since_epoch()).count();
    const auto second_begin=std::chrono::duration_cast<std::chrono::nanoseconds>(
        second->submitted_at.time_since_epoch()).count();
    const auto overlap=std::min(first_end,second_end)-
        std::max(first_begin,second_begin);
    assert(overlap>0 && second->completed_position.load(std::memory_order_relaxed)==4 &&
           second->completed_reserved.load(std::memory_order_relaxed)==0 &&
           execution.completed_position.load(std::memory_order_relaxed)==4 &&
           execution.completed_reserved.load(std::memory_order_relaxed)==0 &&
           execution.thread!=second->thread &&
           config.binding.identity.partition==7 &&
           second_execution->config.binding.identity.partition==10);
    execution.producer_detached.store(true,std::memory_order_release);
    second->producer_detached.store(true,std::memory_order_release);
    peer.producer_detached.store(true,std::memory_order_release);
    assert(group.request_stop()==Status::Ok);
    const auto stopped=wait_for<Status>([&]() -> std::optional<Status> {
      const auto status=group.finish();
      if (status==Status::Pending) return {};
      return status;
    });
    assert(stopped==Status::Ok && group.owner_result(0)==Status::Ok &&
           group.owner_result(1)==Status::Ok && group.owner_result(2)==Status::Ok &&
           execution.exit==Exit::Drained && second->exit==Exit::Drained &&
           peer.exit==Exit::Drained && storage.unresolved().empty() &&
           second_execution->storage.unresolved().empty() &&
           second_execution->gateway.claim_queue().pending()==0 &&
           second_execution->gateway_handoffs.load(std::memory_order_acquire)==1);
    const auto first_thread=std::hash<std::thread::id>{}(execution.thread);
    const auto second_thread=std::hash<std::thread::id>{}(second->thread);
    assert(first_thread!=second_thread);
    std::printf("{\"dual_execution_owners\":2,\"same_host_group\":true,"
                "\"window_overlap_ns\":%lld,\"partition_7_position\":%llu,"
                "\"partition_10_position\":%llu,\"slow_partition_reserved_while_pending\":4,"
                "\"partition_7_window_ns\":[%lld,%lld],\"partition_7_thread\":%zu,"
                "\"partition_10_window_ns\":[%lld,%lld],\"partition_10_thread\":%zu}\n",
        static_cast<long long>(overlap),
        static_cast<unsigned long long>(execution.completed_position.load()),
        static_cast<unsigned long long>(second->completed_position.load()),
        static_cast<long long>(first_begin),static_cast<long long>(first_end),first_thread,
        static_cast<long long>(second_begin),static_cast<long long>(second_end),second_thread);
    return;
  }
  if (load) {
    assert(with_group_submission(group,*original_ticket,[&] { return cold_strategy->bind_producer(); }));
    if (measure_paused_load) {
      pause.requested.store(true,std::memory_order_release);
      if (!pause_gateway_consumer) await(pause.observed);
    }
    auto pause_started=Clock::now();
    while (!load->execution.submitted_all()) {
      assert(load->execution.offer([&](std::size_t index) {
        return submit_execution(commands[index]);
      },[&] { return executor.pending(); }));
    }
    std::filesystem::path paused_segment;
    std::vector<char> retained_unknown;
    std::filesystem::path paused_cut_store;
    std::vector<char> retained_cut;
    if (pause_gateway_consumer) {
      await(pause.observed);
      pause_started=Clock::now();
      // The fixture starts with an empty one-frame active segment.
      // Ready fills it and Unknown is written to the first successor.
      paused_segment=ems::gro2_continuation_path_v1(config.route->gro2_path,1);
      paused_cut_store=ems::gro2_manifest_cut_path_v1(
          config.route->continuation->manifest->path,1);
      retained_unknown=read_fixture_bytes(paused_segment);
      retained_cut=read_fixture_bytes(paused_cut_store);
      const auto unknown=ems::decode_gro2({
          reinterpret_cast<const std::uint8_t*>(retained_unknown.data()),
          retained_unknown.size()});
      assert(retained_unknown.size()==ems::Gro2FrameV1{}.size() &&
             unknown && unknown->kind==ems::Gro2KindV1::Unknown &&
             unknown->fields[0]==commands.front().plan_id &&
             gateway.claim_queue().pending()==0);
    }
    if (measure_paused_load) await(load->execution_backpressured);

    const auto offer_quote=[&](test::HostGroupLoadPartition& stats,
        strategy_sim::StrategyQuoteEventLoopV1& strategy,unsigned partition) {
      return stats.offer([&](std::size_t index) {
        auto next=quote;
        next.source.partition=partition;
        next.sequence+=index;
        next.exchange_time_ns+=index;
        next.receive_time_ns+=index;
        return with_group_submission(group,*original_ticket,[&] {
          return strategy.try_submit(next,105+index);
        });
      },[&] { return strategy.pending_commands(); });
    };
    auto& hot=load->hot;
    auto& cold=load->cold;
    constexpr auto spacing=test::HostGroupLoad::kHotCount/test::HostGroupLoad::kColdCount;
    assert(wait_for<bool>([&]() -> std::optional<bool> {
      const auto next_hot_limit=(cold.submitted()+1)*spacing;
      while (!hot.submitted_all() && hot.submitted()<next_hot_limit &&
             offer_quote(hot,strategy,8)) {}
      if (!cold.submitted_all() && cold.submitted()<hot.submitted()/spacing)
        (void)offer_quote(cold,*cold_strategy,9);
      if (hot.completed_all() && cold.completed_all()) return true;
      return {};
    }));
    const auto paused_strategy_completions=measure_paused_load ? hot.completed()+cold.completed() : 0;
    long long pause_ns{};
    if (measure_paused_load) {
      assert(load->execution.completed()==0 && pause.observed.load(std::memory_order_acquire));
      if (pause_gateway_consumer) {
        assert(retained_unknown==read_fixture_bytes(paused_segment) &&
               gateway.claim_queue().pending()==0);
        pause_gateway_consumer->store(false,std::memory_order_release);
      }
      pause_ns=std::chrono::duration_cast<std::chrono::nanoseconds>(
          Clock::now()-pause_started).count();
      pause.requested.store(false,std::memory_order_release);
    }
    peer.producer_detached.store(true,std::memory_order_release);
    execution.producer_detached.store(true,std::memory_order_release);
    assert(group.request_stop()==Status::Ok);
    const auto finished=wait_for<Status>([&]() -> std::optional<Status> {
      const auto status=group.finish();
      if (status==Status::Pending) return {};
      return status;
    });
    assert(finished==Status::Ok && group.owner_result(0)==Status::Ok &&
           group.owner_result(1)==Status::Ok && execution.exit==Exit::Drained &&
           load->execution.completed_all() && !execution.unresolved &&
           !execution.loop && storage.unresolved().empty() &&
           peer.exit==Exit::Drained && !peer.unresolved && peer.cold_drained);
    // Recovery subsequently verifies this cut store and its Unknown frame.
    // Equality ties that verified state to the bytes observed during the pause.
    if (pause_gateway_consumer) assert(retained_cut==read_fixture_bytes(paused_cut_store));
    const auto hot_overlap=hot.overlapping_commands(load->execution);
    const auto cold_overlap=cold.overlapping_commands(load->execution);
    assert(!measure_paused_load ||
           (hot_overlap==test::HostGroupLoad::kHotCount &&
            cold_overlap==test::HostGroupLoad::kColdCount));
    const auto last=std::max({load->execution.last_completion(),hot.last_completion(),
                             cold.last_completion()});
    const auto window_start=std::chrono::duration_cast<std::chrono::nanoseconds>(
        load->execution.first_submission().time_since_epoch()).count();
    const auto window_end=std::chrono::duration_cast<std::chrono::nanoseconds>(
        last.time_since_epoch()).count();
    const auto active_ns=std::chrono::duration_cast<std::chrono::nanoseconds>(
        last-load->execution.first_submission()).count();
    std::printf("{\"group_window_start_ns\":%lld,\"group_window_end_ns\":%lld,"
                "\"group_elapsed_ns\":%lld,\"execution_pause_ns\":%lld,"
                "\"execution_fill_lots\":%llu,"
                "\"strategy_completed_while_paused\":%zu,"
                "\"strategy_overlapping_execution\":[%zu,%zu],\"partitions\":[",
        static_cast<long long>(window_start),static_cast<long long>(window_end),
        static_cast<long long>(active_ns),pause_ns,
        static_cast<unsigned long long>(execution.fill_lots),
        paused_strategy_completions,hot_overlap,cold_overlap);
    load->execution.print();
    std::printf(",");
    hot.print();
    std::printf(",");
    cold.print();
    std::printf("]}\n");
    return;
  }
  if (peer.trace) peer.trace->arm();
  assert(submit_quote(quote,105)==Submit::Accepted);
  const auto await_quote=[&](std::uint64_t sequence) {
    assert(wait_for<bool>([&]() -> std::optional<bool> {
      if (peer.recorded.load(std::memory_order_acquire)==sequence) return true;
      return {};
    }));
  };
  await_quote(quote.sequence);

  auto next_quote=quote;
  ++next_quote.sequence;
  ++next_quote.exchange_time_ns;
  ++next_quote.receive_time_ns;
  if (crash) {
    if (crash->rotation_crash) {
      assert(submit_execution(commands.front())==Submit::Accepted);
      await(crash->seal_entered);
    } else if (crash->load_route_wal) {
      crash->route_full_writes_before_torn.store(1,std::memory_order_relaxed);
      crash->route_partial_write_armed.store(true,std::memory_order_release);
      assert(submit_execution(commands.front())==Submit::Accepted);
      const auto partial_entered=wait_for<bool>([&]() -> std::optional<bool> {
        if (crash->route_partial_write_entered.load(std::memory_order_acquire))
          return true;
        return {};
      });
      if (!partial_entered)
        std::fprintf(stderr,"route WAL partial-write hook was not reached (writes=%zu)\n",
            crash->route_write_calls.load(std::memory_order_relaxed));
      assert(partial_entered.has_value());
    } else {
      assert(submit_execution(commands.front())==Submit::Accepted);
      await(execution.fill_completed);
      pause.requested.store(true,std::memory_order_release);
      await(pause.observed);
      assert(submit_execution(commands.back())==Submit::Accepted);
      await(execution.execution_pending);
    }
    for (std::size_t record=2;record<=crash->quote_records_before_crash;++record) {
      if (record>2) {
        ++next_quote.sequence;
        ++next_quote.exchange_time_ns;
        ++next_quote.receive_time_ns;
      }
      assert(submit_quote(next_quote,104+next_quote.sequence)==Submit::Accepted);
      assert(wait_for<bool>([&]() -> std::optional<bool> {
        if (peer.recorded.load(std::memory_order_acquire)==record) return true;
        return {};
      }));
    }
    await(crash->quote_load_recorded);
    assert(peer.completions==crash->quote_records_before_crash);
    std::fprintf(stderr,"crash witness strategy_records=%zu requested=%zu\n",
        peer.completions,crash->quote_records_before_crash);
    // Notify the parent while the group is live at the selected crash boundary.
    // The controller blocks here until SIGKILL. There is no shutdown or drain.
    assert(crash->rotation_crash ? crash->seal_entered.load(std::memory_order_acquire) :
        crash->load_route_wal ?
        crash->route_partial_write_entered.load(std::memory_order_acquire) :
        pause.observed.load(std::memory_order_acquire));
    const auto witness=HostGroupCrashCut::kWitness;
    ssize_t bytes{};
    do { bytes=::write(crash->writer,&witness,1); } while (bytes<0 && errno==EINTR);
    assert(bytes==1);
    for (;;) ::pause();
  }

  if (execution_recovery) {
    assert(submit_execution(commands.front())==Submit::Accepted);
    await(execution.fill_completed);
    assert(submit_execution(commands.back())==Submit::Accepted);
    assert(group.request_owner_stop(0)==Status::Ok);
    await(execution.awaiting_producer);
    execution.producer_detached.store(true,std::memory_order_release);
    assert(wait_for<Status>([&]() -> std::optional<Status> {
      const auto status=group.finish_owner(0);
      return status==Status::Pending ? std::nullopt : std::optional{status};
    })==Status::Ok);
    assert(execution.completions==2 && execution.exit==Exit::Drained &&
           !execution.unresolved && storage.unresolved().empty());
    if (execution_recovery->retain_route_history)
      config.route->continuation=retain_group_route_history(
          config.route->gro2_path,commands.front().plan_id);
    restart_group_execution(group,*execution_ticket,config,commands,*execution_recovery,[&] {
      assert(submit_quote(next_quote,104+next_quote.sequence)==Submit::Accepted);
      await_quote(next_quote.sequence);
      ++next_quote.sequence;
      ++next_quote.exchange_time_ns;
      ++next_quote.receive_time_ns;
    });
    peer.producer_detached.store(true,std::memory_order_release);
    assert(group.request_stop()==Status::Ok && wait_for<Status>([&]() -> std::optional<Status> {
      const auto status=group.finish();
      return status==Status::Pending ? std::nullopt : std::optional{status};
    })==Status::Ok);
    assert(group.owner_result(0)==Status::Ok && group.owner_result(1)==Status::Ok &&
           peer.completions==peer.recovery_quote_count && peer.exit==Exit::Drained && !peer.unresolved);
    return;
  }

  // Remove the path authority before evaluation, leaving the first durable frame intact.
  auto displaced=decision_path;
  displaced+=".displaced";
  std::filesystem::rename(decision_path,displaced);
  assert(submit_quote(next_quote,106)==Submit::Accepted);
  assert(wait_for<bool>([&]() -> std::optional<bool> {
    if (group.owner_has_faulted_partition(1)==true) return true;
    return {};
  }));
  if (peer.trace) peer.trace->close();
  assert(group.state()==runtime::TradingApplicationStateV1::Running &&
         group.owner_has_faulted_partition(0)==false && !group.owner_result(1));
  assert(submit_quote(next_quote,106)==Submit::Faulted);
  assert(group.request_owner_stop(1)==Status::Ok &&
         !group.owner_accepting_submissions(1) && group.owner_accepting_submissions(0) &&
         group.finish_owner(1)==Status::Pending);

  if (execution.trace) execution.trace->arm();
  assert(submit_execution(commands.front())==Submit::Accepted);
  await(execution.fill_completed);
  if (execution.trace) execution.trace->close();
  assert(group.finish_owner(1)==Status::Pending);
  peer.producer_detached.store(true,std::memory_order_release);
  const auto peer_finished=wait_for<Status>([&]() -> std::optional<Status> {
    const auto status=group.finish_owner(1);
    if (status==Status::Pending) return {};
    return status;
  });
  assert(peer_finished==Status::PartitionFaulted &&
         group.owner_result(1)==Status::PartitionFaulted && !group.owner_result(0));
  assert(peer.exit==Exit::Faulted && peer.completions==2 && peer.unresolved &&
         peer.unresolved->first==2 && peer.unresolved->last==2);
  assert(group.state()==runtime::TradingApplicationStateV1::Running &&
         group.owner_accepting_submissions(0));
  pause.requested.store(true,std::memory_order_release);
  await(pause.observed);
  if (restart) {
    assert(submit_execution(commands.back())==Submit::Accepted);
    await(execution.execution_pending);
    std::filesystem::rename(displaced,decision_path);
    restart_group_strategy(group,*original_ticket,*execution_ticket,*restart,decision_path,
        config.route->reference_path,quote,next_quote,peer.first_intent);
    assert(group.request_owner_stop(0)==Status::Ok);
  } else {
    const auto submitting=group.try_begin_submission(*execution_ticket);
    assert(submitting && group.request_owner_stop(0)==Status::Ok &&
           !group.try_begin_submission(*execution_ticket) && group.finish_owner(0)==Status::Pending);
    assert(execution.loop->try_submit(commands.back().event)==Submit::Accepted);
  }
  assert(!group.accepting_submissions() &&
         group.state()==runtime::TradingApplicationStateV1::Running &&
         group.finish_owner(0)==Status::Pending);
  pause.requested.store(false,std::memory_order_release);

  // Completion drains even while the producer still holds its endpoint.
  await(execution.awaiting_producer);
  assert(group.finish_owner(0)==Status::Pending &&
         execution.loop->try_submit(commands.front().event)==Submit::Closed);
  execution.producer_detached.store(true,std::memory_order_release);
  const auto execution_finished=wait_for<Status>([&]() -> std::optional<Status> {
    const auto status=group.finish_owner(0);
    if (status==Status::Pending) return {};
    return status;
  });
  assert(execution_finished==Status::Ok && group.owner_result(0)==Status::Ok &&
         group.owner_result(1)==(restart ? Status::Ok : Status::PartitionFaulted));
  assert(group.request_stop()==Status::Ok && group.finish()==Status::PartitionFaulted);
  assert(group.owner_has_faulted_partition(0)==false &&
         group.owner_has_faulted_partition(1)==true);
  assert(execution.exit==Exit::Drained && execution.completions==2 &&
         !execution.unresolved && !execution.loop && storage.unresolved().empty());
  if (!restart) std::filesystem::rename(displaced,decision_path);
}

enum class RestartCommandCut { BothCompleted,SecondPending };

std::optional<execution_projection::CausalSettlementEvidenceBatchV1>
recover_settlement_snapshot(execution_projection::PartitionStorageConfigV1 config,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const execution_flow::DurableSourceManifestV1& manifest,std::size_t capacity=2,
    std::span<const execution_projection::CausalSimulationCommandV1> hosted_commands={},
    std::uint64_t hosted_initial_cut=2,std::int64_t hosted_initial_position=4,
    bool remove_retained_cut_before_activation=false,
    std::filesystem::path displace_before_activation={},
    RestartCommandCut cut=RestartCommandCut::BothCompleted,
    std::optional<gateway_sim::AsyncGatewayResponseV1> delayed_handoff={},
    std::optional<std::int64_t> expected_recovered_position={},
    std::optional<std::uint64_t> expected_recovered_reservation={},
    std::uint64_t preload_lots=4) {
  using namespace execution_projection;
  const auto& binding=config.binding;
  const auto& genesis=binding.ingress_genesis;
  ems::GatewayClaimQueueV1 claims(1);
  config.mode=PartitionStorageOpenModeV1::RecoverExisting;
  config.hooks={};
  config.route->gateway_queue=&claims;
  remove_retained_cut_before_activation=remove_retained_cut_before_activation ||
      !displace_before_activation.empty();
  if (remove_retained_cut_before_activation && displace_before_activation.empty())
    displace_before_activation=config.route->continuation->store.path;
  std::atomic<bool> pause{remove_retained_cut_before_activation},entered{};
  if (remove_retained_cut_before_activation) {
    config.hooks.pause_before_recovery_validation=&pause;
    config.hooks.recovery_validation_entered=&entered;
    assert(config.route->continuation);
  }
  trading_sim::PreallocatedRiskOmsV1 state(1,2,3,3,5,1,capacity,1);
  preload_economic_route_state(state,preload_lots);
  trading_sim::AsyncRiskOmsJournalWorkerV1 grc1(
      config.grc1_path,{binding.identity.partition,binding.identity.epoch,
                        binding.identity.preload_fingerprint},2,2,4);
  trading_sim::CommitGateV1 old_gate(state,trading_sim::make_grc1_worker_port(grc1),
      binding.identity.partition,binding.identity.epoch);
  AsyncPartitionStorageOwnerV1 storage(config,registry,manifest);
  AppliedIngressProjectionV1 projection(state,genesis.stream,genesis.file);
  Grc2CommitGateV1 gate(state,projection,storage,binding,binding.predecessor);
  CausalRecoveryV1 recovery(state,old_gate,grc1,storage,projection,gate,
      binding,config.route->gro2_path,registry,manifest);
  std::thread invalidator;
  std::filesystem::path displaced;
  if (remove_retained_cut_before_activation) {
    displaced=displace_before_activation;
    displaced+=".activation-displaced";
    invalidator=std::thread([&] {
      const auto reached=wait_for<bool>([&]() -> std::optional<bool> {
        if (entered.load(std::memory_order_acquire)) return true;
        return std::nullopt;
      });
      assert(reached);
      std::filesystem::rename(displace_before_activation,displaced);
      pause.store(false,std::memory_order_release);
    });
  }
  if (!hosted_commands.empty()) {
    using Status=runtime::TradingApplicationStatusV1;
    using State=runtime::TradingApplicationStateV1;
    using Exit=runtime::TradingApplicationExitV1;
    using Submit=runtime::PartitionSubmitStatusV1;
    gateway_sim::AsyncSimulatedGatewayV1 gateway(claims,1,nullptr,nullptr,nullptr,31);
    struct Startup {
      AsyncPartitionStorageOwnerV1& storage;
      gateway_sim::AsyncSimulatedGatewayV1& gateway;
      CausalRecoveryV1& recovery;
      OwnerCausalExecutionLoopV1* execution{};
      const CausalSimulationCommandV1& command;
      execution::IngressStreamV1 stream;
      bool require_recovered_route_permit{};
      std::optional<gateway_sim::AsyncGatewayResponseV1> delayed_handoff{};
      runtime::EventEnvelopeV1 recovered_owner_event{};
      std::optional<execution::TradeReportV1> recovered_report;
    } startup{storage,gateway,recovery,nullptr,hosted_commands.front(),genesis.stream,
              hosted_initial_cut==1,delayed_handoff,{}, {}};
    const auto& initial=hosted_commands.front().event;
    runtime::InMemoryPartitionExecutorV1 executor(initial.tenant_id,
        initial.partition_key,initial.producer_id,initial.producer_sequence,2);
    OwnerCausalExecutionLoopV1 execution(executor,gate,storage,gateway,projection,
        std::nullopt,hosted_commands);
    startup.execution=&execution;
    runtime::TradingApplicationHostV1 host(1);
    assert(execution.register_with(host,{&startup,
        [](void* context) noexcept {
          auto& session=*static_cast<Startup*>(context);
          if (session.gateway.start()!=gateway_sim::AsyncGatewayStartStatusV1::Ready ||
              !session.gateway.bind_response_owner() ||
              session.recovery.recover(CausalRecoveryCaptureV1::SettlementEvidence)!=
                  CausalRecoveryStatusV1::Ready) {
            std::fprintf(stderr,"Hosted recovery startup failed before permit\n");
            return false;
          }
          if (!session.require_recovered_route_permit) return true;
          const auto permit=session.recovery.recovered_route_permit(1);
          if (!permit) return false;
          const auto& response=session.delayed_handoff;
          if (!response) {
            if (session.storage.try_submit_route_ready(
                    session.command.plan_id,*permit,session.command.candidate_index,
                    session.command.venue_session_id)!=PartitionStorageSubmitStatusV1::Accepted)
              return false;
            const auto ready=wait_for<PartitionStorageCompletionV1>(
                [&] { return session.storage.try_poll(); });
            return ready && ready->status==PartitionStorageCompletionStatusV1::RouteUnavailable &&
                   !session.gateway.try_poll();
          }
          const auto& command=session.command;
          const auto& intent=command.command.intent;
          const ems::RoutePlanV1 expected{command.plan_id,intent.intent_id,
              intent.tenant_id,intent.account_id,command.command.order_id,
              command.command.order_revision,command.command.reservation_id,
              intent.venue_id,intent.instrument_id,intent.open_quantity_lots,
              permit->admission().token,intent.side,intent.limit_price_ticks,
              command.venue_session_id};
          if (response->plan!=expected ||
              response->status!=gateway_sim::AsyncGatewayResponseStatusV1::HandoffObserved) {
            std::fprintf(stderr,"Hosted recovery Gateway handoff response failed\n");
            return false;
          }
          {
            const auto report=gateway_sim::SimulatedGatewayV1::fill(
                response->plan,session.stream,2,command.fill_event_id,
                command.execution_id,command.venue_session_id,
                command.fill_lots,command.fill_price_ticks);
            if (!report) {
              std::fprintf(stderr,"Recovered report fixture rejected simulated fill\n");
              return false;
            }
            session.recovered_owner_event={304,1,7,20,2,86,702,1};
            auto wrong_route_report=*report;
            wrong_route_report.envelope.correlation_id=87;
            const runtime::EventEnvelopeV1 wrong_route_event{305,1,7,20,2,87,702,1};
            if (session.execution->accept_recovered_trade(
                    wrong_route_event,wrong_route_report,*permit)) {
              std::fprintf(stderr,"Recovered report accepted a different GRC2 route\n");
              return false;
            }
            auto wrong_session_report=*report;
            ++wrong_session_report.venue_session_id;
            if (session.execution->accept_recovered_trade(
                    session.recovered_owner_event,wrong_session_report,*permit)) {
              std::fprintf(stderr,"Recovered report accepted a different venue session\n");
              return false;
            }
            if (!session.execution->accept_recovered_trade(
                    session.recovered_owner_event,*report,*permit)) {
              std::fprintf(stderr,"Recovered report owner staging rejected event=%llu seq=%llu\n",
                  static_cast<unsigned long long>(report->envelope.event_id),
                  static_cast<unsigned long long>(report->envelope.producer_sequence));
              return false;
            }
            session.recovered_report=*report;
          }
          return true;
        },[](void*) noexcept { return true; },
        [](void*,Exit exit,std::optional<CausalSimulationUnresolvedV1> unresolved) noexcept {
          assert(exit==Exit::Drained && !unresolved);
        },{}})==Status::Ok);
    assert(host.start()==Status::Ok && executor.bind_producer());
    assert(!gateway.try_poll() && claims.pending()==0);
    assert(projection.applied_cut() && projection.applied_cut()->source.prefix.sequence==
           hosted_initial_cut);
    std::array<runtime::PartitionVisitV1,1> visits{};
    for (const auto& command:hosted_commands) {
      const auto prior=execution.completed_commands();
      assert(execution.try_submit(command.event)==Submit::Accepted);
      const auto completed=wait_for<bool>([&]() -> std::optional<bool> {
        const auto step=host.run(visits);
        assert(step.status==Status::Ok && step.visited==1 &&
               visits[0].tick.status!=runtime::EventLoopTickStatusV1::Faulted);
        if (execution.completed_commands()==prior) return std::nullopt;
        return true;
      });
      if (!completed) {
        std::fprintf(stderr,"Hosted recovery timeout: event=%llu completed=%zu "
            "pending=%zu tick=%u command=%u completions=%zu "
            "storage_ready=%d storage_faulted=%d claims=%zu\n",
            static_cast<unsigned long long>(command.event.event_id),
            execution.completed_commands(),executor.pending(),
            static_cast<unsigned>(visits[0].tick.status),
            static_cast<unsigned>(visits[0].tick.command),visits[0].tick.completions,
            storage.owner_ready(),storage.faulted(),claims.pending());
      }
      assert(completed);
      const auto& result=execution.last_completion();
      assert(result && result->event_id==command.event.event_id);
      if (command.event.producer_sequence<=2) {
        const bool first=command.event.producer_sequence==1;
        const auto expected=first ?
            trading_sim::RiskOmsStatusV1::Applied : trading_sim::RiskOmsStatusV1::StaleRevision;
        const bool expect_replay=first || cut==RestartCommandCut::BothCompleted;
        assert(result->replayed==expect_replay && !result->fill && claims.pending()==0 &&
               result->business.status==expected && !gateway.try_poll() &&
               state.position_lots(1,10,99)==hosted_initial_position &&
               state.reserved_lots({1,10,99})==(hosted_initial_cut==1 ? 4 : 0) &&
               projection.applied_cut()->source.prefix.sequence==hosted_initial_cut);
      } else {
        assert(!result->replayed && result->fill &&
               result->fill->execution_id==604 && state.position_lots(1,10,99)==8);
      }
    }
    if (delayed_handoff) {
      assert(startup.recovered_report && startup.delayed_handoff);
      const auto* unresolved=startup.recovery.settlement_evidence();
      assert(unresolved &&
             unresolved->source_cut().sequence==hosted_initial_cut &&
             unresolved->fills().empty() &&
             state.position_lots(1,10,99)==hosted_initial_position &&
             state.reserved_lots({1,10,99})==4);
      const auto prior=execution.completed_commands();
      const auto report_submit=execution.try_submit(startup.recovered_owner_event);
      if (report_submit!=Submit::Accepted)
        std::fprintf(stderr,"Recovered report submit status=%u\n",
                     static_cast<unsigned>(report_submit));
      assert(report_submit==Submit::Accepted);
      assert(wait_for<bool>([&]() -> std::optional<bool> {
        const auto step=host.run(visits);
        assert(step.status==Status::Ok && step.visited==1 &&
               visits[0].tick.status!=runtime::EventLoopTickStatusV1::Faulted);
        return execution.completed_commands()!=prior ?
            std::optional<bool>{true} : std::nullopt;
      }));
      const auto& result=execution.last_completion();
      assert(result && result->event_id==startup.recovered_owner_event.event_id &&
             !result->replayed && result->fill &&
             result->fill->execution_id==hosted_commands.front().execution_id &&
             result->projection && result->projection->cut &&
             result->projection->cut->source.prefix.sequence==2 &&
             projection.applied_cut()->source.prefix.sequence==2 &&
             state.position_lots(1,10,99)==hosted_initial_position+
                 static_cast<std::int64_t>(startup.recovered_report->quantity_lots) &&
             state.reserved_lots({1,10,99})==0 && claims.pending()==0 &&
             !gateway.try_poll());
    }
    assert(host.request_stop()==Status::Ok);
    assert(wait_for<bool>([&]() -> std::optional<bool> {
      if (host.state()==State::Drained) return true;
      assert(host.run(visits).status==Status::Ok);
      return std::nullopt;
    }));
    assert(host.finish()==Status::Ok && storage.unresolved().empty() && !gateway.try_poll());
    if (hosted_initial_cut==1) {
      if (!delayed_handoff) {
        const auto applied=projection.applied_cut();
        assert(applied && applied->source.prefix.sequence==hosted_initial_cut &&
               state.position_lots(1,10,99)==hosted_initial_position &&
               state.reserved_lots({1,10,99})==4);
      }
      const ems::Gro2WalV1 routes(config.route->gro2_path,
          ems::Gro2WalOpenModeV1::RecoverExisting);
      const auto plan_id=hosted_commands.front().plan_id;
      assert(routes.healthy() && routes.plan_status(plan_id)==(delayed_handoff ?
             ems::Gro2PlanStatusV1::Unknown : ems::Gro2PlanStatusV1::Missing));
    }
  } else {
    const auto status=recovery.recover(CausalRecoveryCaptureV1::SettlementEvidence);
    if (remove_retained_cut_before_activation) {
      invalidator.join();
      std::filesystem::rename(displaced,displace_before_activation);
      assert(status==CausalRecoveryStatusV1::ActivationFailed && !recovery.settlement_evidence() &&
             claims.pending()==0);
      return std::nullopt;
    }
    assert(status==CausalRecoveryStatusV1::Ready);
    if (expected_recovered_position)
      assert(state.position_lots(1,10,99)==*expected_recovered_position);
    if (expected_recovered_reservation)
      assert(state.reserved_lots({1,10,99})==*expected_recovered_reservation);
  }
  const auto* evidence=recovery.settlement_evidence();
  assert(evidence && claims.pending()==0);
  return *evidence;
}

void reject_impossible_correction_sequence(const std::filesystem::path& path,
    const settlement::CausalSettlementInboxSourceV1& source) {
  constexpr std::size_t word=8;
  constexpr std::size_t gsi2_header=12*word;
  constexpr std::size_t frame_header=3*word;
  constexpr std::size_t frame_tail=2*word;
  constexpr std::size_t routed_fill=22*word+2*ems::Gro2FrameV1{}.size()+
                                     trading_sim::Grc2FrameV1{}.size();
  const int fd=::open(path.c_str(),O_RDWR|O_CLOEXEC);
  assert(fd>=0);
  const auto size=std::filesystem::file_size(path);
  std::vector<std::uint8_t> bytes(size);
  assert(::pread(fd,bytes.data(),size,0)==static_cast<ssize_t>(size));
  const auto read=[&](std::size_t offset) {
    std::uint64_t value=0;
    for (unsigned i=0;i<word;++i)
      value|=static_cast<std::uint64_t>(bytes.at(offset+i))<<(8*i);
    return value;
  };
  const auto write=[&](std::size_t offset,std::uint64_t value) {
    for (unsigned i=0;i<word;++i)
      bytes.at(offset+i)=static_cast<std::uint8_t>(value>>(8*i));
  };
  const auto second=gsi2_header+frame_header+read(gsi2_header+word)+frame_tail;
  const auto body=second+frame_header;
  const auto trailer=body+read(second+word);
  assert(trailer+frame_tail==size && read(body+4*word)==0 && read(body+5*word)==2);
  const auto fill_count=body+9*word+read(body+8*word)+read(body+7*word)*3*word;
  const auto correction_count=fill_count+word+read(fill_count)*routed_fill;
  assert(read(correction_count)==1);
  const auto correction_sequence=correction_count+6*word;
  assert(read(correction_sequence)==3);
  const auto sync_receipt=[&] {
    write(trailer,frame_crc(bytes.data()+body,trailer-body));
    assert(::pwrite(fd,bytes.data(),size,0)==static_cast<ssize_t>(size));
    assert(::fsync(fd)==0);
  };
  // Sequence 4 is already a fill. Sequence 5 would leave the first raw
  // event after classified boundary 2 unexplained.
  for (const std::uint64_t sequence:{4,5}) {
    write(correction_sequence,sequence);
    sync_receipt();
    settlement::DurableSettlementInboxV1 invalid(path,18,source);
    assert(!invalid.latest_lines());
  }
  write(correction_sequence,3);
  sync_receipt();
  assert(::close(fd)==0);
}

void causal_settlement_delivery(const std::filesystem::path& dir,
    const execution_projection::CausalSettlementEvidenceBatchV1& first,
    const execution_projection::CausalSettlementEvidenceBatchV1& second) {
  using namespace settlement;
  using Mode=SettlementInboxOpenModeV1;
  using Result=SettlementInboxStatusV1;
  const CausalSettlementInboxSourceV1 source{first.source_cut().stream,
                                             first.source_cut().file};
  const auto inbox_path=dir/"causal.gsi";
  {
    DurableSettlementInboxV1 inbox(inbox_path,18,source,Mode::CreateNew);
    const auto committed=inbox.deliver(first);
    assert(committed.status==Result::Committed &&
           committed.source_cut==first.source_cut());
    assert(inbox.deliver(first).status==Result::Replay);
    auto conflicting=second;
    // Inject a mismatch into the first (non-economic) classified prefix.
    auto& old_prefix=const_cast<execution::IngressClassifiedPrefixCutV1&>(
        conflicting.prefixes().front());
    old_prefix.crc32^=1;
    const auto conflict=inbox.deliver(conflicting);
    assert(conflict.status==Result::Conflict && !conflict.source_cut &&
           inbox.latest_lines()->size()==1);
    auto rebound=second;
    // Alter a structurally valid path in the immutable provenance section.
    auto& witness_path=const_cast<std::filesystem::path&>(rebound.source_witness_path());
    witness_path+=".replacement";
    assert(inbox.deliver(rebound).status==Result::Conflict &&
           inbox.latest_lines()->size()==1);
    const auto advanced=inbox.deliver(second);
    assert(advanced.status==Result::Committed &&
           advanced.source_cut==second.source_cut());
    assert(inbox.deliver(first).status==Result::Replay &&
           inbox.latest_lines()->size()==2);
  }
  {
    DurableSettlementInboxV1 inbox(inbox_path,18,source);
    const auto replay=inbox.deliver(second);
    assert(replay.status==Result::Replay && replay.source_cut==second.source_cut() &&
           inbox.latest_lines()->size()==2 &&
           inbox.latest_lines()->back().original.execution_id==604);
  }
  auto wrong_scope=source;
  ++wrong_scope.stream.epoch;
  DurableSettlementInboxV1 foreign(inbox_path,18,wrong_scope);
  assert(!foreign.latest_lines());
  DurableSettlementInboxV1 legacy(inbox_path,18,
      std::array<std::uint64_t,2>{source.file.device,source.file.inode});
  assert(!legacy.latest_lines());

  for (const auto failing_sync:{1,2}) {
    const auto path=dir/(failing_sync==1 ? "causal-prepared.gsi" : "causal-marker.gsi");
    int armed=0;
    {
      DurableSettlementInboxV1 inbox(path,18,source,Mode::CreateNew,[&](int) {
        return armed>0 && --armed==0 ? EIO : 0;
      });
      assert(inbox.deliver(first).status==Result::Committed);
      armed=failing_sync;
      const auto unavailable=inbox.deliver(second);
      assert(armed==0 && unavailable.status==Result::Unavailable &&
             !unavailable.source_cut);
    }
    DurableSettlementInboxV1 reopened(path,18,source);
    assert(reopened.latest_lines()->size()==(failing_sync==1 ? 1U : 2U));
    const auto retried=reopened.deliver(second);
    assert(retried.status==(failing_sync==1 ? Result::Committed : Result::Replay) &&
           retried.source_cut==second.source_cut() &&
           reopened.latest_lines()->size()==2);
  }
}

enum class DurableFillFixture { Complete,Interrupt,InterruptIntent,MissingHold,Revoke,Capacity };

struct RetainedRouteTiming {
  using Clock=std::chrono::steady_clock;
  using Stage=execution_projection::PartitionRouteTimingStageV1;
  std::uint64_t retained_history_bytes{};
  std::size_t retained_archive_segments{};
  struct Request {
    Clock::time_point owner_submit_start,owner_submit_end;
    Clock::time_point published,dequeued,sync_start,sync_end,completed;
    Clock::time_point rotation_start,rotation_seal_end,rotation_recover_end,rotation_end;
    ems::Gro2ReadMetricsV1 gro2_reads{};
  } ready{},claim{};

  static void observe(void* context,execution_projection::PartitionStorageRequestKindV1 kind,
      std::uint64_t id,Stage stage) noexcept {
    if (id!=88) return;
    auto& sample=*static_cast<RetainedRouteTiming*>(context);
    auto& request=kind==execution_projection::PartitionStorageRequestKindV1::RouteReady ?
        sample.ready : sample.claim;
    if (stage==Stage::RequestPublishing) ems::reset_gro2_read_metrics_v1();
    if (stage==Stage::CompletionPublishing)
      request.gro2_reads=ems::gro2_read_metrics_v1();
    const auto now=Clock::now();
    switch (stage) {
    case Stage::OwnerSubmitStarted: request.owner_submit_start=now; break;
    case Stage::OwnerSubmitFinished: request.owner_submit_end=now; break;
    case Stage::RequestPublishing: request.published=now; break;
    case Stage::RequestDequeued: request.dequeued=now; break;
    case Stage::WalSyncStarted:
      assert(request.sync_start==Clock::time_point{});
      request.sync_start=now;
      break;
    case Stage::WalSyncFinished: request.sync_end=now; break;
    case Stage::CompletionPublishing: request.completed=now; break;
    case Stage::RotationStarted:
      assert(request.rotation_start==Clock::time_point{});
      request.rotation_start=now;
      break;
    case Stage::RotationFinished: request.rotation_end=now; break;
    case Stage::RotationSealFinished: request.rotation_seal_end=now; break;
    case Stage::RotationWriterRecovered: request.rotation_recover_end=now; break;
    }
  }

  void verify() const {
    for (const auto* request:{&ready,&claim}) {
      const bool ordered=request->owner_submit_start!=Clock::time_point{} &&
          request->owner_submit_start<=request->published &&
          request->published<=request->owner_submit_end &&
          request->published<=request->dequeued &&
          request->dequeued<=request->sync_start &&
          request->sync_start<request->sync_end &&
          request->sync_end<=request->completed;
      assert(ordered);
    }
  }

  void report(std::size_t pairs,std::size_t archive_frames) const {
    struct rusage usage{};
    assert(::getrusage(RUSAGE_SELF,&usage)==0 && usage.ru_maxrss>0);
#ifdef __APPLE__
    const auto max_rss_bytes=static_cast<std::uint64_t>(usage.ru_maxrss);
#else
    const auto max_rss_bytes=static_cast<std::uint64_t>(usage.ru_maxrss)*1024;
#endif
    assert(ready.rotation_start==Clock::time_point{} &&
           ready.rotation_end==Clock::time_point{} &&
           claim.dequeued<=claim.rotation_start &&
           claim.rotation_start<claim.rotation_seal_end &&
           claim.rotation_seal_end<claim.rotation_recover_end &&
           claim.rotation_recover_end<=claim.rotation_end &&
           claim.rotation_end<=claim.sync_start);
    const auto ns=[](Clock::duration duration) {
      return static_cast<long long>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(duration).count());
    };
    std::fprintf(stderr,
        "grc2_retained_route_history_ns seed_pairs=%zu archive_segment_frames=%zu "
        "retained_history_bytes=%llu retained_archive_segments=%zu "
        "fixture_maxrss_bytes=%llu "
        "ready_gro2_pread_calls=%llu ready_gro2_bytes=%llu "
        "ready_gro2_archive_validation_ns=%llu ready_gro2_archive_hash_ns=%llu "
        "ready_gro2_cut_store_verify_ns=%llu "
        "ready_gro2_archive_compare_bytes=%llu ready_gro2_archive_compare_ns=%llu "
        "ready_owner_submit=%lld ready_queue=%lld ready_service=%lld ready_fsync=%lld "
        "claim_gro2_pread_calls=%llu claim_gro2_bytes=%llu "
        "claim_gro2_archive_validation_ns=%llu claim_gro2_archive_hash_ns=%llu "
        "claim_gro2_cut_store_verify_ns=%llu "
        "claim_gro2_archive_compare_bytes=%llu claim_gro2_archive_compare_ns=%llu "
        "claim_owner_submit=%lld claim_queue=%lld claim_service=%lld "
        "claim_fsync=%lld claim_rotation=%lld "
        "claim_rotation_seal=%lld claim_rotation_recover=%lld "
        "claim_rotation_finalize=%lld\n",
        pairs,archive_frames,
        static_cast<unsigned long long>(retained_history_bytes),
        retained_archive_segments,
        static_cast<unsigned long long>(max_rss_bytes),
        static_cast<unsigned long long>(ready.gro2_reads.pread_calls),
        static_cast<unsigned long long>(ready.gro2_reads.bytes_returned),
        static_cast<unsigned long long>(ready.gro2_reads.archive_validation_ns),
        static_cast<unsigned long long>(ready.gro2_reads.archive_hash_ns),
        static_cast<unsigned long long>(ready.gro2_reads.cut_store_verify_ns),
        static_cast<unsigned long long>(ready.gro2_reads.archive_compare_bytes),
        static_cast<unsigned long long>(ready.gro2_reads.archive_compare_ns),
        ns(ready.owner_submit_end-ready.owner_submit_start),
        ns(ready.dequeued-ready.published),
        ns(ready.completed-ready.dequeued),ns(ready.sync_end-ready.sync_start),
        static_cast<unsigned long long>(claim.gro2_reads.pread_calls),
        static_cast<unsigned long long>(claim.gro2_reads.bytes_returned),
        static_cast<unsigned long long>(claim.gro2_reads.archive_validation_ns),
        static_cast<unsigned long long>(claim.gro2_reads.archive_hash_ns),
        static_cast<unsigned long long>(claim.gro2_reads.cut_store_verify_ns),
        static_cast<unsigned long long>(claim.gro2_reads.archive_compare_bytes),
        static_cast<unsigned long long>(claim.gro2_reads.archive_compare_ns),
        ns(claim.owner_submit_end-claim.owner_submit_start),
        ns(claim.dequeued-claim.published),ns(claim.completed-claim.dequeued),
        ns(claim.sync_end-claim.sync_start),ns(claim.rotation_end-claim.rotation_start),
        ns(claim.rotation_seal_end-claim.rotation_start),
        ns(claim.rotation_recover_end-claim.rotation_seal_end),
        ns(claim.rotation_end-claim.rotation_recover_end));
  }
};

std::optional<execution_projection::CausalSettlementEvidenceBatchV1>
resume_causal_execution_flow(
    execution_projection::PartitionStorageConfigV1 config,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const execution_flow::DurableSourceManifestV1& manifest,
    const strategy_sim::StrategyQuoteCompletionV1& first_candidate,
    const contracts::ExecutionIntentV1& second_candidate,
    const std::function<strategy_sim::StrategyQuoteCompletionV1()>& next_candidate,
    bool replace_qd_at_activation=false,
    settlement::DurableSettlementInboxV1* inbox=nullptr,
    execution_projection::RecoveredEvidenceVerifiersFactoryV1* durable_fill_factory=nullptr,
    DurableFillFixture fill_fixture=DurableFillFixture::Complete,
    bool revoke_frozen_correction=false,RetainedRouteTiming* retained_sample=nullptr) {
  using namespace execution_projection;
  using Submit=runtime::PartitionSubmitStatusV1;
  using Tick=runtime::EventLoopTickStatusV1;
  const auto& binding=config.binding;
  const auto& genesis=binding.ingress_genesis;
  ems::GatewayClaimQueueV1 claims(1);
  gateway_sim::AsyncSimulatedGatewayV1 gateway(
      claims,1,nullptr,nullptr,nullptr,31);
  assert(gateway.start()==gateway_sim::AsyncGatewayStartStatusV1::Ready);
  assert(gateway.bind_response_owner());

  config.mode=PartitionStorageOpenModeV1::RecoverExisting;
  config.hooks={};
  RetainedRouteTiming local_sample;
  if (!retained_sample) retained_sample=&local_sample;
  if (config.route->continuation && !config.route->live_candidate_bytes) {
    config.hooks.route_timing_context=retained_sample;
    config.hooks.route_timing=RetainedRouteTiming::observe;
  }
  const bool interrupt_fill=fill_fixture==DurableFillFixture::Interrupt;
  const bool interrupt_intent=fill_fixture==DurableFillFixture::InterruptIntent;
  const bool missing_hold=fill_fixture==DurableFillFixture::MissingHold;
  config.hooks.fail_before_fill_reconcile=interrupt_fill;
  config.hooks.fail_after_fill_intent=interrupt_intent;
  const bool revoke_fill=fill_fixture==DurableFillFixture::Revoke;
  const bool exhausted=fill_fixture==DurableFillFixture::Capacity;
  std::atomic<bool> pause_fill_handoff{revoke_fill},entered_fill_handoff{},fill_enqueued{};
  if (revoke_fill || revoke_frozen_correction) {
    config.hooks.pause_after_ingress_resolution=&pause_fill_handoff;
    config.hooks.ingress_resolution_entered=&entered_fill_handoff;
    config.hooks.fill_completion_enqueued=&fill_enqueued;
  }
  config.route->gateway_queue=&claims;
  std::atomic<bool> pause_activation{replace_qd_at_activation},validating_activation{};
  if (replace_qd_at_activation) {
    config.hooks.pause_before_recovery_validation=&pause_activation;
    config.hooks.recovery_validation_entered=&validating_activation;
  }
  trading_sim::PreallocatedRiskOmsV1 state(1,2,3,3,5,1,exhausted ? 1 : 2,1);
  assert(state.preload_limit({1,10,99},4));
  assert(state.preload_order({1,902,1,10,7,99,8,contracts::Side::Buy}));
  assert(state.preload_order({1,903,1,10,7,99,8,contracts::Side::Buy}));
  assert(state.seal());
  trading_sim::AsyncRiskOmsJournalWorkerV1 grc1(
      config.grc1_path,{binding.identity.partition,binding.identity.epoch,
                        binding.identity.preload_fingerprint},2,2,4);
  trading_sim::CommitGateV1 old_gate(
      state,trading_sim::make_grc1_worker_port(grc1),
      binding.identity.partition,binding.identity.epoch);
  std::optional<strategy_sim::StrategyQuoteCompletionV1> prepared_candidate;
  const auto risk_path=config.ingress_path.parent_path()/"live-fill.grk";
  const auto oms_path=config.ingress_path.parent_path()/"live-fill.omj";
  constexpr std::uint64_t fill_command=914;
  const auto correction_path=config.ingress_path.parent_path()/"live-fill.gtc";
  const auto checkpoint_path=config.ingress_path.parent_path()/"live-fill.gtr";
  const auto& stream=genesis.stream;
  const execution::ExecutionCorrectionV2 correction{
      705,stream.tenant_id,7,stream.producer_id,stream.epoch,4,915,704,
      {stream.tenant_id,7,31,604},0,1,execution::CorrectionKindV2::Replace,
      {stream.tenant_id,stream.producer_id,stream.partition_key,stream.epoch,705},
      {stream.tenant_id,stream.producer_id,stream.partition_key,stream.epoch,704},
      contracts::ReplacementTradeV2{10,99,contracts::Side::Buy,903,1,1,99}};
  const bool verify_durable_fill=durable_fill_factory!=nullptr;
  if (verify_durable_fill) {
    prepared_candidate=next_candidate();
    execution::ExecutionIngressJournal ingress(config.ingress_path,genesis.stream,{},
        execution::IngressOpenMode::RecoverExisting,genesis.file);
    oms::DurableReservationLedger oms(oms_path);
    risk::DurableQuantityRiskLedgerV1 risk(
        risk_path,manifest,registry,risk::RiskJournalOpenModeV1::CreateIfMissing,
        std::vector<const execution::ExecutionIngressJournal*>{&ingress});
    assert(ingress.healthy() && oms.healthy() && risk.healthy() &&
           risk.set_limit({1,10,99},4));
    for (const auto order:{902U,903U})
      assert(oms.add({1,order,1,10,7,99,8,contracts::Side::Buy})==oms::Status::Ok);
    const auto original=ingress.ledger().find({1,90,7,702});
    const auto first=risk.admit(1,*first_candidate.decision.intent);
    assert(original && first.admission && first.admission->token==1 &&
           risk.bind_route(1,902,1,802) &&
           oms.reserve_external(11,1,902,1,802,4)==oms::Status::Ok);
    assert(risk::ExternalFillReconcilerV1::apply(risk,oms,ingress,1,802,913,*original)==
           risk::FillReconcileStatusV1::Applied);
    if (!missing_hold) {
      const auto fresh=risk.admit(3,*prepared_candidate->decision.intent);
      assert(fresh.admission && fresh.admission->token==2 && risk.bind_route(2,903,1,804) &&
             oms.reserve_external(13,1,903,1,804,4)==oms::Status::Ok);
    }
    execution::DurableCorrectionJournalV2 corrections(correction_path);
    const auto correction_binding=execution_flow::bind_correction_file(
        {correction.target,correction.target_source_key,correction.source_key,
         correction.correction_id,916},corrections);
    assert(correction_binding);
    execution_flow::DurableCorrectionRecoveryV2 prepared(checkpoint_path,*correction_binding);
    assert(prepared.healthy());
    using Authorization=DurableCorrectionRecoveryLocationV1::ResumeAuthorization;
    *durable_fill_factory=make_durable_recovery_verifiers_factory_v1(
        manifest,registry,risk_path,oms_path,
        {{correction_path,checkpoint_path,Authorization{correction,2,916}}},
        {{{genesis.stream.tenant_id,genesis.stream.producer_id,
           genesis.stream.partition_key,genesis.stream.epoch,704},
          3,88,7,31,604,fill_command}});
    config.make_recovered_evidence_verifiers=*durable_fill_factory;
  }
  AsyncPartitionStorageOwnerV1 storage(config,registry,manifest);
  AppliedIngressProjectionV1 projection(state,genesis.stream,genesis.file);
  Grc2CommitGateV1 gate(state,projection,storage,binding,binding.predecessor);
  CausalRecoveryV1 recovery(state,old_gate,grc1,storage,projection,gate,
      binding,config.route->gro2_path,registry,manifest);
  if (replace_qd_at_activation) {
    const auto& decision_path=config.route->decision_path;
    const auto original=decision_path.string()+".original";
    const auto replacement=decision_path.string()+".replacement";
    std::thread replace([&] {
      assert(wait_for<bool>([&]() -> std::optional<bool> {
        if (validating_activation.load(std::memory_order_acquire)) return true;
        return std::nullopt;
      }));
      assert(std::filesystem::copy_file(decision_path,replacement));
      std::filesystem::rename(decision_path,original);
      std::filesystem::rename(replacement,decision_path);
      pause_activation.store(false,std::memory_order_release);
    });
    assert(recovery.recover()==CausalRecoveryStatusV1::ActivationFailed);
    replace.join();
    std::filesystem::rename(original,decision_path);
    assert(storage.faulted() && !storage.owner_ready() &&
           claims.pending()==0 && !gateway.try_poll());
    gateway.stop();
    return std::nullopt;
  }
  assert(!recovery.settlement_evidence());
  const bool live=storage.requires_live_candidate();
  const auto capture=!live || inbox ? CausalRecoveryCaptureV1::SettlementEvidence :
                                     CausalRecoveryCaptureV1::Disabled;
  assert(recovery.recover(capture)==CausalRecoveryStatusV1::Ready);
  const auto restored=projection.applied_cut();
  assert(restored && restored->source.prefix.sequence==2 &&
         state.position_lots(1,10,99)==4 && storage.recovered_grc2().size()==2);
  const auto* evidence=recovery.settlement_evidence();
  assert((evidence!=nullptr)==(capture==CausalRecoveryCaptureV1::SettlementEvidence));
  if (evidence) {
    assert(evidence->binding()==binding &&
           evidence->ingress_path()==config.ingress_path &&
           evidence->grc2_path()==config.grc2_path &&
           evidence->source_witness_path()==
               trading_sim::grc2_source_witness_path_v1(config.grc1_path) &&
           evidence->source_cut().file.inode==genesis.file.inode &&
           evidence->source_cut().sequence==2 &&
           evidence->source_cut().byte_size==restored->source.prefix.byte_size &&
           evidence->source_cut().prefix_crc32==restored->source.prefix.crc32 &&
           evidence->fills().size()==1 && evidence->positions().size()==1);
    const auto& fill=evidence->fills().front();
    assert(fill.report.envelope.event_id==702 &&
           fill.report.venue_session_id==31 && fill.report.execution_id==602 &&
           fill.report.quantity_lots==4 && fill.report.price_ticks==100 &&
           fill.source.prefix.sequence==2 &&
           fill.route.causal.record.sequence==1 &&
           fill.route.causal.record.prepared_status==trading_sim::RiskOmsStatusV1::Ready &&
           fill.route.gro2.path==config.route->gro2_path && fill.route.gro2.inode &&
           fill.route.gro2.ready_offset==0 &&
           fill.route.gro2.unknown_offset==ems::Gro2FrameV1{}.size() &&
           fill.route.gro2.ready.fields[0]==86 &&
           fill.route.gro2.unknown.kind==ems::Gro2KindV1::Unknown &&
           fill.route.gro2.unknown.fields[0]==86 &&
           fill.route.decision.intent.intent_id==first_candidate.decision.intent->intent_id &&
           fill.route.decision.record_index==1 &&
           fill.route.decision.frame_crc==fill.route.gro2.ready.fields[27] &&
           fill.route.decision.reference_cut.inode==config.route->reference_cut.evidence().inode);
    assert((evidence->positions().front()==CausalSettlementPositionV1{1,10,99,4}));
  }
  assert(claims.pending()==0 && !gateway.try_poll() &&
         state.order_view(1,902)->executed==4);
  if (inbox) {
    assert(evidence->fills().front().route.gro2.ready.version==ems::kGro2LiveProofVersion);
    const auto replay=inbox->deliver(*evidence);
    assert(replay.status==settlement::SettlementInboxStatusV1::Replay &&
           replay.source_cut==evidence->source_cut() && inbox->latest_lines()->size()==1);
  }

  const runtime::EventEnvelopeV1 replay_event{301,1,7,20,1,301,201,1};
  const runtime::EventEnvelopeV1 rejected_event{302,1,7,20,2,302,202,1};
  const runtime::EventEnvelopeV1 new_event{303,1,7,20,3,303,203,1};
  const auto third_candidate=prepared_candidate ? *prepared_candidate : next_candidate();
  std::array commands{
      CausalSimulationCommandV1{replay_event,
          {1,11,*first_candidate.decision.intent,902,1,802},86,0,31,702,602,4,100},
      CausalSimulationCommandV1{rejected_event,
          {2,12,second_candidate,903,2,803},87,1,31,703,603,4,100},
      CausalSimulationCommandV1{new_event,
          {3,13,*third_candidate.decision.intent,903,1,804},88,2,31,704,604,4,100}};
  if (live) {
    assert(first_candidate.fresh_candidate && third_candidate.fresh_candidate);
    const auto& previous=first_candidate.fresh_candidate->receipt;
    const auto& fresh=*third_candidate.fresh_candidate;
    assert(!storage.matches_live_candidate(previous,0,*first_candidate.decision.intent) &&
           fresh.candidate_index==2 &&
           storage.matches_live_candidate(fresh.receipt,2,*third_candidate.decision.intent));
    assert(gate.submit(commands[0].command,restored).status==Grc2GateSubmitStatusV1::Replay &&
           gate.submit(commands[1].command,restored).status==Grc2GateSubmitStatusV1::Replay);
    assert(claims.pending()==0 && !gateway.try_poll() &&
           state.position_lots(1,10,99)==4 && !storage.try_poll());
    commands[2].live_candidate=fresh.receipt;
  }
  runtime::InMemoryPartitionExecutorV1 executor(
      1,7,20,live ? new_event.producer_sequence : replay_event.producer_sequence,2);
  assert(executor.bind_producer());
  const runtime::EventEnvelopeV1 classified{701,1,7,90,1,86,0,1};
  const auto pending_commands=std::span<const CausalSimulationCommandV1>(commands)
      .subspan(live ? 2 : 0);
  OwnerCausalExecutionLoopV1 wrong_bootstrap(executor,gate,storage,gateway,
      projection,classified,pending_commands);
  assert(!wrong_bootstrap.bind_owner());
  const runtime::EventEnvelopeV1 correction_command{304,1,7,20,4,304,204,1};
  const std::array corrections{
      CausalSimulationCorrectionV1{correction_command,correction,2}};
  OwnerCausalExecutionLoopV1 loop(executor,gate,storage,gateway,projection,
      std::nullopt,pending_commands,verify_durable_fill ?
          std::span<const CausalSimulationCorrectionV1>(corrections) :
          std::span<const CausalSimulationCorrectionV1>{});
  assert(loop.bind_owner());
  ScheduledCausalOwner schedule(loop);
  if (!live) {
    assert(loop.try_submit(replay_event)==Submit::Accepted);
    const auto replayed=wait_for<bool>([&]() -> std::optional<bool> {
      assert(schedule.tick().status!=Tick::Faulted);
      if (loop.completed_commands()==1) return true;
      return std::nullopt;
    });
    assert(replayed && loop.last_completion()->replayed &&
           loop.last_completion()->event_id==replay_event.event_id &&
           loop.last_completion()->business.status==trading_sim::RiskOmsStatusV1::Applied &&
           !loop.last_completion()->fill && !loop.last_completion()->projection &&
           state.position_lots(1,10,99)==4 && claims.pending()==0 &&
           projection.applied_cut()->source.prefix.sequence==2);
    assert(loop.try_submit(rejected_event)==Submit::Accepted);
    assert(wait_for<bool>([&]() -> std::optional<bool> {
      assert(schedule.tick().status!=Tick::Faulted);
      if (loop.completed_commands()==2) return true;
      return std::nullopt;
    }));
    assert(loop.last_completion()->replayed &&
           loop.last_completion()->event_id==rejected_event.event_id &&
           loop.last_completion()->business.status==trading_sim::RiskOmsStatusV1::StaleRevision &&
           !loop.last_completion()->fill && !loop.last_completion()->projection &&
           projection.applied_cut()->source.prefix.sequence==2);
  }
  const bool trace_fill=verify_durable_fill && fill_fixture==DurableFillFixture::Complete &&
      std::getenv("GTRADER_TRACE_DURABLE_RISK");
  const bool measure_fill=verify_durable_fill && fill_fixture==DurableFillFixture::Complete &&
      measure_risk_owner_latency();
  if (trace_fill || measure_fill) {
    RiskOwnerLatencySample enqueue;
    assert(trace_risk_owner(trace_fill,"live_fill_owner",[&] {
      assert(enqueue.measure([&] { return loop.try_submit(new_event); })==Submit::Accepted);
      return wait_for<bool>([&]() -> std::optional<bool> {
        assert(schedule.tick().status!=Tick::Faulted);
        return loop.completed_commands()==1 ? std::optional{true} : std::nullopt;
      },false);
    },true));
    enqueue.report("live_fill_enqueue");
    const auto queried=trace_risk_owner(trace_fill,"live_fill_query",[&] {
      return gate.query_position({1,10,99});
    });
    const auto& completed=loop.last_completion();
    assert(completed && completed->fill && completed->fill->execution_id==604 &&
           completed->projection && completed->projection->status==ApplyIngressStatusV1::Applied &&
           queried.snapshot && queried.snapshot->position_lots==8 &&
           queried.snapshot->applied_ingress_cut.source.prefix.sequence==3);
    // Stop before another journal operation can provide worker write evidence.
    storage.stop();
    gateway.stop();
    assert(storage.unresolved().empty() && evidence);
    return *evidence;
  }
  assert(loop.try_submit(new_event)==Submit::Accepted);
  if (revoke_fill) {
    assert(wait_for<bool>([&]() -> std::optional<bool> {
      assert(schedule.tick().status!=Tick::Faulted);
      return entered_fill_handoff.load(std::memory_order_acquire) ?
          std::optional{true} : std::nullopt;
    }));
    pause_fill_handoff.store(false,std::memory_order_release);
    assert(wait_for<bool>([&]() -> std::optional<bool> {
      return fill_enqueued.load(std::memory_order_acquire) ?
          std::optional{true} : std::nullopt;
    }));
    const auto polled=storage.try_poll();
    assert(polled && polled->request_id==704 && !polled->resolved && !polled->correction_evidence);
    const auto original_path=oms_path.string()+".held";
    std::filesystem::rename(oms_path,original_path);
    assert(std::filesystem::copy_file(original_path,oms_path));
    assert(wait_for<bool>([&]() -> std::optional<bool> {
      return storage.faulted() ? std::optional{true} : std::nullopt;
    }));
    assert(wait_for<bool>([&]() -> std::optional<bool> {
      return schedule.tick().status==Tick::Faulted ? std::optional{true} : std::nullopt;
    }));
    assert(state.position_lots(1,10,99)==4 &&
           gate.query_position({1,10,99}).status==Grc2PositionQueryStatusV1::SourceUnavailable);
    storage.stop();
    gateway.stop();
    std::filesystem::rename(original_path,oms_path);
    assert(evidence);
    return *evidence;
  }
  if (interrupt_fill || interrupt_intent || missing_hold || exhausted) {
    assert(wait_for<bool>([&]() -> std::optional<bool> {
      return schedule.tick().status==Tick::Faulted ? std::optional{true} : std::nullopt;
    }));
    assert(state.position_lots(1,10,99)==4);
    storage.stop();
    gateway.stop();
    trading_sim::Grc2SourceWitnessV1 witness(
        trading_sim::grc2_source_witness_path_v1(config.grc1_path),binding,
        trading_sim::Grc2SourceWitnessOpenModeV1::RecoverExisting);
    const trading_sim::Grc2FillIntentV1 pending{3,704,fill_command};
    execution::ExecutionIngressJournal ingress(config.ingress_path,genesis.stream,{},
        execution::IngressOpenMode::RecoverExisting,genesis.file);
    assert(witness.high_water()->sequence==2 &&
           ingress.last_durable_sequence()==(interrupt_fill ? 3 : 2));
    if (interrupt_fill || interrupt_intent) {
      assert(witness.pending_fill()==pending);
    } else {
      assert(!witness.pending_fill() && !ingress.unclassified_raw_report());
    }
    oms::DurableReservationLedger oms(oms_path,oms::DurableReservationOpenMode::RecoverExisting);
    assert(oms.command_id_used(1,fill_command)==false && evidence);
    return *evidence;
  }
  if (!verify_durable_fill) schedule.request_stop();
  assert(wait_for<bool>([&]() -> std::optional<bool> {
    const auto result=schedule.tick().status;
    assert(result!=Tick::Faulted);
    if (verify_durable_fill ? loop.completed_commands()==1 : result==Tick::Stopped)
      return true;
    return std::nullopt;
  }));
  const auto completion=loop.last_completion();
  assert(loop.completed_commands()==(live ? 1 : 3) && completion &&
         !completion->replayed && completion->event_id==new_event.event_id &&
         completion->fill && completion->fill->execution_id==604 &&
         completion->fill->envelope.producer_sequence==3 &&
         completion->projection && state.position_lots(1,10,99)==8 &&
         state.order_view(1,902)->executed==4 &&
         state.order_view(1,903)->executed==4);
  if (evidence)
    assert(evidence->source_cut().sequence==2 && evidence->fills().size()==1 &&
           evidence->positions().front().lots==4);
  if (verify_durable_fill) {
    if (revoke_frozen_correction) {
      entered_fill_handoff.store(false,std::memory_order_release);
      pause_fill_handoff.store(true,std::memory_order_release);
    }
    assert(loop.try_submit(correction_command)==Submit::Accepted);
    schedule.request_stop();
    if (revoke_frozen_correction) {
      assert(config.route->continuation);
      assert(wait_for<bool>([&]() -> std::optional<bool> {
        assert(schedule.tick().status!=Tick::Faulted);
        if (entered_fill_handoff.load(std::memory_order_acquire)) return true;
        return std::nullopt;
      }));
      const auto frozen=config.route->continuation->retirement.snapshot.archive.path/"0.gro2";
      auto displaced=frozen;
      displaced+=".correction-displaced";
      std::filesystem::rename(frozen,displaced);
      pause_fill_handoff.store(false,std::memory_order_release);
      assert(wait_for<bool>([&]() -> std::optional<bool> {
        if (schedule.tick().status==Tick::Faulted) return true;
        return std::nullopt;
      }));
      assert(state.position_lots(1,10,99)==8 && storage.faulted());
      storage.stop();
      gateway.stop();
      std::filesystem::rename(displaced,frozen);
      return evidence ? std::optional(*evidence) : std::nullopt;
    }
    assert(wait_for<bool>([&]() -> std::optional<bool> {
      const auto result=schedule.tick().status;
      assert(result!=Tick::Faulted);
      return result==Tick::Stopped ? std::optional{true} : std::nullopt;
    }));
    const auto applied=loop.last_completion()->projection;
    const auto queried=gate.query_position({1,10,99});
    assert(applied && applied->status==ApplyIngressStatusV1::Applied &&
           queried.snapshot && queried.snapshot->position_lots==5 &&
           queried.snapshot->corrections && queried.snapshot->corrections->size()==1 &&
           queried.snapshot->corrections->front().event().tie()==correction.tie());
  }
  storage.stop();
  gateway.stop();
  if (config.hooks.route_timing) retained_sample->verify();
  assert(storage.unresolved().empty());
  if (verify_durable_fill) {
    execution::ExecutionIngressJournal ingress(config.ingress_path,genesis.stream,{},
        execution::IngressOpenMode::RecoverExisting,genesis.file);
    oms::DurableReservationLedger oms(oms_path,oms::DurableReservationOpenMode::RecoverExisting);
    execution_flow::DurableCorrectionRecoveryV2 checkpoint(checkpoint_path);
    execution::DurableCorrectionJournalV2 journal(
        correction_path,execution::CorrectionJournalOpenModeV2::RecoverExisting,
        checkpoint.binding().correction_file);
    risk::DurableQuantityRiskLedgerV1 risk(
        risk_path,manifest,registry,risk::RiskJournalOpenModeV1::RecoverExisting,
        std::vector<const execution::ExecutionIngressJournal*>{&ingress},
        {{&ingress,&journal,&checkpoint,&oms}});
    const auto cut=risk.journal_position();
    assert(oms.command_matches_external_fill(1,fill_command,7,31,804,604,4)==true);
    assert(cut && risk.verified_fill_binding(2,fill_command,*completion->fill,ingress) &&
           !risk.verified_fill_binding(2,fill_command+1,*completion->fill,ingress) &&
           risk.journal_position()==cut);
  }
  if (evidence) return *evidence;
  return std::nullopt;
}

std::array<int,2> connected_trade_sockets(std::string_view transport) {
  std::array<int,2> endpoints{};
  if (transport=="unix") {
    assert(::socketpair(AF_UNIX,SOCK_STREAM,0,endpoints.data())==0);
    return endpoints;
  }
  assert(transport=="tcp");
  const int listener=::socket(AF_INET,SOCK_STREAM,0);
  assert(listener>=0);
  sockaddr_in address{};
  address.sin_family=AF_INET;
  address.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
  assert(::bind(listener,reinterpret_cast<sockaddr*>(&address),sizeof(address))==0);
  socklen_t length=sizeof(address);
  assert(::getsockname(listener,reinterpret_cast<sockaddr*>(&address),&length)==0);
  assert(::listen(listener,1)==0);
  endpoints[0]=::socket(AF_INET,SOCK_STREAM,0);
  assert(endpoints[0]>=0 && ::connect(endpoints[0],
      reinterpret_cast<const sockaddr*>(&address),length)==0);
  endpoints[1]=::accept(listener,nullptr,nullptr);
  assert(endpoints[1]>=0 && ::close(listener)==0);
  return endpoints;
}

void reject_wrong_source_bound_unix(
    execution_projection::AsyncPartitionStorageOwnerV1& owner,
    const execution::IngressStreamV1& scope,
    const execution::TradeReportV1& report) {
  using Poll=execution_projection::Grc2TradeStreamPollStatusV1;
  using Stream=runtime::StreamMessageStatusV1;
  std::array<int,2> sockets{};
  assert(::socketpair(AF_UNIX,SOCK_STREAM,0,sockets.data())==0);
  runtime::StreamMessagePortV1 sender(sockets[0]);
  runtime::SourceBoundUnixReceiverV1 port(sockets[1],
      {scope.tenant_id,scope.partition_key,scope.producer_id,
       execution::kTradeReportMessageKindV1,::geteuid(),::getegid()});
  assert(port.valid());
  execution_projection::Grc2TradeStreamIngressV1 receiver(scope,1);
  assert(receiver.bind_worker()==runtime::QueueStatusV1::Ok &&
         receiver.bind_owner()==runtime::QueueStatusV1::Ok);
  std::array<std::uint8_t,execution::kTradeReportMessagePayloadSizeV1> payload{};
  const auto encoded=execution::encode_trade_report_message_v1(
      report,scope.epoch,payload);
  assert(encoded);
  auto wrong=*encoded;
  ++wrong.envelope.producer_id;
  assert(sender.queue_send(wrong)==Stream::Queued);
  const auto sent=wait_for<Stream>([&]() -> std::optional<Stream> {
    const auto status=sender.poll_send();
    if (status==Stream::Pending || status==Stream::WouldBlock) return {};
    return status;
  });
  assert(sent==Stream::Sent);
  assert(sender.queue_send(*encoded)==Stream::Queued);
  const auto valid_behind_wrong=wait_for<Stream>([&]() -> std::optional<Stream> {
    const auto status=sender.poll_send();
    if (status==Stream::Pending || status==Stream::WouldBlock) return {};
    return status;
  });
  assert(valid_behind_wrong==Stream::Sent);
  const auto rejected=wait_for<Poll>([&]() -> std::optional<Poll> {
    const auto status=receiver.poll_worker(port);
    if (status==Poll::Pending) return {};
    return status;
  });
  assert(rejected==Poll::Rejected && !port.valid());
  assert(receiver.poll_worker(port)==Poll::Rejected);
  assert(receiver.transfer_one(owner)==
         execution_projection::Grc2TradeTransferStatusV1::Idle);
}

runtime::TcpAuthSourceV1 tcp_trade_source(
    const execution::IngressStreamV1& scope) {
  runtime::TcpAuthSourceV1 source{
      scope.tenant_id,scope.partition_key,scope.producer_id,scope.epoch,
      execution::kTradeReportMessageKindV1,{}};
  source.key.fill(0x69);
  return source;
}

void reject_wrong_authenticated_tcp(
    execution_projection::AsyncPartitionStorageOwnerV1& owner,
    const execution::IngressStreamV1& scope) {
  const auto source=tcp_trade_source(scope);
  for (int mismatch=0;mismatch<3;++mismatch) {
    const auto sockets=connected_trade_sockets("tcp");
    auto wrong=source;
    if (mismatch==0) wrong.key[0]^=1;
    else if (mismatch==1) ++wrong.producer_id;
    else ++wrong.source_epoch;
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(3);
    std::unique_ptr<runtime::TcpAuthSessionV1> server;
    std::thread worker([&] {
      server=runtime::authenticate_tcp_server_v1(sockets[1],source,deadline);
    });
    const auto client=runtime::authenticate_tcp_client_v1(
        sockets[0],wrong,deadline);
    worker.join();
    assert(!client && !server);
  }
  execution_projection::Grc2TradeStreamIngressV1 receiver(scope,1);
  assert(receiver.bind_worker()==runtime::QueueStatusV1::Ok &&
         receiver.bind_owner()==runtime::QueueStatusV1::Ok);
  assert(receiver.transfer_one(owner)==
         execution_projection::Grc2TradeTransferStatusV1::Idle);

  const auto tampered_sockets=connected_trade_sockets("tcp");
  const int raw_descriptor=::dup(tampered_sockets[0]);
  assert(raw_descriptor>=0);
  std::unique_ptr<runtime::TcpAuthSessionV1> authenticated_server;
  const auto second_deadline=std::chrono::steady_clock::now()+
      std::chrono::seconds(3);
  std::thread second_worker([&] {
    authenticated_server=runtime::authenticate_tcp_server_v1(
        tampered_sockets[1],source,second_deadline);
  });
  auto authenticated_client=runtime::authenticate_tcp_client_v1(
      tampered_sockets[0],source,second_deadline);
  second_worker.join();
  assert(authenticated_client && authenticated_server);
  runtime::StreamMessagePortV1 raw(raw_descriptor);
  runtime::AuthenticatedTcpReceiverV1 checked(
      std::move(authenticated_server));
  std::array<std::uint8_t,execution::kTradeReportMessagePayloadSizeV1+40>
      forged{};
  const runtime::EventEnvelopeV1 event{
      73,scope.tenant_id,scope.partition_key,scope.producer_id,1,0,0,1};
  assert(raw.queue_send(
      {event,execution::kTradeReportMessageKindV1,forged})==
      runtime::StreamMessageStatusV1::Queued);
  const auto sent=wait_for<runtime::StreamMessageStatusV1>(
      [&]() -> std::optional<runtime::StreamMessageStatusV1> {
        const auto status=raw.poll_send();
        if (status==runtime::StreamMessageStatusV1::Pending ||
            status==runtime::StreamMessageStatusV1::WouldBlock) return {};
        return status;
      });
  assert(sent==runtime::StreamMessageStatusV1::Sent);
  const auto rejected=wait_for<execution_projection::Grc2TradeStreamPollStatusV1>(
      [&]() -> std::optional<execution_projection::Grc2TradeStreamPollStatusV1> {
        const auto status=receiver.poll_worker(checked);
        if (status==execution_projection::Grc2TradeStreamPollStatusV1::Pending)
          return {};
        return status;
      });
  assert(rejected==execution_projection::Grc2TradeStreamPollStatusV1::StreamError);
  assert(receiver.transfer_one(owner)==
         execution_projection::Grc2TradeTransferStatusV1::Idle);
}

template<class Submit>
void transfer_authenticated_trade(const execution::IngressStreamV1& scope,
    const execution::TradeReportV1& report,Submit submit) {
  using Poll=execution_projection::Grc2TradeStreamPollStatusV1;
  using Stream=runtime::StreamMessageStatusV1;
  const auto sockets=connected_trade_sockets("tcp");
  const auto source=tcp_trade_source(scope);
  const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(5);
  execution_projection::Grc2TradeStreamIngressV1 receiver(scope,1);
  assert(receiver.bind_owner()==runtime::QueueStatusV1::Ok);
  std::atomic<bool> queued{};
  std::thread worker([&] {
    auto session=runtime::authenticate_tcp_server_v1(sockets[1],source,deadline);
    assert(session);
    runtime::AuthenticatedTcpReceiverV1 port(std::move(session));
    assert(receiver.bind_worker()==runtime::QueueStatusV1::Ok);
    const auto poll=[&] {
      return wait_for<Poll>([&]() -> std::optional<Poll> {
        const auto status=receiver.poll_worker(port);
        if (status==Poll::Pending || status==Poll::Backpressure) return {};
        return status;
      });
    };
    assert(poll()==Poll::Rejected);
    assert(poll()==Poll::Queued);
    assert(receiver.poll_worker(port)==Poll::Backpressure);
    queued.store(true,std::memory_order_release);
    assert(poll()==Poll::Closed);
  });
  {
    auto session=runtime::authenticate_tcp_client_v1(sockets[0],source,deadline);
    assert(session);
    runtime::AuthenticatedTcpSenderV1 sender(std::move(session));
    for (const auto epoch : {scope.epoch+1,scope.epoch}) {
      std::array<std::uint8_t,execution::kTradeReportMessagePayloadSizeV1> payload{};
      const auto message=execution::encode_trade_report_message_v1(
          report,epoch,payload);
      assert(message && sender.queue_send(*message)==Stream::Queued);
      const auto sent=wait_for<Stream>([&]() -> std::optional<Stream> {
        const auto status=sender.poll_send();
        if (status==Stream::Pending || status==Stream::WouldBlock) return {};
        return status;
      });
      assert(sent==Stream::Sent);
    }
    assert(wait_for<bool>([&]() -> std::optional<bool> {
      if (queued.load(std::memory_order_acquire)) return true;
      return {};
    }));
    submit(receiver);
  }
  worker.join();
}

template<class Submit>
void transfer_stream_trade(const execution::IngressStreamV1& scope,
    const execution::TradeReportV1& report,std::string_view transport,Submit submit) {
  using Poll=execution_projection::Grc2TradeStreamPollStatusV1;
  using Queue=runtime::QueueStatusV1;
  constexpr auto frame_size=runtime::kRuntimeMessageHeaderSizeV1+
                            execution::kTradeReportMessagePayloadSizeV1;
  std::array<std::uint8_t,2*frame_size> wire{};
  const auto encode=[&](std::uint64_t epoch,std::span<std::uint8_t> output) {
    std::array<std::uint8_t,execution::kTradeReportMessagePayloadSizeV1> payload{};
    const auto message=execution::encode_trade_report_message_v1(report,epoch,payload);
    assert(message && runtime::encode_runtime_message_v1(*message,output).status==
                          runtime::MessageWireStatusV1::Ok);
  };
  encode(scope.epoch+1,std::span{wire}.first(frame_size));
  encode(scope.epoch,std::span{wire}.last(frame_size));
  const auto endpoints=connected_trade_sockets(transport);
  const auto publisher=::fork();
  assert(publisher>=0);
  if (publisher==0) {
    // Only async-signal-safe calls between fork and _exit.
    ::alarm(8);
    if (::close(endpoints[1])!=0) ::_exit(1);
    std::size_t sent=0;
    while (sent<wire.size()) {
      const auto written=::write(endpoints[0],wire.data()+sent,wire.size()-sent);
      if (written<0 && errno==EINTR) continue;
      if (written<=0) ::_exit(2);
      sent+=static_cast<std::size_t>(written);
    }
    if (::shutdown(endpoints[0],SHUT_WR)!=0) ::_exit(3);
    std::uint8_t reply{};
    ::_exit(::read(endpoints[0],&reply,1)==0 ? 0 : 4);
  }
  assert(::close(endpoints[0])==0);

  execution_projection::Grc2TradeStreamIngressV1 receiver(scope,1);
  assert(receiver.bind_owner()==Queue::Ok);
  std::atomic<bool> queued{};
  std::thread worker([&] {
    const auto drive=[&](auto& port) {
      assert(receiver.bind_worker()==Queue::Ok);
      const auto poll=[&] {
        return wait_for<Poll>([&]() -> std::optional<Poll> {
          const auto status=receiver.poll_worker(port);
          if (status==Poll::Pending || status==Poll::Backpressure) return {};
          return status;
        });
      };
      assert(poll()==Poll::Rejected);
      assert(poll()==Poll::Queued);
      assert(receiver.poll_worker(port)==Poll::Backpressure);
      queued.store(true,std::memory_order_release);
      assert(poll()==Poll::Closed);
    };
    if (transport=="unix") {
      runtime::SourceBoundUnixReceiverV1 port(endpoints[1],
          {scope.tenant_id,scope.partition_key,scope.producer_id,
           execution::kTradeReportMessageKindV1,::geteuid(),::getegid()});
      assert(port.valid());
      drive(port);
    } else {
      runtime::StreamMessagePortV1 port(endpoints[1]);
      drive(port);
    }
  });
  assert(wait_for<bool>([&]() -> std::optional<bool> {
    if (queued.load(std::memory_order_acquire)) return true;
    return {};
  }));
  submit(receiver);
  worker.join();
  int status{};
  assert(::waitpid(publisher,&status,0)==publisher && WIFEXITED(status) &&
         WEXITSTATUS(status)==0);
}

enum class CandidateMode {
  Historical,Live,WrongEpoch,ReplacedBeforeClaim,ReplacedBeforeIngress,
  RestartBeforeClaim,RestartAfterClaim,LiveRestartBeforeClaim,LiveRestartAfterClaim,
  PromotedReady,PromotedGroupedRecovery,PromotedActiveCorrection,PromotedIngressTamper,
  PromotedWrongSession,PromotedOverLimit,PromotedCorrectionCapacity,PromotedCorrectionRevoked,
  PromotedCorrectionRouteRevoked,PromotedCorrectionAnchorRevoked,
  PromotedCorrectionWitnessRevoked,CommonReady,
  CommonFenced,LiveDurableFill,LiveInterruptedDurableFill,LiveInterruptedFillIntent,
  LiveMissingFillHold,LiveRevokedFill,LiveFullExecutionCapacity,
  PromotedActiveReplace,PromotedSuccessiveCorrections,
  PromotedSuccessiveCorrectionRecovery
};

struct RolloutArtifacts {
  std::filesystem::path plugin,helper;
};
struct CommonArtifacts {
  std::filesystem::path module,helper;
  std::vector<std::filesystem::path> approval_paths;
  std::filesystem::path qd_path{},gqp_path{},reference_path{},fence_path{};
};

strategy_sim::RolloutConfirmationCutV1 approve_rollout_stage(
    strategy_sim::DurableRolloutPolicyV1& ledger,
    const std::filesystem::path& approval,
    const strategy_sim::RolloutPolicyV1& policy) {
  using strategy_sim::DurableRolloutApprovalV1;
  assert(ledger.append(policy));
  const auto proposed=ledger.confirmation_cut();
  assert(proposed && DurableRolloutApprovalV1::publish(approval,*proposed));
  const auto confirmed=DurableRolloutApprovalV1::read(approval);
  assert(confirmed && ledger.attach_confirmed_cut(*confirmed));
  return *confirmed;
}

constexpr auto kFirstSeededRoute=10'000U;
constexpr std::size_t kMaxSoakPairs=20'000;
constexpr std::size_t kMaxPackedHistoryPairs=
    (32U*1024U*1024U)/(2*ems::Gro2FrameV1{}.size());
static_assert(kMaxPackedHistoryPairs==41'527);
// Both Risk/OMS states reserve 2*N+1 receipts, the ingress recovery limit
// is N+1, and both capacities must fit the 65,536-entry protocol ceiling.
static_assert(2*kMaxSoakPairs+1<=65'536);

constexpr std::size_t first_seeded_route(std::size_t offered) {
  // The original fixture uses 10,000 for both the plan and the risk token.
  // Keep those bytes for existing trials. New plans start at 86 and tokens at 1.
  return offered<=5'000 ? kFirstSeededRoute : 1'000'000U;
}
static_assert(first_seeded_route(5'000)>85+5'000);
static_assert(first_seeded_route(kMaxSoakPairs)>85+kMaxSoakPairs);

template<class Emit>
void terminal_frames(std::size_t pairs,Emit emit) {
  std::uint64_t random=0x7187fda3a28b3c91ULL;
  for (std::size_t i=0;i<pairs;++i) {
    const auto id=first_seeded_route(g_persistent_worker_pairs)+i;
    ems::Gro2RecordV1 ready;
    ready.kind=ems::Gro2KindV1::Ready;
    for (std::size_t field=0;field<46;++field) ready.fields[field]=field+1;
    ready.fields[0]=id;
    ready.fields[10]=id;
    ready.fields[11]=1;
    ready.fields[26]=0;
    if (g_varied_history) {
      // Exercise irregular columns without changing plan or admission IDs.
      for (auto field:{1,2,3,4,5,13,14,15,16,17,24,25}) {
        random^=random<<13;
        random^=random>>7;
        random^=random<<17;
        ready.fields[field]=random;
      }
    }
    ems::Gro2RecordV1 unknown;
    unknown.kind=ems::Gro2KindV1::Unknown;
    unknown.fields[0]=id;
    for (const auto& record:{ready,unknown}) {
      const auto encoded=ems::encode_gro2(record);
      assert(encoded);
      emit(*encoded);
    }
  }
}

void seed_terminal_routes(const std::filesystem::path& path,std::size_t pairs,
                          std::ios::openmode mode=std::ios::out) {
  std::ofstream out(path,std::ios::binary|mode);
  terminal_frames(pairs,[&](const auto& bytes) {
    out.write(reinterpret_cast<const char*>(bytes.data()),bytes.size());
  });
  out.close();
  assert(out);
  const int descriptor=::open(path.c_str(),O_WRONLY|O_CLOEXEC);
  assert(descriptor>=0 && ::fsync(descriptor)==0 && ::close(descriptor)==0);
}

execution_projection::PartitionRouteContinuationV1 create_soak_route_history(
    const std::filesystem::path& routes,std::size_t active_segment_frames) {
  const auto directory=routes.parent_path();
  std::optional<ems::Gro2WriterRetirementV1> retired;
  const auto witness_path=g_soak_witness ?
      directory.parent_path()/"independent.g2h" : std::filesystem::path{};
  if (g_packed_history) {
    std::vector<std::uint8_t> frames;
    frames.reserve(2*g_soak_history_pairs*ems::Gro2FrameV1{}.size());
    terminal_frames(g_soak_history_pairs,[&](const auto& bytes) {
      frames.insert(frames.end(),bytes.begin(),bytes.end());
    });
    std::array<std::uint8_t,32> digest{};
    assert(runtime::plugin_sha256_bytes_v1(frames,digest));
    retired=g_soak_quorum ?
        ems::publish_gro2_packed_genesis_v1(
            routes,frames,digest,active_segment_frames,witness_path,*g_soak_quorum) :
        ems::publish_gro2_packed_genesis_v1(
            routes,frames,digest,active_segment_frames,witness_path);
    assert(retired && retired->snapshot.archive.packed_bytes);
  } else {
    seed_terminal_routes(routes,g_soak_history_pairs);
    ems::Gro2WalV1 writer(routes,ems::Gro2WalOpenModeV1::RecoverExisting);
    assert(writer.healthy());
    const auto prefix=ems::publish_gro2_prefix_checkpoint_v1(
        directory/"soak-prefix.g2p",writer);
    assert(prefix && prefix->cut.byte_cut==2*g_soak_history_pairs*ems::Gro2FrameV1{}.size());
    const auto archive=ems::publish_gro2_segment_archive_v1(
        directory/"soak-archive",g_soak_archive_frames,*prefix,writer);
    assert(archive);
    const auto split=ems::publish_gro2_split_snapshot_v1(
        directory/"soak-frozen.gro2",*archive,writer,active_segment_frames);
    assert(split);
    retired=ems::retire_gro2_writer_v1(*split,writer);
    assert(retired);
  }
  const auto manifest_path=directory/"soak-routes.g2m";
  std::optional<ems::Gro2ContinuationCutStoreReceiptV1> initial;
  {
    ems::Gro2WalV1 active(*retired,ems::Gro2WalOpenModeV1::CreateNew);
    assert(active.healthy());
    const auto publish=g_tip_soak ? ems::publish_gro2_witnessed_tip_v1 :
                                    ems::publish_gro2_continuation_cut_store_v1;
    initial=publish(ems::gro2_manifest_cut_path_v1(manifest_path,0),active);
    assert(initial);
  }
  const auto manifest=ems::publish_gro2_continuation_manifest_v1(
      manifest_path,*retired,*initial,witness_path);
  assert(manifest && manifest->witness.has_value()==g_soak_witness);
  if (g_soak_witness) assert(std::filesystem::file_size(witness_path)==
      (g_soak_quorum && g_soak_quorum->reserved_append ? 264u : 232u));
  return {*retired,{}, {},*manifest};
}

using PlanPause=execution_projection::detail::Grc2PlanPauseV1;
PlanPause g_ingress_pause{PlanPause::Off};
enum class PlanFault { Revocation,Route,External,ExternalAndRoute };
PlanFault g_plan_fault{PlanFault::Revocation};
enum class ReportEvidence { Anchor,Decision,Reference,Manifest,Registry };
ReportEvidence g_report_evidence{ReportEvidence::Anchor};
enum class FenceWait { Off,Unhooked,PauseOnly,NotifyOnly };
FenceWait g_fence_wait{FenceWait::Off};

// Count each full comparison against the packed archive, including the
// comparisons inside an append. A G2W4 run cannot substitute an idle audit.
void verify_active_archive_checks(const ems::Gro2SplitSnapshotV1& source,
    const ems::Gro2ReadMetricsV1& reads,std::uint64_t checks) {
  assert(source.quorum.cluster_id && source.archive.packed_bytes && !reads.historical_ready_reads);
  if (source.quorum.archive_window_ms) {
    assert(reads.tiered_checks==checks && !reads.archive_compare_bytes);
  } else {
    if (reads.archive_compare_bytes!=checks*source.archive.packed_bytes)
      std::fprintf(stderr,"archive expected=%llu actual=%llu packed=%llu\n",
          static_cast<unsigned long long>(checks),static_cast<unsigned long long>(reads.archive_compare_bytes),
          static_cast<unsigned long long>(source.archive.packed_bytes));
    assert(!reads.tiered_checks && !reads.audit_runs && !reads.audit_payload_bytes &&
           reads.archive_compare_bytes==checks*source.archive.packed_bytes &&
           reads.archive_bytes_returned>=reads.archive_compare_bytes);
  }
}

// A successful Plan read during fill resolution cannot authorize a later
// completion across a pause. Keep the plan in the active generation so this
// exercises each policy's ordinary, non-rotating checks.
void verify_quorum_fault_before_ingress_completion(
    execution_projection::PartitionStorageConfigV1 config,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const execution_flow::DurableSourceManifestV1& manifest,
    const trading_sim::RiskOmsCommandV1& command) {
  using namespace execution_projection;
  using Tick=runtime::EventLoopTickStatusV1;
  const auto& history=*config.route->continuation;
  const auto& source=history.retirement.snapshot;
  assert(history.process_backend && history.manifest && history.manifest->witness &&
         history.manifest->quorum_genesis && g_soak_quorum && source.quorum==*g_soak_quorum &&
         source.active_segment_frames>2);
  const auto active=ems::gro2_continuation_path_v1(source.source_path,0);
  const auto snapshot=[&] {
    return std::array{read_fixture_bytes(active),read_fixture_bytes(history.manifest->path),
        read_fixture_bytes(history.manifest->initial.path),
        read_fixture_bytes(history.manifest->witness->path),read_fixture_bytes(config.ingress_path)};
  };
  std::atomic<bool> pause{true},entered{};
  config.hooks={};
  const bool completion=g_ingress_pause==PlanPause::Off;
  const bool binding=g_ingress_pause==PlanPause::Binding;
  auto& plan_pause=execution_projection::detail::grc2_plan_pause;
  plan_pause.store(g_ingress_pause,std::memory_order_release);
  if (completion) {
    config.hooks.pause_after_ingress_resolution=&pause;
    config.hooks.ingress_resolution_entered=&entered;
  }
  {
    ExecutionRecoveryFixture data(config,registry,manifest,2);
    gateway_sim::AsyncSimulatedGatewayV1 gateway(data.claims,1,nullptr,nullptr,nullptr,31);
    assert(gateway.start()==gateway_sim::AsyncGatewayStartStatusV1::Ready &&
           gateway.bind_response_owner() &&
           data.recovery.recover()==CausalRecoveryStatusV1::Ready);
    const runtime::EventEnvelopeV1 initial{701,1,7,90,1,86,0,1};
    const std::array commands{CausalSimulationCommandV1{
        {301,1,7,20,1,301,201,1},command,86,0,31,702,602,4,100}};
    runtime::InMemoryPartitionExecutorV1 executor(1,7,20,1,2);
    assert(executor.bind_producer());
    OwnerCausalExecutionLoopV1 owner(executor,data.gate,data.storage,gateway,
                                     data.projection,initial,commands);
    assert(owner.bind_owner());
    ScheduledCausalOwner schedule(owner);
    ems::reset_gro2_read_metrics_v1();
    assert(owner.tick().status==Tick::Scheduled &&
           owner.try_submit(commands[0].event)==runtime::PartitionSubmitStatusV1::Accepted);
    schedule.request_stop();
    assert(wait_for<bool>([&]() -> std::optional<bool> {
      if (entered.load(std::memory_order_acquire) ||
          plan_pause.load(std::memory_order_acquire)==PlanPause::Entered) return true;
      const auto status=schedule.tick().status;
      assert(status!=Tick::Faulted && status!=Tick::Stopped);
      return {};
    }));
    // Bootstrap adds two Retained requests. G2W4 has already performed its
    // independent Ready completion check, but the fill completion is pending.
    const auto reads=ems::gro2_read_metrics_v1();
    const auto remaining=completion ? 0u : binding ? 3u : 1u;
    const auto ready_completion=source.quorum.archive_window_ms ? 0u : 1u;
    assert(reads.process_requests==16+ready_completion-remaining &&
           reads.quorum_transactions==20+ready_completion-remaining &&
           reads.active_ready_reads==9-remaining);
    verify_active_archive_checks(source,reads,15+ready_completion-remaining);
    const auto cut=data.projection.applied_cut();
    assert(cut && cut->source.prefix.sequence==1 && data.projection.authority_generation()==1 &&
           !data.storage.queue_snapshot().completions && !owner.last_completion() &&
           !data.claims.pending() && data.state.reserved_lots({1,10,99})==4);
    const auto durable=snapshot();
    assert(durable.front().size()==2*ems::Gro2FrameV1{}.size() &&
           (binding ? durable.back().size()==cut->source.prefix.byte_size :
                      durable.back().size()>cut->source.prefix.byte_size));
    const auto release=[&] {
      assert(!data.storage.queue_snapshot().completions);
      plan_pause.store(PlanPause::Off,std::memory_order_release);
      pause.store(false,std::memory_order_release);
      // Wait for the revocation itself before polling, not just the fault bit.
      assert(wait_for<bool>([&]() -> std::optional<bool> {
        if (data.storage.queue_snapshot().completions==1) return true;
        return {};
      }));
      assert(data.storage.faulted() && schedule.tick().status==Tick::Faulted);
    };
    const auto damage_unknown=[&] {
      // The Unknown frame, outside the Ready record returned by Plan.
      with_in_place_change(active,durable.front().size()-1,false,release);
    };
    const auto damage_evidence=[&](const auto& check) {
      switch (g_report_evidence) {
        case ReportEvidence::Anchor:
          return with_in_place_change(config.anchor_path,0,false,check);
        case ReportEvidence::Decision:
          return with_in_place_change(config.route->decision_path,0,false,check);
        case ReportEvidence::Reference:
          return with_in_place_change(config.route->reference_path,0,false,check);
        // Change the registered producer under the same inode, with a valid CRC.
        case ReportEvidence::Manifest:
          return with_in_place_change(manifest.path(),37,true,check);
        case ReportEvidence::Registry:
          return with_in_place_change(registry.path(),25,true,check);
      }
    };
    switch (g_plan_fault) {
      case PlanFault::Revocation:
        assert(ems::report_gro2_range_fault_v1(history.retirement,*history.manifest));
        assert(snapshot()==durable);
        release();
        break;
      case PlanFault::Route:
        damage_unknown();
        break;
      case PlanFault::External: {
        ems::reset_gro2_read_metrics_v1();
        damage_evidence(release);
        const auto closing=ems::gro2_read_metrics_v1();
        assert(closing.process_requests==1 && closing.quorum_transactions==1 &&
               closing.active_ready_reads==1);
        verify_active_archive_checks(source,closing,1);
        break;
      }
      case PlanFault::ExternalAndRoute:
        damage_evidence(damage_unknown);
        break;
    }
    const auto unresolved=owner.unresolved_current();
    assert(unresolved && unresolved->event.event_id==commands[0].event.event_id &&
           unresolved->stage==CausalSimulationStageV1::WaitTrade &&
           !owner.completed_commands() && !owner.last_completion() &&
           !data.projection.applied_cut() && data.projection.authority_generation()==2 &&
           data.state.position_lots(1,10,99)==0 && data.state.order_view(1,902)->executed==0 &&
           data.state.reserved_lots({1,10,99})==4);
    data.storage.stop();
    gateway.stop();
    assert(!data.claims.pending() && !gateway.try_poll());
    auto after=snapshot();
    if (binding) {
      assert(after.back().size()>durable.back().size());
      after.back().resize(durable.back().size()); // verify the raw suffix on reopen
    }
    assert(after==durable);
  }
  if (binding) {
    const auto& genesis=config.binding.ingress_genesis;
    execution::ExecutionIngressJournal reopened(config.ingress_path,genesis.stream,{},
        execution::IngressOpenMode::RecoverExisting,genesis.file);
    const auto raw=reopened.validated_unclassified_raw_cut();
    assert(reopened.recovery_status()==execution::JournalRecoveryStatus::UnclassifiedRaw &&
           raw && raw->sequence==2 && raw->event_id==702 && reopened.ledger().snapshot().empty());
  }
  // External evidence damage cannot grant a completion or quarantine a healthy
  // GRO2 range. A simultaneous Unknown fault must remain latched after repair.
  assert(ems::Gro2ContinuationManifestV1::audit_quorum_v1(*history.manifest,history.retirement).has_value()==
         (g_plan_fault==PlanFault::External));
}

// Exercise the actual owner publication fence after the process has synced
// Unknown in a new generation. Keep the consumer paused so that pending()==0
// cannot be satisfied by a claim which has already been consumed.
void verify_process_witness_before_gateway(
    execution_projection::PartitionStorageConfigV1 config,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const execution_flow::DurableSourceManifestV1& manifest,
    const trading_sim::RiskOmsCommandV1& command) {
  using namespace execution_projection;
  using Submit=PartitionStorageSubmitStatusV1;
  using Done=PartitionStorageCompletionStatusV1;
  constexpr std::uint64_t plan=86,session=31;
  constexpr auto frame_bytes=ems::Gro2FrameV1{}.size();
  const auto& history=*config.route->continuation;
  const auto& source=history.retirement.snapshot;
  const bool reservation=g_ingress_pause==PlanPause::Reservation;
  const bool locked=g_ingress_pause==PlanPause::Publication;
  const bool waiting=g_fence_wait!=FenceWait::Off;
  const bool active=reservation || locked || waiting;
  auto& plan_pause=execution_projection::detail::grc2_plan_pause;
  plan_pause.store(waiting ? PlanPause::BeforeFence : g_ingress_pause,std::memory_order_release);
  assert((history.process_backend || g_local_storage_fault) &&
         history.manifest && history.manifest->witness &&
         source.active_segment_frames==(active ? 4u : 1u));
  assert((history.manifest->quorum_genesis!=0)==g_soak_quorum.has_value());
  if (g_soak_quorum) assert(source.quorum==*g_soak_quorum);
  const auto& witness=history.manifest->witness->path;
  const auto displaced=witness.parent_path()/"original.g2h";
  const std::array files{witness,history.manifest->path,history.manifest->initial.path,
      ems::gro2_manifest_cut_path_v1(history.manifest->path,1),
      ems::gro2_continuation_path_v1(source.source_path,0),
      ems::gro2_continuation_path_v1(source.source_path,1),config.grc2_path,config.ingress_path};
  const auto snapshot=[&] {
    std::array<std::vector<char>,files.size()> bytes;
    for (std::size_t i=0;i<files.size();++i) {
      if ((active || g_monitor_completion || g_seal_timeout) && (i==3 || i==5)) assert(!std::filesystem::exists(files[i]));
      else bytes[i]=read_fixture_bytes(files[i]);
    }
    return bytes;
  };
#if defined(__APPLE__)
  if (g_protected_fault) {
    // The packed source has identical contents but is not the selected replica.
    const auto& archive=source.archive;
    const ems::Gro2PrefixCutV1 other{archive.source.device,archive.source.inode,
        archive.packed_bytes,archive.segments.front().sha256};
    const auto path=history.start_permit->path.parent_path()/"wrong-origin";
    const auto wrong=ems::publish_gro2_protected_payload_v1(source.source_path,other,path);
    assert(wrong);
    auto copy=config;
    auto& signal=copy.route->continuation->storage_fault;
    signal=std::make_shared<RouteStorageFaultV1>(ems::Gro2PayloadWatchV1::bind(*wrong,other));
    assert(!signal->failed());
    const auto initial=read_fixture_bytes(history.start_permit->path);
    ExecutionRecoveryFixture denied(copy,registry,manifest,2);
    const auto status=denied.storage.start();
    assert(::chflags(path.c_str(),0)==0);
    assert(status==PartitionStorageStartStatusV1::SourceUnavailable && signal->failed() &&
           !denied.storage.owner_ready() && !denied.claims.pending() &&
           read_fixture_bytes(history.start_permit->path)==initial);
  }
#endif
  int control[2]{-1,-1},ack[2]{-1,-1};
  pid_t provider=-1;
  if (g_external_monitor) {
    {
      auto pending=RouteStorageMonitorV1::create(*history.start_permit);
      assert(pending.receiver && pending.reporter);
      const int held=::open(history.start_permit->path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
      assert(held>=0 && ::flock(held,LOCK_SH|LOCK_NB)==0);
      assert(!pending.reporter->report());
      assert(::close(held)==0 && pending.reporter->report());
      auto vetoed=config;
      vetoed.route->continuation->storage_fault=
          std::make_shared<RouteStorageFaultV1>(std::move(pending.receiver));
      ExecutionRecoveryFixture denied(vetoed,registry,manifest,2);
      assert(denied.storage.start()==PartitionStorageStartStatusV1::SourceUnavailable &&
             denied.storage.faulted() && std::filesystem::file_size(history.start_permit->path)==48);
    }
    if (g_checked_monitor) {
      auto unpaired=RouteStorageMonitorV1::checked_tracking(
          *history.start_permit,source,std::chrono::milliseconds(750),std::chrono::milliseconds(40));
      assert(unpaired.receiver && unpaired.reporter);
      RouteStorageFaultV1 missing(std::move(unpaired.receiver));
      assert(missing.failed());
    }
    auto channel=g_checked_monitor ? RouteStorageMonitorV1::checked_tracking(
        *history.start_permit,source,std::chrono::milliseconds(750),std::chrono::milliseconds(40)) :
        g_monitor_seal ? RouteStorageMonitorV1::tracking(
        *history.start_permit,source,std::chrono::milliseconds(750)) :
        RouteStorageMonitorV1::create(*history.start_permit,
        std::chrono::milliseconds(g_monitor_stall ? 500 : 0));
    assert(channel.receiver && channel.reporter);
    auto wrong=*history.start_permit;
    assert(channel.receiver->matches(wrong));
    ++wrong.serial;
    assert(!channel.receiver->matches(wrong));
    wrong=*history.start_permit;
    wrong.approved_witness.back()^=1;
    assert(!channel.receiver->matches(wrong));
    const auto& archive=source.archive;
    const auto& copy=archive.segments.front();
    const ems::Gro2PrefixCutV1 original{archive.source.device,archive.source.inode,
        archive.packed_bytes,copy.sha256};
    const auto mirror=history.start_permit->path.parent_path()/"monitor-prefix";
    std::optional<ems::Gro2ProtectedPayloadV1> protected_copy;
    if (g_monitor_event) {
      const ems::Gro2PrefixCutV1 replica{copy.file.device,copy.file.inode,archive.packed_bytes,copy.sha256};
      protected_copy=g_monitor_seal ?
          ems::publish_gro2_protected_payload_v1(archive.path/"0.gro2",replica,mirror) :
          ems::publish_gro2_protected_payload_v1(source.source_path,original,mirror);
      assert(protected_copy);
    }
    assert(::pipe(control)==0 && ::pipe(ack)==0);
    provider=::fork();
    assert(provider>=0);
    if (!provider) {
      channel.receiver.reset();
      ::close(control[1]);
      ::close(ack[0]);
      char command{};
      if (g_monitor_seal) {
        if (!channel.reporter->arm(*protected_copy) || ::write(ack[1],"R",1)!=1) ::_exit(10);
        const auto veto=wait_for<bool>([&]() -> std::optional<bool> {
          if (g_checked_monitor) {
            pollfd cmd{control[0],POLLIN,0};
            if (::poll(&cmd,1,0)==1) {
              if (g_queued_event!=QueuedEvent::None) {
                // Stay alive but do not poll the provider watch again until
                // the owner has independently refused publication.
                if (channel.reporter->registered()!=3 ||
                    ::read(control[0],&command,1)!=1 || command!='V' ||
                    ::write(ack[1],"A",1)!=1 ||
                    ::read(control[0],&command,1)!=1 || command!='Q') ::_exit(18);
                ::_exit(!channel.reporter->renew() && channel.reporter->report() ? 0 : 19);
              }
              if (g_revoke_offer) {
                // Owner already has the reply and holds the shared fence.
                // Veto now, confirm drainage only after its refusal.
                if (channel.reporter->registered()!=3 ||
                    ::read(control[0],&command,1)!=1 || command!='V' ||
                    channel.reporter->report() || ::write(ack[1],"A",1)!=1 ||
                    ::read(control[0],&command,1)!=1 || command!='Q') ::_exit(16);
                ::_exit(channel.reporter->report() ? 0 : 17);
              }
              // The provider is still responsive and has seen the new seal.
              // Hold only the next reply until publication has been refused.
              const auto count=channel.reporter->checks();
              if (channel.reporter->registered()!=3 || count<3 ||
                  ::read(control[0],&command,1)!=1 || command!='V' ||
                  !channel.reporter->renew() || ::write(ack[1],"A",1)!=1 ||
                  ::read(control[0],&command,1)!=1 || command!='Q') ::_exit(14);
              // The lease is still live. A late reply must not revive the owner.
              ::_exit(channel.reporter->renew() && channel.reporter->checks()==count+1 ? 0 : 15);
            }
          }
          if (g_seal_timeout && channel.reporter->registered()==2) {
            // Alive and holding all descriptors, but no acknowledgement
            // for the next seal. Resume only after isolation.
            if (::read(control[0],&command,1)!=1 || command!='Q') ::_exit(12);
            ::_exit(channel.reporter->renew() || channel.reporter->registered()!=2 ? 13 : 0);
          }
          if (!channel.reporter->renew()) return true;
          return {};
        });
        if (!veto || channel.reporter->registered()!=3) ::_exit(11);
      } else if (g_monitor_event) {
        auto watch=ems::Gro2PayloadWatchV1::bind(*protected_copy,original);
        if (!watch || !watch->cover(source.source_path,original) ||
            ::write(ack[1],"R",1)!=1) ::_exit(4);
        const auto event=wait_for<bool>([&]() -> std::optional<bool> {
          if (!watch->unchanged()) return true;
          return {};
        });
        if (!event) ::_exit(5);
      } else {
        if (g_monitor_stall) {
          pollfd commands{control[0],POLLIN,0};
          while (::poll(&commands,1,25)==0) if (!channel.reporter->renew()) ::_exit(8);
        }
        if (::read(control[0],&command,1)!=1 || command!='V') ::_exit(6);
      }
      if (g_monitor_stall) {
        if (::write(ack[1],"A",1)!=1 || ::read(control[0],&command,1)!=1 || command!='Q')
          ::_exit(7);
        ::_exit(channel.reporter->renew() ? 9 : 0);
      }
      if (!channel.reporter->report() || !channel.reporter->report() ||
          ::write(ack[1],"A",1)!=1) ::_exit(2);
      // Remain alive until the owner observes the veto.
      ::_exit(::read(control[0],&command,1)==1 && command=='Q' ? 0 : 3);
    }
    channel.reporter.reset();
    assert(::close(control[0])==0 && ::close(ack[1])==0);
    if (g_monitor_event) {
      char confirm{};
      assert(::read(ack[0],&confirm,1)==1 && confirm=='R');
    }
    if (g_checked_monitor) {
      // The local kernel queue belongs to the owner process, not the child.
      auto watch=ems::Gro2PayloadWatchV1::bind(*protected_copy,protected_copy->origin);
      assert(watch);
      config.route->continuation->storage_fault=
          std::make_shared<RouteStorageFaultV1>(std::move(channel.receiver),std::move(watch));
    } else {
      config.route->continuation->storage_fault=
          std::make_shared<RouteStorageFaultV1>(std::move(channel.receiver));
    }
  }
  int crash_pipe[2]{-1,-1};
  if (g_local_owner_crash) {
    // Reject wrong or inaccessible permits before touching the route. Each
    // attempt has a separate in-memory signal, as on a supervisor restart.
    const auto& original=*history.start_permit;
    const auto initial=read_fixture_bytes(original.path);
    assert(initial.size()==48);
    const auto reject=[&](auto change,PartitionStorageStartStatusV1 expected) {
      auto copy=config;
      auto& route=*copy.route->continuation;
      route.storage_fault=std::make_shared<RouteStorageFaultV1>();
      change(route);
      ExecutionRecoveryFixture denied(copy,registry,manifest,2);
      assert(denied.storage.start()==expected && !denied.storage.owner_ready() &&
             !denied.claims.pending() && !denied.storage.try_poll());
      if (expected==PartitionStorageStartStatusV1::SourceUnavailable)
        assert(denied.storage.faulted());
    };
    using Start=PartitionStorageStartStatusV1;
    if (!history.manifest->initial.witnessed_tip) {
      reject([](auto& r) { r.parallel_history=true; },Start::InvalidConfig);
    } else if (history.parallel_history) {
      reject([](auto& r) { r.manifest->initial.witnessed_tip=false; },Start::InvalidConfig);
      reject([](auto& r) { r.process_backend=true; },Start::InvalidConfig);
    }
    reject([](auto& r) { r.start_permit.reset(); },Start::InvalidConfig);
    reject([](auto& r) { r.storage_fault.reset(); },Start::InvalidConfig);
    reject([](auto& r) { ++r.start_permit->serial; },Start::SourceUnavailable);
    reject([](auto& r) { ++r.start_permit->file.inode; },Start::SourceUnavailable);
    reject([](auto& r) { ++r.manifest->file.inode; },Start::SourceUnavailable);
    reject([](auto& r) { ++r.manifest->witness->file.inode; },Start::SourceUnavailable);
    reject([](auto& r) { r.start_permit->path+=".missing"; },Start::SourceUnavailable);
    const auto alias=original.path.parent_path()/"alias";
    std::filesystem::create_symlink(original.path,alias);
    reject([&](auto& r) { r.start_permit->path=alias; },Start::SourceUnavailable);
    assert(std::filesystem::remove(alias));
    std::filesystem::create_hard_link(original.path,alias);
    reject([](auto&) {},Start::SourceUnavailable);
    assert(std::filesystem::remove(alias));
    assert(read_fixture_bytes(original.path)==initial);

    reject([](auto& r) { r.start_permit->approved_witness.back()^=1; },
           Start::SourceUnavailable);
    assert(read_fixture_bytes(original.path)==initial);
    assert(::pipe(crash_pipe)==0);
    const auto child=::fork();
    assert(child>=0);
    if (child>0) {
      assert(::close(crash_pipe[1])==0);
      kill_at_child_witness(child,crash_pipe[0],73);
      assert(!history.storage_fault->failed());
      auto consumed=initial;
      consumed.push_back(1);
      assert(read_fixture_bytes(original.path)==consumed);
      const auto before=snapshot();
      if (g_tip_soak) {
        assert(before[2].size()==120 && before[3].size()==120 &&
               before[2][3]=='2' && before[3][3]=='2');
      }
      reject([](auto&) {},Start::SourceUnavailable);
      assert(snapshot()==before && read_fixture_bytes(original.path)==consumed);
      // Simulate an independently approved restart at the successor.
      // Replace only the witness contents in place with an actual prior
      // generation. Its inode and length are unchanged. Reject before
      // consuming a fresh permit or touching the transaction journals.
      auto fresh=original;
      fresh.path+=".second";
      ++fresh.serial;
      auto second=initial;
      second.back()=18;
      const int fd=::open(fresh.path.c_str(),O_CREAT|O_EXCL|O_WRONLY|O_CLOEXEC,0600);
      struct stat info{};
      assert(fd>=0 && ::write(fd,second.data(),second.size())==48 &&
             ::fsync(fd)==0 && ::fstat(fd,&info)==0 && ::close(fd)==0);
      fresh.file={static_cast<std::uint64_t>(info.st_dev),info.st_ino};
      assert(before[0].size()==fresh.approved_witness.size());
      std::copy(before[0].begin(),before[0].end(),fresh.approved_witness.begin());
      assert(fresh.approved_witness!=original.approved_witness);
      const auto restore=[&](const auto& image) {
        const int out=::open(witness.c_str(),O_WRONLY|O_CLOEXEC);
        assert(out>=0 && ::pwrite(out,image.data(),image.size(),0)==232 &&
               ::fsync(out)==0 && ::close(out)==0);
      };
      restore(original.approved_witness);
      const auto rolled=snapshot();
      reject([&](auto& r) { r.start_permit=fresh; },Start::SourceUnavailable);
      assert(snapshot()==rolled && read_fixture_bytes(fresh.path)==second);
      restore(fresh.approved_witness);
      assert(snapshot()==before);
      {
        // Reconcile without admitting a writer through the owner or sending a claim.
        ems::Gro2ContinuationManifestV1 publication(*history.manifest,history.retirement);
        const auto selected=publication.latest();
        assert(selected && selected->chain.sealed.size()==1);
        ems::Gro2ContinuationCutStoreV1 cuts(selected->store);
        const auto cut=cuts.latest();
        assert(cut && publication.witness_matches(*cut));
        ems::Gro2WalV1 audit(selected->chain,*cut);
        const auto evidence=audit.capture_unknown(plan);
        assert(evidence && evidence->ready.fields[46]==session && snapshot()==before);
      }
      // Reconciliation approved a new start. Both replays must observe
      // the same Unknown without enqueueing another Gateway operation.
      auto restart=config;
      restart.hooks={};
      restart.route->continuation->start_permit=fresh;
      if (g_monitor_recovery) {
        auto channel=RouteStorageMonitorV1::create(fresh);
        assert(channel.receiver && channel.reporter);
        auto signal=std::make_shared<RouteStorageFaultV1>(std::move(channel.receiver));
        restart.route->continuation->storage_fault=signal;
        std::atomic<bool> hold{true},validating{};
        restart.hooks.pause_before_recovery_validation=&hold;
        restart.hooks.recovery_validation_entered=&validating;
        ExecutionRecoveryFixture interrupted(restart,registry,manifest,2);
        std::thread revoke([&] {
          assert(wait_for<bool>([&]() -> std::optional<bool> {
            if (validating.load(std::memory_order_acquire)) return true;
            return {};
          }));
          assert(channel.reporter->report());
          const auto veto=wait_for<bool>([&]() -> std::optional<bool> {
            if (signal->failed()) return true;
            return {};
          });
          hold.store(false,std::memory_order_release);
          assert(veto && *veto);
        });
        assert(interrupted.recovery.recover()!=CausalRecoveryStatusV1::Ready);
        revoke.join();
        interrupted.storage.stop();
        assert(interrupted.storage.faulted() && !interrupted.storage.owner_ready() &&
               !interrupted.claims.pending() && snapshot()==before);
        reject([&](auto& r) { r.start_permit=fresh; },Start::SourceUnavailable);
        return;
      }
      restart.route->continuation->storage_fault=std::make_shared<RouteStorageFaultV1>();
      ExecutionRecoveryFixture recovered(restart,registry,manifest,2);
      std::atomic<bool> paused{true};
      gateway_sim::AsyncSimulatedGatewayV1 gateway(
          recovered.claims,1,&paused,nullptr,nullptr,session);
      assert(gateway.start()==gateway_sim::AsyncGatewayStartStatusV1::Ready &&
             gateway.bind_response_owner() &&
             recovered.recovery.recover()==CausalRecoveryStatusV1::Ready);
      const auto permit=recovered.recovery.recovered_route_permit(1);
      assert(permit);
      for (unsigned i=0;i<2;++i) {
        assert(recovered.storage.try_submit_route_claim(plan,*permit,0,session)==Submit::Accepted);
        const auto replay=wait_for<PartitionStorageCompletionV1>(
            [&] { return recovered.storage.try_poll(); });
        assert(replay && replay->kind==PartitionStorageRequestKindV1::RouteClaim &&
               replay->request_id==plan && replay->status==Done::RouteAlreadyUnknown &&
               recovered.storage.owner_ready() && !recovered.claims.pending() &&
               !gateway.try_poll() && recovered.state.position_lots(1,10,99)==0 &&
               recovered.state.reserved_lots({1,10,99})==4 && snapshot()==before);
      }
      recovered.storage.stop();
      gateway.stop();
      second.push_back(1);
      assert(!gateway.try_poll() && !recovered.claims.pending() && snapshot()==before &&
             read_fixture_bytes(fresh.path)==second);
      reject([&](auto& r) { r.start_permit=fresh; },Start::SourceUnavailable);
      return;
    }
    assert(::close(crash_pipe[0])==0);
  }
  // Even an installed hook whose flag is currently clear disables sharing.
  std::atomic<bool> pause_publication{g_fence_wait!=FenceWait::PauseOnly},entered{},pause_pop{true};
  config.hooks={};
  if ((!locked && !waiting) || g_fence_wait==FenceWait::PauseOnly)
    config.hooks.pause_before_gateway_publish=&pause_publication;
  if ((!locked && !waiting) || g_fence_wait==FenceWait::NotifyOnly)
    config.hooks.gateway_publication_entered=&entered;
  RouteStorageMonitorV1::Channel completion;
  if (g_monitor_completion) {
    completion=RouteStorageMonitorV1::create(*history.start_permit);
    assert(completion.receiver && completion.reporter);
    config.route->continuation->storage_fault=
        std::make_shared<RouteStorageFaultV1>(std::move(completion.receiver));
    config.hooks.route_timing_context=completion.reporter.get();
    config.hooks.route_timing=[](void* opaque,PartitionStorageRequestKindV1 kind,
        std::uint64_t,PartitionRouteTimingStageV1 stage) noexcept {
      if (kind==PartitionStorageRequestKindV1::RouteReady &&
          stage==PartitionRouteTimingStageV1::CompletionPublishing)
        assert(static_cast<RouteStorageMonitorV1::Reporter*>(opaque)->report());
    };
  }
  const auto retained=[&] {
    ExecutionRecoveryFixture data(config,registry,manifest,2);
    gateway_sim::AsyncSimulatedGatewayV1 gateway(
        data.claims,1,&pause_pop,nullptr,nullptr,session);
    assert(gateway.start()==gateway_sim::AsyncGatewayStartStatusV1::Ready &&
           gateway.bind_response_owner() &&
           data.recovery.recover()==CausalRecoveryStatusV1::Ready);
    const auto take=[&] {
      return wait_for<PartitionStorageCompletionV1>([&] { return data.storage.try_poll(); });
    };
    const runtime::EventEnvelopeV1 classified{701,1,7,90,1,plan,0,1};
    assert(data.storage.try_submit_non_economic(classified)==Submit::Accepted);
    const auto ingress=take();
    assert(ingress && ingress->status==Done::IngressNoEconomic && ingress->resolved);
    const auto cut=data.projection.apply(*ingress->resolved);
    assert(cut.status==ApplyIngressStatusV1::ClassifiedNoEconomic && cut.cut);
    assert(data.gate.submit(command,*cut.cut).status==Grc2GateSubmitStatusV1::TransportAccepted);
    const auto causal=take();
    assert(causal && causal->status==Done::CausalDurable);
    const auto applied=data.gate.on_completion(*causal);
    assert(applied.status==Grc2GateCompletionStatusV1::BusinessApplied && applied.route_permit);

    ems::reset_gro2_read_metrics_v1();
    assert(data.storage.try_submit_route_ready(plan,*applied.route_permit,0,session)==
           Submit::Accepted);
    if (g_monitor_completion) {
      const auto veto=wait_for<bool>([&]() -> std::optional<bool> {
        if (data.storage.try_poll()) return false;
        if (history.storage_fault->failed()) return true;
        return {};
      });
      assert(veto && *veto && data.storage.faulted() && !data.storage.owner_ready());
      data.storage.stop();
      gateway.stop();
      const auto pending=data.storage.unresolved();
      assert(!data.storage.try_poll() && !data.claims.pending() && !gateway.try_poll() &&
             pending.size()==1 && pending.front().kind==PartitionStorageRequestKindV1::RouteReady &&
             pending.front().request_id==plan &&
             std::filesystem::file_size(files[4])==frame_bytes);
      return snapshot();
    }
    const auto ready=take();
    assert(ready && ready->status==Done::RouteReady);
    // The reporting thread can revoke authority while the publisher waits.
    std::optional<runtime::RetirementPublicationFenceV1> fence;
    if (waiting) fence.emplace();
    if (g_seal_timeout) {
      const auto before=snapshot();
      assert(data.storage.try_submit_route_claim(plan,*applied.route_permit,0,session)==
             Submit::Accepted);
      const auto veto=wait_for<bool>([&]() -> std::optional<bool> {
        if (data.claims.pending() || data.storage.try_poll() || entered.load()) return false;
        if (history.storage_fault->failed()) return true;
        return {};
      });
      assert(veto && *veto && data.storage.faulted() && !data.storage.owner_ready());
      data.storage.stop();
      gateway.stop();
      const auto metrics=ems::gro2_read_metrics_v1();
      const auto pending=data.storage.unresolved();
      assert(!metrics.manifest_commits && metrics.witness_syncs==(source.quorum.reserved_append ? 2u : 1u) &&
             pending.size()==1 && pending.front().kind==PartitionStorageRequestKindV1::RouteClaim &&
             pending.front().request_id==plan && snapshot()==before &&
             !data.claims.pending() && !data.storage.try_poll() && !gateway.try_poll());
      int status{};
      assert(::waitpid(provider,&status,WNOHANG)==0 &&
             ::write(control[1],"Q",1)==1 && ::waitpid(provider,&status,0)==provider &&
             WIFEXITED(status) && WEXITSTATUS(status)==0);
      assert(::close(control[1])==0 && ::close(ack[0])==0);
#if defined(__APPLE__)
      assert(::chflags((history.start_permit->path.parent_path()/"monitor-prefix").c_str(),0)==0);
#endif
      return before;
    }
    assert(data.storage.try_submit_route_claim(plan,*applied.route_permit,0,session)==
           Submit::Accepted);
    if (active) {
      // G2W4 also verifies completion after Ready. Reservation adds two
      // Plan requests, Unknown one append.
      // Either publication hook requires the original extra pre-fence read.
      const auto ready_completion=source.quorum.archive_window_ms ? 0u : 1u;
      const auto requests=ready_completion+
          (reservation ? 4u : g_fence_wait==FenceWait::Unhooked ? 5u : 6u);
      const auto transactions=requests+(reservation ? 2u : 4u);
      assert(wait_for<bool>([&]() -> std::optional<bool> {
        if (g_fence_wait==FenceWait::NotifyOnly ?
            entered.load(std::memory_order_acquire) :
            plan_pause.load(std::memory_order_acquire)==PlanPause::Entered) return true;
        return {};
      }));
      const auto counts=ems::gro2_read_metrics_v1();
      assert(counts.process_requests==requests && counts.quorum_transactions==transactions &&
             counts.witness_syncs==(reservation ? 1u : 2u)*(source.quorum.reserved_append ? 2u : 1u) && !counts.manifest_commits &&
             !data.storage.try_poll() && !data.claims.pending() && !gateway.try_poll());
      // Each append performs three WAL checks in its single request.
      verify_active_archive_checks(source,counts,requests+(reservation ? 2u : 4u));
      const auto durable=snapshot();
      assert(durable[4].size()==frame_bytes*(reservation ? 1u : 2u));
      const bool anchor_only=g_plan_fault==PlanFault::External;
      const auto release=[&] {
        if (locked && anchor_only) ems::reset_gro2_read_metrics_v1();
        plan_pause.store(PlanPause::Off,std::memory_order_release);
        pause_publication.store(false,std::memory_order_release);
        fence.reset();
        const auto result=take();
        assert(result && result->kind==PartitionStorageRequestKindV1::RouteClaim &&
               result->request_id==plan && !data.claims.pending() && !gateway.try_poll());
        assert(result->status==(anchor_only ? Done::RouteUnavailable : Done::RouteIoError));
        assert(data.storage.faulted()!=anchor_only);
        if (locked && anchor_only) {
          // The closing Plan still ran under the fence before the owner's
          // separate Healthy request, even with a failed anchor check.
          const auto after=ems::gro2_read_metrics_v1();
          assert(after.process_requests==2 && after.active_ready_reads==1);
          verify_active_archive_checks(source,after,2);
        }
      };
      const auto damage_route=[&] {
        with_in_place_change(files[4],durable[4].size()-1,false,release);
      };
      switch (g_plan_fault) {
        case PlanFault::Revocation:
          assert(ems::report_gro2_range_fault_v1(history.retirement,*history.manifest));
          release();
          break;
        case PlanFault::Route:
          damage_route();
          break;
        case PlanFault::External:
          with_in_place_change(config.anchor_path,0,false,release);
          break;
        case PlanFault::ExternalAndRoute:
          with_in_place_change(config.anchor_path,0,false,damage_route);
          break;
      }
      if (locked && anchor_only) {
        assert(data.storage.try_submit_route_claim(plan,*applied.route_permit,0,session)==
               Submit::Accepted);
        const auto replay=take();
        assert(replay && replay->status==Done::RouteAlreadyUnknown && !data.claims.pending());
      }
      assert(data.state.position_lots(1,10,99)==0 && data.state.reserved_lots({1,10,99})==4);
      data.storage.stop();
      gateway.stop();
      assert(!data.claims.pending() && !gateway.try_poll() && snapshot()==durable);
      return durable;
    }
    assert(wait_for<bool>([&]() -> std::optional<bool> {
      if (entered.load(std::memory_order_acquire)) return true;
      return {};
    }));
    const auto metrics=ems::gro2_read_metrics_v1();
    if (g_local_storage_fault) {
      // Unknown is durable in the successor. Simulate an independent
      // provider notifying a fault without rewriting any covered file.
      const auto before=snapshot();
      assert(history.storage_fault && !history.storage_fault->failed());
      if (g_local_owner_crash) {
        // Unknown has reached the successor, but no fault handler or
        // destructor gets a chance to write anything after this point.
        const std::uint8_t marker=73;
        assert(!data.claims.pending() && !data.storage.try_poll() &&
               ::write(crash_pipe[1],&marker,1)==1);
        for (;;) ::pause();
      }
      if (g_external_monitor) {
        int status{};
        if (g_monitor_loss) {
          assert(::kill(provider,SIGKILL)==0 && ::waitpid(provider,&status,0)==provider &&
                 WIFSIGNALED(status) && WTERMSIG(status)==SIGKILL);
        } else {
          char confirm{};
          if (g_monitor_event) {
            pollfd pending{ack[0],POLLIN,0};
            assert(::poll(&pending,1,0)==0);
            if (g_checked_monitor) {
              if (g_revoke_offer) {
                using Pause=execution_projection::detail::AdmissionPause;
                auto& pause=execution_projection::detail::admission_pause;
                pause.store(Pause::Requested);
                pause_publication.store(false,std::memory_order_release);
                assert(wait_for<bool>([&]() -> std::optional<bool> {
                  if (pause.load()==Pause::Entered) return true;
                  return {};
                }));
              }
              assert(::write(control[1],"V",1)==1);
            } else if (g_monitor_seal) {
              const int fd=::open(files[4].c_str(),O_RDWR|O_NOFOLLOW|O_CLOEXEC);
              std::uint8_t byte{};
              assert(fd>=0 && ::pread(fd,&byte,1,0)==1 && ::pwrite(fd,&byte,1,0)==1 &&
                     ::fsync(fd)==0 && ::close(fd)==0);
            } else {
              // The file is read-only throughout. Restore all permissions
              // before releasing the paused gateway. The child alone watches it.
              struct stat info{};
              assert(::lstat(source.source_path.c_str(),&info)==0 && (info.st_mode&0777)==0400);
              assert(::chmod(source.source_path.c_str(),0000)==0 &&
                     ::chmod(source.source_path.c_str(),0400)==0);
            }
          } else assert(::write(control[1],"V",1)==1);
          assert(::read(ack[0],&confirm,1)==1 && confirm=='A');
          if (g_queued_event!=QueuedEvent::None) {
            assert(::waitpid(provider,&status,WNOHANG)==0 && !history.storage_fault->failed());
            if (g_queued_event==QueuedEvent::Seal) {
              const int fd=::open(files[4].c_str(),O_RDWR|O_NOFOLLOW|O_CLOEXEC);
              std::uint8_t byte{};
              assert(fd>=0 && ::pread(fd,&byte,1,0)==1 && ::pwrite(fd,&byte,1,0)==1 &&
                     ::fsync(fd)==0 && ::close(fd)==0);
            } else if (g_queued_event==QueuedEvent::Mirror) {
#if defined(__APPLE__)
              const auto path=history.start_permit->path.parent_path()/"monitor-prefix";
              assert(::chflags(path.c_str(),0)==0 && ::chflags(path.c_str(),UF_IMMUTABLE)==0);
#endif
            } else {
              const auto path=g_queued_event==QueuedEvent::Source ?
                  source.source_path : source.archive.path/"0.gro2";
              struct stat st{};
              assert(::stat(path.c_str(),&st)==0 && (st.st_mode&0777)==0400 &&
                     ::chmod(path.c_str(),0000)==0 && ::chmod(path.c_str(),0400)==0);
            }
            assert(!history.storage_fault->failed() && snapshot()==before);
          }
          if (g_revoke_offer)
            execution_projection::detail::admission_pause.store(
                execution_projection::detail::AdmissionPause::Off);
          if (g_monitor_stall) {
            std::this_thread::sleep_for(std::chrono::milliseconds(650));
            assert(::waitpid(provider,&status,WNOHANG)==0);
          }
        }
        pause_publication.store(false,std::memory_order_release);
        const auto denied=wait_for<bool>([&]() -> std::optional<bool> {
          if (data.claims.pending() || data.storage.try_poll()) return false;
          if (history.storage_fault->failed()) return true;
          return {};
        });
        assert(denied && *denied && !data.claims.pending());
        if (!g_monitor_loss)
          assert(::write(control[1],"Q",1)==1 && ::waitpid(provider,&status,0)==provider &&
                 WIFEXITED(status) && WEXITSTATUS(status)==0);
        assert(::close(control[1])==0 && ::close(ack[0])==0);
#if defined(__APPLE__)
        if (g_monitor_event)
          assert(::chflags((history.start_permit->path.parent_path()/"monitor-prefix").c_str(),0)==0);
#endif
      } else if (g_protected_fault) {
#if defined(__APPLE__)
        // An actual file event, with matching final flags and contents.
        // No manual signal and no damage to the transaction files.
        const auto path=history.start_permit->path.parent_path()/"prefix";
        if (g_sealed_fault) {
          const auto old=ems::gro2_continuation_path_v1(source.source_path,0);
          const int fd=::open(old.c_str(),O_RDWR|O_NOFOLLOW|O_CLOEXEC);
          std::uint8_t byte{};
          assert(fd>=0 && ::pread(fd,&byte,1,0)==1 && ::pwrite(fd,&byte,1,0)==1 &&
                 ::fsync(fd)==0 && ::close(fd)==0);
        } else {
          assert(::chflags(path.c_str(),0)==0 && ::chflags(path.c_str(),UF_IMMUTABLE)==0);
        }
        pause_publication.store(false,std::memory_order_release);
        const auto veto=wait_for<bool>([&]() -> std::optional<bool> {
          if (history.storage_fault->failed()) return true;
          if (data.claims.pending() || data.storage.try_poll()) return false;
          return {};
        });
        assert(::chflags(path.c_str(),0)==0);
        assert(veto && *veto && !data.claims.pending());
#else
        assert(false);
#endif
      } else {
        history.storage_fault->notify();
        history.storage_fault->notify();
      }
      assert(data.storage.faulted() && !data.storage.owner_ready() &&
             data.storage.try_submit_route_claim(plan,*applied.route_permit,0,session)==
                 Submit::NotReady);
      pause_publication.store(false,std::memory_order_release);
      data.storage.stop();
      gateway.stop();
      const auto pending=data.storage.unresolved();
      assert(!data.storage.try_poll() && pending.size()==1 &&
             pending.front().kind==PartitionStorageRequestKindV1::RouteClaim &&
             pending.front().request_id==plan && !data.claims.pending() &&
             !gateway.try_poll() && snapshot()==before);
      return before;
    }
    assert(metrics.process_requests && metrics.manifest_commits==1 &&
           metrics.witness_syncs==(source.quorum.reserved_append ? 5u : 3u) && !data.storage.try_poll() &&
           data.claims.pending()==0 && !gateway.try_poll());
    const auto durable=snapshot();
    if (g_soak_quorum) {
      // Commit the veto while Unknown is durable and publication is paused.
      // The route files and local witness stay intact throughout this test.
      assert(metrics.quorum_transactions>0);
      assert((metrics.tiered_checks>0)==(source.quorum.archive_window_ms!=0));
      assert(ems::report_gro2_range_fault_v1(history.retirement,*history.manifest));
      assert(snapshot()==durable && !data.claims.pending() && !gateway.try_poll());
    } else {
      std::filesystem::rename(witness,displaced);
      assert(std::filesystem::copy_file(displaced,witness) &&
             !std::filesystem::equivalent(displaced,witness) && snapshot()==durable);
    }
    pause_publication.store(false,std::memory_order_release);
    const auto rejected=take();
    assert(rejected && rejected->kind==PartitionStorageRequestKindV1::RouteClaim &&
           rejected->request_id==plan && rejected->status==Done::RouteIoError &&
           data.storage.faulted() && data.claims.pending()==0 && !gateway.try_poll() &&
           data.state.position_lots(1,10,99)==0 && data.state.reserved_lots({1,10,99})==4);
    assert(data.storage.try_submit_route_claim(plan,*applied.route_permit,0,session)==
           Submit::NotReady);
    data.storage.stop();
    gateway.stop(); // Closing admission waits for the reservation to be released.
    assert(!gateway.try_poll() && data.claims.pending()==0 && data.storage.unresolved().empty());
    return durable;
  }();

  config.hooks={};
  if (g_local_storage_fault) {
    ExecutionRecoveryFixture blocked(config,registry,manifest,2);
    assert(blocked.storage.start()==PartitionStorageStartStatusV1::SourceUnavailable &&
           blocked.storage.faulted() && !blocked.claims.pending() && snapshot()==retained);
    // Losing the in-memory veto must not reopen the retired route.
    auto restart=config;
    restart.route->continuation->storage_fault=std::make_shared<RouteStorageFaultV1>();
    ExecutionRecoveryFixture replacement(restart,registry,manifest,2);
    assert(replacement.storage.start()==PartitionStorageStartStatusV1::SourceUnavailable &&
           replacement.storage.faulted() && !replacement.claims.pending() && snapshot()==retained);
    return;
  }
  if (active && g_plan_fault==PlanFault::External) {
    // An isolated external anchor fault denies this claim without revoking storage.
    assert(ems::Gro2ContinuationManifestV1::audit_quorum_v1(*history.manifest,history.retirement));
    assert(snapshot()==retained);
    return;
  }
  {
    ExecutionRecoveryFixture blocked(config,registry,manifest,2);
    assert(blocked.storage.start()==PartitionStorageStartStatusV1::RouteUnavailable);
    assert(!blocked.claims.pending());
  }
  if (g_soak_quorum) {
    assert(!ems::Gro2ContinuationManifestV1::audit_quorum_v1(*history.manifest,history.retirement));
    assert(snapshot()==retained);
    return;
  }
  std::filesystem::rename(displaced,witness);
  {
    ems::Gro2ProcessStoreV1 audit(history.retirement,*history.manifest);
    const auto evidence=audit.capture_unknown(plan);
    assert(audit.healthy() && audit.generation()==1 && evidence &&
           evidence->ready_offset==source.archive.source.byte_cut &&
           evidence->unknown_offset==evidence->ready_offset+frame_bytes &&
           evidence->ready.fields[46]==session);
  }

  ExecutionRecoveryFixture recovered(config,registry,manifest,2);
  gateway_sim::AsyncSimulatedGatewayV1 gateway(
      recovered.claims,1,&pause_pop,nullptr,nullptr,session);
  assert(gateway.start()==gateway_sim::AsyncGatewayStartStatusV1::Ready &&
         gateway.bind_response_owner() &&
         recovered.recovery.recover()==CausalRecoveryStatusV1::Ready);
  const auto permit=recovered.recovery.recovered_route_permit(1);
  assert(permit && recovered.storage.try_submit_route_claim(plan,*permit,0,session)==
         Submit::Accepted);
  const auto replay=wait_for<PartitionStorageCompletionV1>(
      [&] { return recovered.storage.try_poll(); });
  assert(replay && replay->kind==PartitionStorageRequestKindV1::RouteClaim &&
         replay->request_id==plan && replay->status==Done::RouteAlreadyUnknown &&
         recovered.storage.owner_ready() && !recovered.claims.pending() && !gateway.try_poll() &&
         recovered.state.position_lots(1,10,99)==0 && recovered.state.reserved_lots({1,10,99})==4);
  recovered.storage.stop();
  gateway.stop();
  assert(!gateway.try_poll() && recovered.claims.pending()==0 && snapshot()==retained);

  // Replace the witness before the first routed observation. Even an
  // existing Unknown must not yield a normal replay from a stale session.
  for (const bool enqueue:{true,false}) {
    ExecutionRecoveryFixture owner(config,registry,manifest,2);
    gateway_sim::AsyncSimulatedGatewayV1 paused(
        owner.claims,1,&pause_pop,nullptr,nullptr,session);
    assert(paused.start()==gateway_sim::AsyncGatewayStartStatusV1::Ready &&
           paused.bind_response_owner() &&
           owner.recovery.recover()==CausalRecoveryStatusV1::Ready);
    const auto original=owner.recovery.recovered_route_permit(1);
    assert(original);
    std::filesystem::rename(witness,displaced);
    assert(std::filesystem::copy_file(displaced,witness));
    const auto submit=[&] {
      return enqueue ? owner.storage.try_submit_route_ready(plan,*original,0,session) :
                       owner.storage.try_submit_route_claim(plan,*original,0,session);
    };
    assert(submit()==Submit::Accepted);
    const auto failed=wait_for<PartitionStorageCompletionV1>(
        [&] { return owner.storage.try_poll(); });
    assert(failed && failed->status==Done::RouteIoError && owner.storage.faulted() &&
           submit()==Submit::NotReady && owner.state.reserved_lots({1,10,99})==4);
    owner.storage.stop();
    paused.stop();
    assert(!paused.try_poll() && !owner.claims.pending() && snapshot()==retained);
    std::filesystem::rename(displaced,witness);
  }
}

using RouteClock=std::chrono::steady_clock;
struct RouteRequestTiming {
  RouteClock::time_point owner_start,owner_end,published,dequeued;
  RouteClock::time_point sync_start,sync_end,completed,observed;
};
// Single serialized fixture. The storage worker records both endpoints,
// and the observer reads the result only after the completion handoff.
struct WorkerSlice {
  using Number=unsigned long long;
  Number cpu{},bytes{},validation{};
  std::array<Number,6> work{};

  void mark(bool finish) noexcept {
    timespec time{};
    assert(::clock_gettime(CLOCK_THREAD_CPUTIME_ID,&time)==0);
    const auto stamp=static_cast<Number>(time.tv_sec)*1000000000ULL+time.tv_nsec;
    const auto reads=ems::gro2_archive_progress_v1();
    const std::array<Number,6> current{reads.requests,reads.service_ns,reads.observe_ns,
                                       reads.prepare_ns,reads.commit_ns,reads.observations};
    if (finish) {
      for (std::size_t i=0;i<work.size();++i) {
        assert(current[i]>=work[i]);
        work[i]=current[i]-work[i];
      }
      assert(cpu<=stamp && bytes<=reads.archive_bytes_returned &&
             validation<=reads.archive_validation_ns);
      cpu=stamp-cpu;
      bytes=reads.archive_bytes_returned-bytes;
      validation=reads.archive_validation_ns-validation;
    } else {
      work=current;
      cpu=stamp;
      bytes=reads.archive_bytes_returned;
      validation=reads.archive_validation_ns;
    }
  }
};
struct RouteRotationCounter {
  std::vector<std::array<WorkerSlice,4>> trace;
  std::array<std::size_t,4> next{};
  std::atomic<std::size_t> started{},finished{};
  std::vector<RouteRequestTiming> ready,claim;
  // The serialized fixture sends one command and one fill per pair.
  // Owner publication precedes dequeue via the request ring. Completed
  // samples reach the observer via the completion ring in the same order.
  struct Intervals {
    std::vector<RouteRequestTiming> samples;
    std::size_t published{},dequeued{},completed{};
    explicit Intervals(std::size_t n):samples(g_storage_phases ? n : 0) {}
    void record(execution_projection::PartitionRouteTimingStageV1 stage) noexcept {
      using Stage=execution_projection::PartitionRouteTimingStageV1;
      if (stage==Stage::RequestPublishing)
        samples.at(published++).published=RouteClock::now();
      else if (stage==Stage::RequestDequeued)
        samples.at(dequeued++).dequeued=RouteClock::now();
      else if (stage==Stage::CompletionPublishing)
        samples.at(completed++).completed=RouteClock::now();
    }
  } command,fill;
  explicit RouteRotationCounter(std::size_t pairs)
      :trace(g_storage_trace ? pairs : 0),ready(pairs),claim(pairs),command(pairs),fill(pairs) {}
  static void observe(void* context,
      execution_projection::PartitionStorageRequestKindV1 kind,
      std::uint64_t id,
      execution_projection::PartitionRouteTimingStageV1 stage) noexcept {
    auto& self=*static_cast<RouteRotationCounter*>(context);
    using Stage=execution_projection::PartitionRouteTimingStageV1;
    using Kind=execution_projection::PartitionStorageRequestKindV1;
    if (stage==Stage::RotationStarted) {
      self.started.fetch_add(1,std::memory_order_relaxed);
      return;
    } else if (stage==Stage::RotationFinished) {
      self.finished.fetch_add(1,std::memory_order_relaxed);
      return;
    }
    // The non-economic bootstrap precedes the measured command pairs.
    if (kind==Kind::NonEconomicIngress) return;
    if (g_storage_trace && (stage==Stage::RequestDequeued || stage==Stage::CompletionPublishing)) {
      const auto lane=kind==Kind::CausalCommand ? 0U : kind==Kind::RouteReady ? 1U :
          kind==Kind::RouteClaim ? 2U : 3U;
      assert(lane!=3 || kind==Kind::EconomicIngress);
      const bool finish=stage==Stage::CompletionPublishing;
      g_last_storage_kind.store(static_cast<unsigned>(kind));
      g_last_storage_stage.store(static_cast<unsigned>(stage));
      auto& index=self.next[lane];
      self.trace.at(index)[lane].mark(finish);
      if (finish) ++index;
    }
    if (kind==Kind::CausalCommand) return self.command.record(stage);
    if (kind==Kind::EconomicIngress) return self.fill.record(stage);
    if (id<86 || id-86>=self.ready.size() ||
        (kind!=Kind::RouteReady && kind!=Kind::RouteClaim)) return;
    auto& sample=(kind==Kind::RouteReady ? self.ready : self.claim)[id-86];
    const auto now=RouteClock::now();
    switch (stage) {
    case Stage::OwnerSubmitStarted: sample.owner_start=now; break;
    case Stage::OwnerSubmitFinished: sample.owner_end=now; break;
    case Stage::RequestPublishing: sample.published=now; break;
    case Stage::RequestDequeued: sample.dequeued=now; break;
    case Stage::WalSyncStarted: sample.sync_start=now; break;
    case Stage::WalSyncFinished: sample.sync_end=now; break;
    case Stage::CompletionPublishing: sample.completed=now; break;
    case Stage::RotationStarted:
    case Stage::RotationFinished:
    case Stage::RotationSealFinished:
    case Stage::RotationWriterRecovered: break;
    }
  }
};

struct RouteBatchTiming {
  RouteRequestTiming ready{},claim{};
  RouteClock::duration backpressure_submit{};
  static void observe(void* context,execution_projection::PartitionStorageRequestKindV1 kind,
      std::uint64_t id,execution_projection::PartitionRouteTimingStageV1 stage) noexcept {
    using Kind=execution_projection::PartitionStorageRequestKindV1;
    using Stage=execution_projection::PartitionRouteTimingStageV1;
    if (id!=86) return;
    auto& batch=*static_cast<RouteBatchTiming*>(context);
    auto& timing=kind==Kind::RouteReady ? batch.ready : batch.claim;
    const auto now=RouteClock::now();
    switch (stage) {
    case Stage::OwnerSubmitStarted:
    case Stage::OwnerSubmitFinished: break;
    case Stage::RequestPublishing: timing.published=now; break;
    case Stage::RequestDequeued: timing.dequeued=now; break;
    case Stage::WalSyncStarted:
      assert(timing.sync_start==RouteClock::time_point{});
      timing.sync_start=now;
      break;
    case Stage::WalSyncFinished: timing.sync_end=now; break;
    case Stage::CompletionPublishing: timing.completed=now; break;
    case Stage::RotationStarted:
    case Stage::RotationFinished:
    case Stage::RotationSealFinished:
    case Stage::RotationWriterRecovered: assert(false); break;
    }
  }

  void report(std::size_t pairs) const {
    const auto ns=[](RouteClock::duration duration) {
      return static_cast<long long>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(duration).count());
    };
    assert(ready.owner_start<=ready.published && ready.published<=ready.owner_end &&
           ready.owner_end<=claim.owner_start && claim.owner_start<=claim.published &&
           claim.published<=claim.owner_end &&
           claim.owner_end<=ready.dequeued && ready.dequeued<=ready.completed &&
           ready.completed<=claim.dequeued && claim.dequeued<=claim.completed &&
           ready.completed<=ready.observed && claim.completed<=claim.observed &&
           ready.observed<=claim.observed);
    for (const auto* sample:{&ready,&claim})
      assert(sample->dequeued<=sample->sync_start && sample->sync_start<=sample->sync_end &&
             sample->sync_end<=sample->completed);
    std::fprintf(stderr,
        "grc2_route_history_ns seed_pairs=%zu "
        "ready_submit=%lld ready_queue=%lld ready_service=%lld ready_fsync=%lld ready_observe=%lld "
        "claim_submit=%lld claim_queue=%lld claim_service=%lld claim_fsync=%lld claim_observe=%lld "
        "backpressure_submit=%lld batch_ack=%lld\n",pairs,
        ns(ready.owner_end-ready.owner_start),ns(ready.dequeued-ready.published),
        ns(ready.completed-ready.dequeued),ns(ready.sync_end-ready.sync_start),
        ns(ready.observed-ready.completed),
        ns(claim.owner_end-claim.owner_start),ns(claim.dequeued-claim.published),
        ns(claim.completed-claim.dequeued),ns(claim.sync_end-claim.sync_start),
        ns(claim.observed-claim.completed),
        ns(backpressure_submit),ns(claim.observed-ready.owner_start));
  }
};

enum class RetainedRotation { Manual, Ready, Unknown, Interrupted, Staged, CrashBeforeGateway };

void worker_economic_route_flow(WorkerFlow scenario=WorkerFlow::Manual,
                                std::string_view transport={},
                                CandidateMode candidate_mode=CandidateMode::Historical,
                                bool verify_settlement=false,
                                std::optional<RolloutArtifacts> rollout_artifacts={},
                                std::optional<CommonArtifacts> common_artifacts={},
                                std::optional<std::size_t> history_pairs={},
                                bool retained_continuation=false,
                                bool revoke_frozen_correction=false,
                                RetainedRotation rotation=RetainedRotation::Manual,
                                std::size_t archive_segment_frames=4,
                                bool measure_retained_route=false) {
  const bool live=candidate_mode!=CandidateMode::Historical;
  const bool grouped_recovery=candidate_mode==CandidateMode::PromotedGroupedRecovery;
  const bool restart_between_corrections=
      candidate_mode==CandidateMode::PromotedSuccessiveCorrectionRecovery;
  const bool successive=restart_between_corrections ||
      candidate_mode==CandidateMode::PromotedSuccessiveCorrections;
  const bool replace_correction=candidate_mode==CandidateMode::PromotedActiveReplace;
  const bool correction_capacity=candidate_mode==CandidateMode::PromotedCorrectionCapacity;
  const bool correction_route_revoked=
      candidate_mode==CandidateMode::PromotedCorrectionRouteRevoked;
  const bool correction_anchor_revoked=
      candidate_mode==CandidateMode::PromotedCorrectionAnchorRevoked;
  const bool correction_witness_revoked=
      candidate_mode==CandidateMode::PromotedCorrectionWitnessRevoked;
  const bool correction_revoked=correction_route_revoked || correction_anchor_revoked ||
      correction_witness_revoked || candidate_mode==CandidateMode::PromotedCorrectionRevoked;
  const bool active_correction=candidate_mode==CandidateMode::PromotedActiveCorrection ||
      successive || replace_correction || correction_capacity || correction_revoked;
  const bool promoted_mode=candidate_mode==CandidateMode::PromotedReady ||
      grouped_recovery || active_correction ||
      candidate_mode==CandidateMode::PromotedIngressTamper ||
      candidate_mode==CandidateMode::PromotedWrongSession ||
      candidate_mode==CandidateMode::PromotedOverLimit;
  const bool common_mode=candidate_mode==CandidateMode::CommonReady;
  const bool fenced_mode=candidate_mode==CandidateMode::CommonFenced;
  char name[]="/tmp/gtrader-grc2-worker-fill-XXXXXX";
  assert(::mkdtemp(name));
  const std::filesystem::path dir(name);
  const auto memory_results=g_compare_memory ?
      run_memory_stream(dir/"memory-reports.gtw") : std::vector<MemoryResult>{};
  const auto ingress_path=dir/"fills.gtw";
  const auto grc1_path=dir/"old.grc1";
  const auto grc2_path=dir/"new.grc2";
  const auto anchor_path=dir/"anchor.gra2";
  const auto registry_path=dir/"sources.gts";
  const auto manifest_path=dir/"sources.gtm";
  const auto second_registry_path=dir/"sources-second.gts";
  const auto second_manifest_path=dir/"sources-second.gtm";
  const execution::IngressStreamV1 stream{1,90,7,42};
  const execution::IngressStreamV1 second_execution_stream{1,90,10,42};
  execution::IngressFileIdentityV1 source_file{};
  execution::IngressFileIdentityV1 second_execution_source_file{};
  std::unique_ptr<execution_flow::DurableIngressSourceRegistry> second_registry;
  std::optional<execution_flow::DurableSourceManifestV1> second_manifest;
  const bool resume_fill=scenario==WorkerFlow::OwnerGroupDualRecoveredFill;
  const bool dual_execution_fault_recovery=resume_fill ||
      scenario==WorkerFlow::OwnerGroupDualExecutionFaultRecovery;
  const bool dual_execution=dual_execution_fault_recovery ||
      scenario==WorkerFlow::OwnerGroupDualExecution;
  {
    execution::ExecutionIngressJournal ingress(ingress_path,stream);
    execution_flow::DurableIngressSourceRegistry registry(registry_path);
    assert(ingress.healthy());
    source_file=*ingress.file_identity();
    assert(registry.register_source(ingress));
    if (dual_execution) {
      execution::ExecutionIngressJournal second_ingress(
          dir/"fills-second.gtw",second_execution_stream);
      execution_flow::DurableIngressSourceRegistry isolated_registry(
          second_registry_path);
      assert(second_ingress.healthy());
      second_execution_source_file=*second_ingress.file_identity();
      assert(isolated_registry.register_source(second_ingress));
      assert(execution_flow::DurableSourceManifestV1::publish(
          second_manifest_path,1,isolated_registry,{second_execution_stream}));
    }
    assert(execution_flow::DurableSourceManifestV1::publish(
        manifest_path,1,registry,{stream}));
  }
  execution_flow::DurableIngressSourceRegistry registry(
      registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
  const auto manifest=execution_flow::DurableSourceManifestV1::recover(
      manifest_path);
  assert(manifest && manifest->matches(registry));
  if (dual_execution) {
    second_registry=std::make_unique<execution_flow::DurableIngressSourceRegistry>(
        second_registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    second_manifest=execution_flow::DurableSourceManifestV1::recover(second_manifest_path);
    assert(second_manifest && second_registry->healthy() &&
           second_manifest->matches(*second_registry));
  }
  const auto registry_cut=registry.capture_cut();
  assert(registry_cut);
  const auto manifest_file=manifest->file_identity();
  const trading_sim::Grc2SourceAuthorityV1 authority{
      manifest->generation(),manifest_file.first,manifest_file.second,
      manifest->checksum(),registry_cut->device,registry_cut->inode,
      registry_cut->byte_size,registry_cut->prefix_crc32,
      trading_sim::grc2_path_hash_v1(manifest_path),
      trading_sim::grc2_path_hash_v1(registry_path)};
  std::optional<trading_sim::Grc2SourceAuthorityV1> second_authority;
  if (dual_execution) {
    const auto cut=second_registry->capture_cut();
    const auto file=second_manifest->file_identity();
    assert(cut);
    second_authority.emplace(trading_sim::Grc2SourceAuthorityV1{
        second_manifest->generation(),file.first,file.second,
        second_manifest->checksum(),cut->device,cut->inode,cut->byte_size,
        cut->prefix_crc32,trading_sim::grc2_path_hash_v1(second_manifest_path),
        trading_sim::grc2_path_hash_v1(second_registry_path)});
  }

  const strategy_sim::QuoteSourceV1 quote_source{1,20,3,7};
  const contracts::MarketReferenceV1 market{
      {1,1,"USD",2},{2,1,"America/New_York"},
      {1,10,300,1},{7,99,1,1,2,{1,2},{1,0},{100,0}}};
  auto reference=std::make_unique<
      market_reference::DurableMarketReferenceV1>(dir/"reference.grf");
  assert(reference->publish(1,market)==
         market_reference::ReferencePublishStatusV1::Published);
  const auto reference_cut=reference->current();
  assert(reference_cut);
  const strategy_sim::StrategyIntentConfigV1 decision_config{
      quote_source,10,300,7,99,contracts::Side::Buy,
      (common_mode || fenced_mode) ? 105 : 100,4,
      (common_mode || fenced_mode) ? 1000ULL : 99ULL,
      scenario==WorkerFlow::OwnerBatched ?
          static_cast<std::uint64_t>(g_persistent_worker_pairs+1) : 10ULL,10};
  auto second_decision_config=decision_config;
  second_decision_config.source.partition=10;
  auto writer_config=decision_config;
  if (candidate_mode==CandidateMode::WrongEpoch) ++writer_config.source.epoch;
  const strategy_sim::RolloutScopeV1 rollout_scope{1,20,3,7,7,99};
  const strategy_sim::RolloutCohortV1 rollout_cohort{1,3,1};
  strategy_sim::ArtifactSha256V1 rollout_digest{};
  std::optional<strategy_sim::RolloutConfirmationCutV1> initial_approval;
  const auto canary_approval_path=dir/"approved-canary.gra";
  auto active_approval_path=canary_approval_path;
  if (rollout_artifacts) {
    const int plugin_fd=::open(rollout_artifacts->plugin.c_str(),O_RDONLY|O_CLOEXEC);
    assert(plugin_fd>=0 &&
           strategy_sim::detail::quote_signal_sha256_fd_v1(plugin_fd,rollout_digest));
    assert(::close(plugin_fd)==0);
    strategy_sim::DurableRolloutPolicyV1 ledger(dir/"rollout.gpr",rollout_scope,
        strategy_sim::RolloutLedgerOpenModeV1::CreateNew);
    (void)approve_rollout_stage(ledger,dir/"approved-shadow.gra",
        {1,1,strategy_sim::RolloutStageV1::Shadow,rollout_cohort,rollout_digest});
    initial_approval=approve_rollout_stage(ledger,canary_approval_path,
        {2,2,strategy_sim::RolloutStageV1::OfflineCanaryVetoOnly,
         rollout_cohort,rollout_digest});
    if (promoted_mode) {
      active_approval_path=dir/"approved-promoted.gra";
      initial_approval=approve_rollout_stage(ledger,active_approval_path,
          {3,3,strategy_sim::RolloutStageV1::OfflinePromoted,
           rollout_cohort,rollout_digest});
    }
  }
  strategy_sim::StrategyQuoteEventLoopV1 strategy(
      dir/"decision.gqd",writer_config,dir/"reference.grf",
      strategy_sim::DecisionJournalOpenModeV1::CreateNew,reference_cut,2);
  if (live) assert(strategy.enable_fresh_candidates(
      scenario==WorkerFlow::OwnerBatched ? 8U*1024U*1024U : 4096U));
  if (rollout_artifacts)
    assert(strategy.configure_rollout(
        {active_approval_path,rollout_artifacts->plugin,rollout_artifacts->helper,
         promoted_mode ?
             dir/"plugin.gqp" : std::filesystem::path{}}));
  if (common_artifacts && !fenced_mode)
    assert(strategy.configure_common_plugin({
        common_artifacts->approval_paths,common_artifacts->module,
        common_artifacts->helper,dir/"common.gqp2",{}}));
  assert(strategy.start()==strategy_sim::StrategyQuoteStartStatusV1::Ready);
  assert(strategy.bind_owner() && strategy.bind_producer());
  const std::array quote_subscriptions{runtime::MessageBusSubscriptionV2{
      quote_source.tenant,strategy_sim::kQuoteMessageKindV1,1,
      quote_source.partition,quote_source.feed}};
  runtime::InProcessMessageBusV1 quote_bus(quote_subscriptions);
  using Queue=runtime::QueueStatusV1;
  assert(quote_bus.bind_producer()==Queue::Ok &&
         quote_bus.bind_consumer(0)==Queue::Ok);
  const auto record_candidate=[&](strategy_sim::StrategyQuoteEventLoopV1& worker,
                                  const strategy_sim::NormalizedTopOfBookV1& top,
                                  std::uint64_t observed_at) {
    if (g_compare_memory) {
      assert(top.sequence && top.sequence<=memory_results.size());
      const auto& observed=memory_results[top.sequence-1];
      assert(observed.quote==top && observed.evaluation_time_ns==observed_at);
    }
    std::array<std::uint8_t,strategy_sim::kQuoteMessagePayloadSizeV1> payload{};
    const auto message=strategy_sim::encode_quote_message_v1(
        200+top.sequence,top,observed_at,payload);
    assert(message && quote_bus.try_publish(*message)==
           runtime::MessageBusPublishStatusV1::Published);
    const auto delivery=quote_bus.front(0);
    assert(delivery.status==Queue::Ok &&
           worker.try_submit_message(delivery.message)==
               runtime::PartitionSubmitStatusV1::Accepted &&
           quote_bus.discard_front(0)==Queue::Ok);
    const auto decision=wait_for<strategy_sim::StrategyQuoteCompletionV1>([&] {
      assert(worker.tick().status!=runtime::EventLoopTickStatusV1::Faulted);
      return worker.try_take();
    });
    const bool promoted=promoted_mode && top.sequence==3;
    const bool common=common_mode && top.sequence==3;
    if (!decision || decision->durability!=
            strategy_sim::StrategyQuoteDurabilityV1::Recorded ||
        !decision->decision.intent ||
        decision->fresh_candidate.has_value()!=(live && !promoted && !common) ||
        decision->promoted_candidate.has_value()!=promoted ||
        decision->common_candidate.has_value()!=common)
      std::fprintf(stderr,"persistent candidate rejected sequence=%llu live=%d "
          "durability=%d intent=%d fresh=%d promoted=%d common=%d\n",
          static_cast<unsigned long long>(top.sequence),live,
          decision ? static_cast<int>(decision->durability) : -1,
          decision && decision->decision.intent.has_value(),
          decision && decision->fresh_candidate.has_value(),
          decision && decision->promoted_candidate.has_value(),
          decision && decision->common_candidate.has_value());
    assert(decision &&
           decision->durability==strategy_sim::StrategyQuoteDurabilityV1::Recorded &&
           decision->decision.intent &&
           decision->fresh_candidate.has_value()==(live && !promoted && !common) &&
           decision->promoted_candidate.has_value()==promoted &&
           decision->common_candidate.has_value()==common);
    return *decision;
  };
  const strategy_sim::NormalizedTopOfBookV1 quote{
      writer_config.source,1,7,99,100,101,{2,1,20241128},98,99,2,4};
  {
    std::array<std::uint8_t,strategy_sim::kQuoteMessagePayloadSizeV1> payload{};
    const auto valid=strategy_sim::encode_quote_message_v1(199,quote,105,payload);
    assert(valid);
    auto wrong_source=*valid;
    ++wrong_source.envelope.partition_key;
    assert(quote_bus.try_publish(wrong_source)==
           runtime::MessageBusPublishStatusV1::NoSubscriber);
    assert(quote_bus.front(0).status==Queue::Empty);
  }
  auto candidate=record_candidate(strategy,quote,105);
  std::optional<strategy_sim::StrategyQuoteCompletionV1> second_candidate,next_candidate;
  if (dual_execution) {
    strategy_sim::StrategyQuoteEventLoopV1 second_strategy(
        dir/"decision-second.gqd",second_decision_config,dir/"reference.grf",
        strategy_sim::DecisionJournalOpenModeV1::CreateNew,reference_cut,2);
    assert(second_strategy.start()==strategy_sim::StrategyQuoteStartStatusV1::Ready &&
           second_strategy.bind_owner() && second_strategy.bind_producer());
    auto second_quote=quote;
    second_quote.source=second_decision_config.source;
    assert(second_strategy.try_submit(second_quote,105)==
           runtime::PartitionSubmitStatusV1::Accepted);
    second_candidate=wait_for<strategy_sim::StrategyQuoteCompletionV1>([&] {
      assert(second_strategy.tick().status!=runtime::EventLoopTickStatusV1::Faulted);
      return second_strategy.try_take();
    });
    assert(second_candidate && second_candidate->decision.intent);
    if (resume_fill) {
      ++second_quote.sequence;
      ++second_quote.exchange_time_ns;
      ++second_quote.receive_time_ns;
      assert(second_strategy.try_submit(second_quote,106)==
             runtime::PartitionSubmitStatusV1::Accepted);
      next_candidate=wait_for<strategy_sim::StrategyQuoteCompletionV1>([&] {
        assert(second_strategy.tick().status!=runtime::EventLoopTickStatusV1::Faulted);
        return second_strategy.try_take();
      });
      assert(next_candidate && next_candidate->decision.intent &&
             next_candidate->durability==strategy_sim::StrategyQuoteDurabilityV1::Recorded);
    }
    assert(!second_strategy.stop());
  }
  auto second_quote=quote;
  second_quote.sequence=2;
  second_quote.exchange_time_ns=101;
  second_quote.receive_time_ns=102;
  const auto candidate_c=record_candidate(strategy,second_quote,106);
  std::vector<strategy_sim::StrategyQuoteCompletionV1> additional_candidates;
  if (scenario==WorkerFlow::OwnerBatched) {
    for (std::size_t sequence=3;sequence<=g_persistent_worker_pairs;++sequence) {
      auto next_quote=quote;
      next_quote.sequence=sequence;
      next_quote.exchange_time_ns=99+sequence;
      next_quote.receive_time_ns=100+sequence;
      additional_candidates.push_back(record_candidate(
          strategy,next_quote,104+sequence));
    }
  }
  if (initial_approval)
    assert(candidate_c.rollout_status==strategy_sim::StrategyQuoteRolloutStatusV1::CanaryAllowed &&
           candidate_c.fresh_candidate->receipt.matches_rollout(&*initial_approval));
  auto third_quote=second_quote;
  third_quote.sequence=3;
  ++third_quote.exchange_time_ns;
  ++third_quote.receive_time_ns;
  std::optional<strategy_sim::StrategyQuoteCompletionV1> candidate_after_restart;
  std::optional<market_reference::TrustedMarketReferenceCutV1> external_reference;
  std::unique_ptr<strategy_sim::DurableQuoteDecisionV1> external_writer;
  std::optional<strategy_sim::RecoveredQuoteHistoryProofV1> external_history;
  if (fenced_mode) {
    external_reference=market_reference::DurableMarketReferenceV1::
        recover_trusted(common_artifacts->reference_path);
    assert(external_reference);
    external_writer=std::make_unique<strategy_sim::DurableQuoteDecisionV1>(
        common_artifacts->qd_path,decision_config,
        common_artifacts->reference_path,
        strategy_sim::DecisionJournalOpenModeV1::RecoverExisting,
        external_reference);
    assert(external_writer->healthy());
    external_history=external_writer->recovered_history_proof(8192);
    const auto raw=external_history ?
        strategy_sim::DurableQuoteDecisionV1::read_recovered_history_prefix(
            common_artifacts->qd_path,decision_config,
            external_reference->evidence(),*external_history) :
        std::optional<strategy_sim::RecoveredQuoteHistoryViewV1>{};
    const auto historical=raw ?
        strategy_sim::read_fenced_common_plugin_route_evidence_v1(
            *raw,common_artifacts->gqp_path,common_artifacts->fence_path,
            decision_config,common_artifacts->approval_paths,
            common_artifacts->module,common_artifacts->helper,3) :
        std::optional<strategy_sim::CommonPluginRouteEvidenceV1>{};
    assert(historical && historical->decision.intent.intent_id==1003);
    candidate.decision.intent=historical->decision.intent;
    candidate.quote_sequence=3;
  }
  const bool hosted_backpressure=scenario==WorkerFlow::OwnerHostedBackpressure;
  const bool reconcile_hosted_report=scenario==WorkerFlow::OwnerHostedExecutionFault;
  const bool execution_fault=reconcile_hosted_report ||
      scenario==WorkerFlow::OwnerHostedExecutionFaultWithoutReport;
  if (scenario==WorkerFlow::OwnerRecovery || scenario==WorkerFlow::OwnerHosted ||
      hosted_backpressure || execution_fault ||
      scenario==WorkerFlow::OwnerGroupExecutionRecovery) {
    candidate_after_restart=record_candidate(strategy,third_quote,107);
  }
  if (promoted_mode || common_mode)
    candidate=record_candidate(strategy,third_quote,107);

  const auto batched_pairs=scenario==WorkerFlow::OwnerBatched ?
      g_persistent_worker_pairs : 2U;
  trading_sim::PreallocatedRiskOmsV1 state(1,
      scenario==WorkerFlow::OwnerBatched ? batched_pairs : 2,
      scenario==WorkerFlow::OwnerBatched ? batched_pairs+1 : 3,
      scenario==WorkerFlow::OwnerBatched ? batched_pairs+1 : 3,
      scenario==WorkerFlow::OwnerBatched ? 2*batched_pairs+1 : 5,1,
      candidate_mode==CandidateMode::LiveFullExecutionCapacity ? 1 : batched_pairs,1);
  preload_economic_route_state(state,
      scenario==WorkerFlow::OwnerBatched ? 4*batched_pairs : 4,
      scenario==WorkerFlow::OwnerBatched ? batched_pairs : 2);
  const auto fingerprint=state.preload_fingerprint(7,11);
  assert(fingerprint);
  trading_sim::AsyncRiskOmsJournalWorkerV1 grc1(
      grc1_path,{7,11,*fingerprint},2,2,4);
  assert(grc1.start()==trading_sim::Grc1WorkerStartStatusV1::Ready);
  assert(grc1.bind_owner());
  trading_sim::CommitGateV1 old_gate(
      state,trading_sim::make_grc1_worker_port(grc1),7,11);
  assert(old_gate.initialize()==trading_sim::CommitGateInitStatusV1::Ready);
  const auto predecessor=old_gate.freeze_for_causal();
  assert(predecessor && predecessor->sequence==0);
  grc1.stop();
  std::optional<trading_sim::Grc2JournalBindingV1> second_binding;
  if (dual_execution) {
    trading_sim::PreallocatedRiskOmsV1 second_state(1,2,3,3,5,1,2,1);
    preload_economic_route_state(second_state,resume_fill ? 8 : 4);
    const auto second_fingerprint=second_state.preload_fingerprint(10,11);
    assert(second_fingerprint);
    trading_sim::AsyncRiskOmsJournalWorkerV1 second_grc1(
        dir/"old-second.grc1",{10,11,*second_fingerprint},2,2,4);
    assert(second_grc1.start()==trading_sim::Grc1WorkerStartStatusV1::Ready &&
           second_grc1.bind_owner());
    trading_sim::CommitGateV1 second_old_gate(second_state,
        trading_sim::make_grc1_worker_port(second_grc1),10,11);
    assert(second_old_gate.initialize()==trading_sim::CommitGateInitStatusV1::Ready);
    const auto second_predecessor=second_old_gate.freeze_for_causal();
    assert(second_predecessor && second_predecessor->sequence==0);
    second_grc1.stop();
    second_binding.emplace(trading_sim::Grc2JournalBindingV1{
        {10,11,*second_fingerprint},*second_predecessor,
        {second_execution_stream,second_execution_source_file,0,0,0},
        *second_authority});
  }
  if (!live) assert(!strategy.stop());
  reference.reset();

  const trading_sim::Grc2JournalBindingV1 binding{
      {7,11,*fingerprint},*predecessor,{stream,source_file,0,0,0},
      authority};
  const bool early_producer=scenario==WorkerFlow::OwnerHostedEarlyProducer;
  const bool owner_group_durable_backpressure=
      scenario==WorkerFlow::OwnerGroupDurableRouteBackpressure;
  const bool owner_group_load_paused=
      scenario==WorkerFlow::OwnerGroupLoadPaused || owner_group_durable_backpressure;
  const bool owner_group_load=owner_group_load_paused || scenario==WorkerFlow::OwnerGroupLoad;
  const bool owner_group_crash=scenario==WorkerFlow::OwnerGroupProcessCrash;
  const bool rotation_crash=scenario==WorkerFlow::OwnerGroupRotationCrash;
  const bool owner_group_crash_load=rotation_crash ||
      scenario==WorkerFlow::OwnerGroupProcessCrashLoad;
  const bool hosted=scenario==WorkerFlow::OwnerHosted || early_producer ||
                    hosted_backpressure || execution_fault;
  const bool owner_group_restart=scenario==WorkerFlow::OwnerGroupRestart;
  const bool owner_group_execution_recovery=scenario==WorkerFlow::OwnerGroupExecutionRecovery;
  const bool owner_group=owner_group_load || owner_group_crash || owner_group_crash_load ||
      owner_group_restart ||
      owner_group_execution_recovery || dual_execution || scenario==WorkerFlow::OwnerGroup;
  HostGroupCrashCut* active_crash_context{};
  ems::GatewayClaimQueueV1 claims(1);
  std::optional<gateway_sim::AsyncGatewayResponseV1> delayed_handoff;
  const bool time_gateway=scenario==WorkerFlow::Manual && !live &&
      std::getenv("GTRADER_GRC2_LATENCY_REPORT");
  const bool defer_gateway=owner_group_durable_backpressure || reconcile_hosted_report || time_gateway;
  std::atomic<bool> pause_gateway_consumer{defer_gateway};
  std::atomic<std::size_t> durable_group_handoffs{};
  const gateway_sim::AsyncGatewayTraceHookV1 count_handoffs{
      nullptr,[](void* context,bool consumed) noexcept {
        if (consumed)
          static_cast<std::atomic<std::size_t>*>(context)->fetch_add(1,std::memory_order_relaxed);
      },&durable_group_handoffs};
  gateway_sim::AsyncSimulatedGatewayV1 gateway(
      claims,1,defer_gateway ? &pause_gateway_consumer : nullptr,
      nullptr,nullptr,31,owner_group_durable_backpressure ? count_handoffs :
                                                           gateway_sim::AsyncGatewayTraceHookV1{});
  const bool fault_before_ingress=scenario==WorkerFlow::OwnerQuorumFaultBeforeIngressCompletion;
  const bool process_fault=scenario==WorkerFlow::OwnerProcessFaultBeforeGateway ||
                           fault_before_ingress;
  if (!hosted && !owner_group && scenario!=WorkerFlow::OwnerBatched && !process_fault) {
    assert(gateway.start()==gateway_sim::AsyncGatewayStartStatusV1::Ready);
    assert(gateway.bind_response_owner());
  }
  std::atomic<bool> pause_worker{},pause_observed{};
  std::atomic<bool> pause_publication{},publication_observed{};
  std::atomic<bool> pause_ingress_handoff{},ingress_handoff_entered{};
  execution_projection::PartitionStorageConfigV1 config{
      ingress_path,grc1_path,grc2_path,anchor_path,binding,2,1,
      scenario==WorkerFlow::OwnerBatched ? g_persistent_worker_pairs+1 :
                                            std::size_t{4},
      execution_projection::PartitionStorageOpenModeV1::CreateNew};
  config.hooks.pause_before_pop=&pause_worker;
  config.hooks.pause_observed=&pause_observed;
  config.hooks.pause_after_ingress_resolution=&pause_ingress_handoff;
  config.hooks.ingress_resolution_entered=&ingress_handoff_entered;
  config.route=execution_projection::PartitionRouteWiringV1{
      dir/"routes.gro2",dir/"decision.gqd",decision_config,
      dir/"reference.grf",*reference_cut,&claims};
  config.route->approved_rollout=initial_approval;
  if (owner_group_crash_load) {
    ems::GatewayClaimQueueV1 bootstrap_claims(1);
    auto bootstrap_config=config;
    bootstrap_config.route->gateway_queue=&bootstrap_claims;
    execution_projection::AsyncPartitionStorageOwnerV1 bootstrap(
        bootstrap_config,registry,*manifest);
    assert(bootstrap.start()==
           execution_projection::PartitionStorageStartStatusV1::Ready);
    bootstrap.stop();
    config.mode=execution_projection::PartitionStorageOpenModeV1::RecoverExisting;
    if (rotation_crash) {
      using namespace execution_projection;
      g_soak_history_pairs=4096;
      g_soak_archive_frames=128;
      config.route->continuation=create_soak_route_history(config.route->gro2_path,1);
      config.hooks.route_timing_context=&active_crash_context;
      config.hooks.route_timing=[](void* context,PartitionStorageRequestKindV1 kind,
          std::uint64_t id,PartitionRouteTimingStageV1 stage) noexcept {
        if (stage!=PartitionRouteTimingStageV1::RotationSealFinished) return;
        auto* crash=*static_cast<HostGroupCrashCut**>(context);
        assert(crash && kind==PartitionStorageRequestKindV1::RouteClaim && id==86);
        crash->seal_entered.store(true,std::memory_order_release);
        for (;;) ::pause();
      };
    } else {
      config.hooks.route_write_context=&active_crash_context;
      config.hooks.route_write=crash_route_wal_write;
      seed_terminal_routes(config.route->gro2_path,
          HostGroupCrashCut::kLoadRouteHistoryPairs,std::ios::app);
    }
  }
  std::unique_ptr<ems::GatewayClaimQueueV1> second_claims;
  std::optional<execution_projection::PartitionStorageConfigV1> second_config;
  std::atomic<bool> second_pause_requested{};
  std::atomic<bool> second_pause_observed{};
  std::atomic<std::size_t> second_handoffs{};
  if (dual_execution) {
    assert(second_binding);
    second_claims=std::make_unique<ems::GatewayClaimQueueV1>(1);
    const auto second_decision_path=dir/"decision-second.gqd";
    strategy_sim::DurableQuoteDecisionV1 second_decision_probe(
        second_decision_path,second_decision_config,dir/"reference.grf",
        strategy_sim::DecisionJournalOpenModeV1::RecoverExisting,reference_cut);
    if (!second_decision_probe.healthy())
      std::fprintf(stderr,"secondary GQD recovery status=%u\n",
          static_cast<unsigned>(second_decision_probe.status()));
    assert(second_decision_probe.healthy());
    second_config.emplace(dir/"fills-second.gtw",dir/"old-second.grc1",
        dir/"new-second.grc2",dir/"anchor-second.gra2",*second_binding,2,1,4,
        execution_projection::PartitionStorageOpenModeV1::CreateNew);
    second_config->hooks.pause_before_gateway_publish=&second_pause_requested;
    second_config->hooks.gateway_publication_entered=&second_pause_observed;
    second_config->route=execution_projection::PartitionRouteWiringV1{
        dir/"routes-second.gro2",second_decision_path,second_decision_config,
        dir/"reference.grf",*reference_cut,second_claims.get()};
    second_config->route->approved_rollout=initial_approval;
  }
  if (owner_group_durable_backpressure) {
    ems::GatewayClaimQueueV1 bootstrap_claims(1);
    auto bootstrap_config=config;
    bootstrap_config.route->gateway_queue=&bootstrap_claims;
    execution_projection::AsyncPartitionStorageOwnerV1 bootstrap(
        bootstrap_config,registry,*manifest);
    assert(bootstrap.start()==execution_projection::PartitionStorageStartStatusV1::Ready);
    bootstrap.stop();
    config.mode=execution_projection::PartitionStorageOpenModeV1::RecoverExisting;
    config.route->continuation=create_soak_route_history(config.route->gro2_path,1);
    config.hooks.pause_before_gateway_publish=&pause_publication;
    config.hooks.gateway_publication_entered=&publication_observed;
  }
  RouteBatchTiming timings;
  if (history_pairs && !retained_continuation) {
    if (*history_pairs) seed_terminal_routes(config.route->gro2_path,*history_pairs);
    config.hooks.route_timing_context=&timings;
    config.hooks.route_timing=RouteBatchTiming::observe;
  }
  if (promoted_mode) {
    std::array<std::uint8_t,276> qd_header{};
    const int qd_fd=::open(config.route->decision_path.c_str(),O_RDONLY|O_CLOEXEC);
    struct stat qd_info{};
    assert(qd_fd>=0 && ::fstat(qd_fd,&qd_info)==0 &&
           ::pread(qd_fd,qd_header.data(),qd_header.size(),0)==
               static_cast<ssize_t>(qd_header.size()) && ::close(qd_fd)==0);
    config.route->promotion_path=dir/"plugin.gqp";
    config.route->promotion_binding=strategy_sim::PluginDecisionBindingV1{
        rollout_scope,config.route->decision_path,
        static_cast<std::uint64_t>(qd_info.st_dev),
        static_cast<std::uint64_t>(qd_info.st_ino),qd_header,
        active_approval_path,*initial_approval,rollout_digest};
  }
  if (common_mode) {
    config.route->common_path=dir/"common.gqp2";
    config.route->common_module_path=common_artifacts->module;
    config.route->common_helper_path=common_artifacts->helper;
    config.route->common_approval_paths.swap(common_artifacts->approval_paths);
    const int fd=::open(config.route->common_path.c_str(),
        O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
    std::array<std::uint8_t,8> beginning{};
    assert(fd>=0 && ::pread(fd,beginning.data(),beginning.size(),0)==
        static_cast<ssize_t>(beginning.size()));
    const auto length=(static_cast<std::uint32_t>(beginning[4])<<24U)|
        (static_cast<std::uint32_t>(beginning[5])<<16U)|
        (static_cast<std::uint32_t>(beginning[6])<<8U)|beginning[7];
    assert(length>=20 && length<=8192);
    std::vector<std::uint8_t> header_bytes(length);
    assert(::pread(fd,header_bytes.data(),length,0)==
        static_cast<ssize_t>(length) && ::close(fd)==0);
    config.route->common_binding=
        strategy_sim::decode_common_plugin_header_v1(header_bytes);
    assert(config.route->common_binding);
  }
  if (fenced_mode) {
    config.route->decision_path=common_artifacts->qd_path;
    config.route->reference_path=common_artifacts->reference_path;
    config.route->reference_cut=*external_reference;
    config.route->recovered_history=*external_history;
    config.route->common_path=common_artifacts->gqp_path;
    config.route->common_module_path=common_artifacts->module;
    config.route->common_helper_path=common_artifacts->helper;
    config.route->common_fence_path=common_artifacts->fence_path;
    config.route->common_approval_paths.swap(common_artifacts->approval_paths);
  }
  const bool replace_at_activation=scenario==WorkerFlow::OwnerLiveRecoveryReplaced;
  const bool resume_live=scenario==WorkerFlow::OwnerLiveRecovery || replace_at_activation;
  if (live)
    config.route->live_candidate_bytes=(promoted_mode || common_mode || fenced_mode) ?
        8192 : resume_live ? 4096 :
        scenario==WorkerFlow::OwnerBatched ? 8U*1024U*1024U :
        candidate_c.fresh_candidate->receipt.prefix_size();
  if (scenario==WorkerFlow::OwnerBatched || process_fault) {
    ems::GatewayClaimQueueV1 bootstrap_claims(2);
    auto bootstrap_config=config;
    bootstrap_config.route->gateway_queue=&bootstrap_claims;
    execution_projection::AsyncPartitionStorageOwnerV1 bootstrap(
        bootstrap_config,registry,*manifest);
    assert(bootstrap.start()==
           execution_projection::PartitionStorageStartStatusV1::Ready &&
           bootstrap.bind_owner());
    bootstrap.stop();

    if (g_packed_history) config.route->gro2_path=dir/"packed"/"routes.gro2";
    config.route->continuation=create_soak_route_history(
        config.route->gro2_path,g_soak_active_segment_frames);
    if (g_soak_process) {
      config.route->continuation->process_backend=true;
      config.route->continuation->parallel_history=g_parallel_history;
      config.route->continuation->defer_baseline_refresh=g_defer_refresh;
    }
    pid_t monitor_pid=-1;
    int monitor_link=-1;
    if (g_soak_witness && !g_soak_process) {
      auto& history=*config.route->continuation;
      history.parallel_history=g_parallel_history;
      history.defer_baseline_refresh=g_defer_refresh;
      history.storage_fault=std::make_shared<execution_projection::RouteStorageFaultV1>();
      const auto& receipt=*history.manifest;
      const auto guard=dir/"supervisor";
      assert(std::filesystem::create_directory(guard));
      std::optional<ems::Gro2ProtectedPayloadV1> mirror;
      if (g_protected_fault || g_protected_soak) {
        const auto& archive=history.retirement.snapshot.archive;
        const auto& copy=archive.segments.at(0);
        const ems::Gro2PrefixCutV1 physical{copy.file.device,copy.file.inode,
                                           archive.packed_bytes,copy.sha256};
        mirror=ems::publish_gro2_protected_payload_v1(
            archive.path/"0.gro2",physical,guard/"prefix");
        assert(mirror);
      }
      const auto permit=guard/"start";
      const int fd=::open(permit.c_str(),O_CREAT|O_EXCL|O_WRONLY|O_CLOEXEC,0600);
      std::vector<unsigned char> bytes{'G','2','S','T','A','R','T','1'};
      for (auto value:{receipt.file.device,receipt.file.inode,receipt.witness->file.device,
                       receipt.witness->file.inode,std::uint64_t{17}})
        for (int i=7;i>=0;--i) bytes.push_back(static_cast<unsigned char>(value>>(i*8)));
      struct stat info{};
      assert(fd>=0 && ::write(fd,bytes.data(),bytes.size())==48 && ::fsync(fd)==0 &&
             ::fstat(fd,&info)==0 && ::close(fd)==0);
      // Simulated external provisioning only at fixture genesis.
      const auto approved=read_fixture_bytes(receipt.witness->path);
      assert(approved.size()==232);
      history.start_permit=execution_projection::RouteStartPermitV1{permit,
          {static_cast<std::uint64_t>(info.st_dev),info.st_ino},17};
      std::copy(approved.begin(),approved.end(),history.start_permit->approved_witness.begin());
      if (mirror) {
        auto watch=ems::Gro2PayloadWatchV1::bind(*mirror,mirror->origin);
        assert(watch);
        using Signal=execution_projection::RouteStorageFaultV1;
        if (g_monitor_soak) {
          using Monitor=execution_projection::RouteStorageMonitorV1;
          auto channel=g_checked_monitor ? Monitor::checked_tracking(*history.start_permit,
              history.retirement.snapshot,std::chrono::milliseconds(750),std::chrono::milliseconds(40)) :
              g_track_soak ? Monitor::tracking(*history.start_permit,
              history.retirement.snapshot,std::chrono::milliseconds(750)) :
              Monitor::create(*history.start_permit,
              std::chrono::milliseconds(g_monitor_lease ? 750 : 0));
          assert(channel.receiver && channel.reporter);
          int sockets[2];
          assert(::socketpair(AF_UNIX,SOCK_STREAM,0,sockets)==0);
          monitor_pid=::fork();
          assert(monitor_pid>=0);
          if (!monitor_pid) {
            channel.receiver.reset();
            ::close(sockets[0]);
            const auto& snapshot=history.retirement.snapshot;
            const auto& archive=snapshot.archive;
            const ems::Gro2PrefixCutV1 original{archive.source.device,archive.source.inode,
                archive.packed_bytes,archive.segments.front().sha256};
            std::unique_ptr<ems::Gro2PayloadWatchV1> peer;
            if (g_track_soak) {
              if (!channel.reporter->arm(*mirror)) ::_exit(2);
            } else {
              peer=ems::Gro2PayloadWatchV1::bind(*mirror,mirror->origin);
              if (!peer || !peer->cover(snapshot.source_path,original) ||
                  !peer->cover(archive.path/"0.gro2",mirror->origin)) ::_exit(2);
            }
            if (::write(sockets[1],"R",1)!=1) ::_exit(2);
            pollfd control{sockets[1],POLLIN,0};
            for (;;) {
              const bool wake=g_checked_monitor && !g_timer_monitor;
              const auto event=::poll(&control,1,wake ? 0 : 1);
              if (event<0 || (wake && !event &&
                  !channel.reporter->wait_for_request(std::chrono::milliseconds(1))) ||
                  (peer && !peer->unchanged()) ||
                  (g_monitor_lease && !channel.reporter->renew())) {
                (void)channel.reporter->report();
                ::_exit(3);
              }
              if (event) {
                char cmd{};
                if (g_checked_monitor) {
                  const auto count=channel.reporter->checks();
                  std::fprintf(stderr,"publication checks %llu\n",
                      static_cast<unsigned long long>(count));
                  if (count!=5*g_persistent_worker_pairs+3) ::_exit(6);
                }
                if (g_track_soak && channel.reporter->registered()!=
                    2+(2*g_persistent_worker_pairs-1)/g_soak_active_segment_frames) ::_exit(5);
                ::_exit(::read(sockets[1],&cmd,1)==1 && cmd=='Q' ? 0 : 4);
              }
            }
          }
          channel.reporter.reset();
          monitor_link=sockets[0];
          char ready{};
          assert(::close(sockets[1])==0 && ::read(monitor_link,&ready,1)==1 && ready=='R');
          history.storage_fault=std::make_shared<Signal>(std::move(channel.receiver),std::move(watch));
        } else history.storage_fault=std::make_shared<Signal>(std::move(watch));
        assert(!history.storage_fault->failed());
      }
    }
    if (process_fault) {
      const auto verify=fault_before_ingress ? verify_quorum_fault_before_ingress_completion :
                                               verify_process_witness_before_gateway;
      verify(config,registry,*manifest,{1,11,*candidate.decision.intent,902,1,802});
      std::filesystem::remove_all(dir);
      return;
    }
    RouteRotationCounter rotation_counter(g_persistent_worker_pairs);
    config.hooks.time_all_storage_requests=g_storage_phases;
    config.hooks.route_timing_context=&rotation_counter;
    config.hooks.route_timing=&RouteRotationCounter::observe;
    if (g_defer_refresh) {
      using Window=runtime::BaselineRefreshWindowV1;
      const Window busy(Window::Use::Refresh);
      assert(busy.acquired());
      auto& retained=*config.route->continuation;
      const auto& untouched=retained.process_backend ? retained.manifest->witness->path :
          retained.start_permit->path;
      const auto initial=read_fixture_bytes(untouched);
      ExecutionRecoveryFixture denied(config,registry,*manifest,
          g_persistent_worker_pairs,4*g_persistent_worker_pairs,g_persistent_worker_pairs);
      assert(denied.storage.start()==execution_projection::PartitionStorageStartStatusV1::WriterBusy &&
             !denied.storage.faulted() && !denied.storage.owner_ready() && !denied.claims.pending() &&
             read_fixture_bytes(untouched)==initial);
    }
    ExecutionRecoveryFixture fixture(config,registry,*manifest,
        g_persistent_worker_pairs,4*g_persistent_worker_pairs,
        g_persistent_worker_pairs);
    assert(fixture.recovery.recover()==
           execution_projection::CausalRecoveryStatusV1::Ready &&
           fixture.storage.owner_ready());
    const auto initial_queues=fixture.storage.queue_snapshot();
    assert(initial_queues.requests==0 && initial_queues.completions==0 &&
           !initial_queues.faulted);
    gateway_sim::AsyncSimulatedGatewayV1 measured_gateway(
        fixture.claims,1,nullptr,nullptr,nullptr,31);
    assert(measured_gateway.start()==
           gateway_sim::AsyncGatewayStartStatusV1::Ready &&
           measured_gateway.bind_response_owner());
    owner_causal_execution_flow(fixture.gate,fixture.storage,
        fixture.projection,measured_gateway,fixture.state,candidate,candidate_c,
        pause_worker,pause_observed,pause_ingress_handoff,
        ingress_handoff_entered,scenario,additional_candidates,
        [&](std::size_t completed,std::int64_t utc_ms,std::int64_t elapsed,
            SteadyPairTiming timing,
            ems::Gro2ReadMetricsV1 reads,ems::Gro2WriteMetricsV1 writes) {
          std::uint64_t fixture_bytes=0;
          for (const auto& entry:std::filesystem::recursive_directory_iterator(dir))
            if (entry.is_regular_file()) fixture_bytes+=entry.file_size();
          constexpr std::uint64_t storage_cap=512ULL*1024ULL*1024ULL;
          assert(fixture_bytes<=storage_cap);
          const auto queues=fixture.storage.queue_snapshot();
          const auto unresolved=fixture.storage.unresolved().size();
          const auto& continuation=*fixture.config.route->continuation;
          const auto initial_logical_base=
              continuation.retirement.snapshot.archive.source.byte_cut+
              continuation.retirement.snapshot.continuation_bytes;
          const auto route_frame_bytes=static_cast<std::uint64_t>(completed)*2U*
              ems::Gro2FrameV1{}.size();
          const auto& ready=rotation_counter.ready[completed-1];
          const auto& claim=rotation_counter.claim[completed-1];
          const auto zero=RouteClock::time_point{};
          assert(ready.owner_start!=zero && ready.owner_end!=zero &&
                 ready.published!=zero && ready.dequeued!=zero &&
                 ready.completed!=zero && claim.owner_start!=zero &&
                 claim.owner_end!=zero && claim.published!=zero &&
                 claim.dequeued!=zero && claim.completed!=zero);
          // Each fresh V3 fill retains two Plan reads on each side of commit.
          // G2W4 keeps separate Healthy requests after Ready and resolution.
          // Bootstrap adds two Retained requests. A Ready rotation adds
          // independent checks of the old and new generations.
          const bool split=(2*completed-1)%g_soak_active_segment_frames==0;
          if (g_soak_quorum) assert(bool(reads.historical_ready_reads)==split);
          if (g_soak_quorum && !split &&
              (!g_soak_quorum->archive_window_ms || (completed>1 && !reads.manifest_commits))) {
            const bool tiered=g_soak_quorum->archive_window_ms!=0;
            const auto rotations=completed>1 && (2*completed-2)%g_soak_active_segment_frames==0;
            const auto requests=(tiered ? 14u : 16u)+2u*(completed==1)+5u*rotations;
            const bool reserved=g_soak_quorum->reserved_append;
            // G2W6 rechecks the committed empty generation before installing
            // its successor, in addition to the worker's final observation.
            const auto extra=reserved && rotations ? 1u : 0u;
            assert(reads.manifest_commits==rotations && reads.process_requests==requests &&
                   reads.quorum_transactions==requests+4+2*rotations+extra && reads.active_ready_reads==9);
            // Parallel handoff compares both copies against the rehashed
            // prefix in the initial lease, in addition to later full checks.
            const auto rotation_checks=g_parallel_history ? 25u : 24u;
            verify_active_archive_checks(continuation.retirement.snapshot,reads,
                                         tiered ? 15u : 17u+rotation_checks*rotations);
            assert(reads.quorum_phases[0].calls==requests+extra+(reserved ? 2u : 0u) &&
                   reads.quorum_phases[1].calls==2u+rotations &&
                   reads.quorum_phases[2].calls==(reserved ? 0u : 2u)+rotations &&
                   reads.quorum_phases[3].calls==0);
          }
          std::uint64_t rotation_total{};
          for (const auto ns:reads.rotation_ns) {
            assert((ns>0)==(g_soak_process && reads.manifest_commits>0));
            assert(ns<=reads.process_service_ns-rotation_total);
            rotation_total+=ns;
          }
          std::uint64_t phase_calls{},phase_time{};
          for (const auto& phase:reads.quorum_phases) {
            phase_calls+=phase.calls;
            phase_time+=phase.ns;
          }
          assert(phase_calls==reads.quorum_transactions && phase_time==reads.quorum_ns);
          assert((reads.quorum_transactions>0)==g_soak_quorum.has_value());
          assert((reads.quorum_ns>0)==g_soak_quorum.has_value());
          assert((reads.process_service_ns>0)==g_soak_process &&
                 reads.process_roundtrip_ns>=reads.process_service_ns &&
                 reads.process_service_ns>=reads.quorum_ns);
          if (g_soak_process) {
            assert(ready.sync_start==zero && ready.sync_end==zero &&
                   claim.sync_start==zero && claim.sync_end==zero);
            assert(writes.ready_sync_ns && writes.unknown_sync_ns);
            assert(reads.process_requests && reads.process_ipc_bytes &&
                   reads.process_read_bytes && reads.process_cpu_ns &&
                   reads.process_read_bytes==reads.bytes_returned+reads.archive_bytes_returned);
          } else {
            assert(ready.sync_start!=zero && ready.sync_end!=zero &&
                   claim.sync_start!=zero && claim.sync_end!=zero);
            assert(!reads.process_requests && !reads.process_ipc_bytes &&
                   !reads.process_read_bytes && !reads.process_cpu_ns);
          }
          assert(ready.owner_start<=ready.published && ready.published<=ready.owner_end &&
                 claim.owner_start<=claim.published && claim.published<=claim.owner_end);
          assert(writes.bytes_written==2U*ems::Gro2FrameV1{}.size() &&
                 writes.durable_syncs==2 &&
                 writes.file_growth_bytes==2U*ems::Gro2FrameV1{}.size() &&
                 writes.measurement_errors==0);
          if (g_soak_witness) {
            assert(reads.witness_checks>0 &&
                   reads.witness_bytes_returned/232>=reads.witness_checks &&
                   reads.witness_bytes_returned<=reads.bytes_returned &&
                   reads.witness_syncs==(g_soak_quorum && g_soak_quorum->reserved_append ? 4u : 2u)+reads.manifest_commits);
          } else {
            assert(!reads.witness_checks && !reads.witness_bytes_returned && !reads.witness_syncs);
          }
          const auto ns=[](RouteClock::duration duration) {
            return std::chrono::duration_cast<std::chrono::nanoseconds>(duration).count();
          };
          // Endpoints already observed by the harness. Keep the three
          // gaps separate from the two queue and two service intervals.
          const auto before_ready=ns(ready.published-timing.origin)-timing.started_ns;
          const auto between=ns(claim.published-ready.completed);
          const auto after_claim=timing.completed_ns-ns(claim.completed-timing.origin);
          assert(before_ready>=0 && between>=0 && after_claim>=0);
          if (g_storage_trace) {
            const auto& slices=rotation_counter.trace.at(completed-1);
            std::fprintf(stdout,"{\"type\":\"storage_trace\",\"completed_pairs\":%zu",completed);
            auto remaining=reads.archive_bytes_returned;
            std::array<WorkerSlice::Number,6> outside{
                reads.process_requests,reads.process_service_ns,reads.quorum_phases[0].ns,
                reads.quorum_phases[1].ns,reads.quorum_phases[2].ns,reads.quorum_phases[0].calls};
            const auto emit=[&](const char* key,const RouteRequestTiming& span,const WorkerSlice& sample) {
              assert(sample.bytes<=remaining);
              remaining-=sample.bytes;
              if (g_soak_quorum) {
                auto& w=sample.work;
                for (std::size_t i=0;i<w.size();++i) {
                  assert(w[i]<=outside[i]);
                  outside[i]-=w[i];
                }
                assert(w[2]+w[3]+w[4]<=w[1]);
                std::fprintf(stdout,",\"%s_worker\":[%llu,%llu,%llu,%llu,%llu,%llu]",key,
                    w[0],w[1],w[2],w[3],w[4],w[5]);
              }
              std::fprintf(stdout,",\"%s\":[%lld,%llu,%llu,%llu]",key,
                  static_cast<long long>(ns(span.completed-span.dequeued)),
                  sample.cpu,sample.bytes,sample.validation);
            };
            emit("command",rotation_counter.command.samples.at(completed-1),slices[0]);
            emit("ready",ready,slices[1]);
            emit("claim",claim,slices[2]);
            emit("fill",rotation_counter.fill.samples.at(completed-1),slices[3]);
            if (g_soak_quorum)
              std::fprintf(stdout,",\"outside_worker\":[%llu,%llu,%llu,%llu,%llu,%llu]",
                  outside[0],outside[1],outside[2],outside[3],outside[4],outside[5]);
            std::fprintf(stdout,",\"outside_bytes\":%llu}\n",static_cast<unsigned long long>(remaining));
          }
          if (g_storage_phases) {
            const auto split_interval=[&](const RouteRequestTiming& span,
                                          std::int64_t start,std::int64_t end) {
              const auto pub=ns(span.published-timing.origin);
              const auto pop=ns(span.dequeued-timing.origin);
              const auto done=ns(span.completed-timing.origin);
              assert(start<=pub && pub<=pop && pop<=done && done<=end);
              return std::array<long long,4>{pub-start,pop-pub,done-pop,end-done};
            };
            const auto a=split_interval(rotation_counter.command.samples.at(completed-1),
                timing.started_ns,ns(ready.published-timing.origin));
            const auto b=split_interval(rotation_counter.fill.samples.at(completed-1),
                ns(claim.completed-timing.origin),timing.completed_ns);
            std::fprintf(stdout,
                "{\"type\":\"storage_intervals\",\"completed_pairs\":%zu,"
                "\"command\":[%lld,%lld,%lld,%lld],\"fill\":[%lld,%lld,%lld,%lld]}\n",
                completed,a[0],a[1],a[2],a[3],b[0],b[1],b[2],b[3]);
          }
          std::fprintf(stdout,
              "{\"type\":\"sample\",\"utc_ms\":%lld,\"elapsed_ms\":%lld,"
              "\"scheduled_ns\":%lld,\"started_ns\":%lld,\"completed_ns\":%lld,"
              "\"offered_pairs\":%zu,\"completed_pairs\":%zu,"
              "\"request_depth\":%zu,\"completion_depth\":%zu,"
              "\"unresolved\":%zu,\"rotations_started\":%zu,"
              "\"rotations_finished\":%zu,\"fixture_bytes\":%llu,"
              "\"active_segment_frames\":%zu,\"archive_segment_frames\":%zu,"
              "\"first_seeded_route\":%zu,"
              "\"packed_history_bytes\":%llu,\"varied_history\":%s,"
              "\"logical_route_offset_bytes\":%llu,"
              "\"route_frame_bytes_appended\":%llu,"
              "\"gro2_pread_calls\":%llu,\"gro2_bytes_read\":%llu,"
              "\"gro2_archive_bytes_read\":%llu,"
              "\"gro2_cut_store_bytes_read\":%llu,"
              "\"gro2_archive_validation_ns\":%llu,"
              "\"gro2_archive_hash_ns\":%llu,"
              "\"gro2_cut_store_verify_ns\":%llu,"
              "\"gro2_archive_compare_bytes\":%llu,\"gro2_archive_compare_ns\":%llu,"
              "\"gro2_witness_checks\":%llu,\"gro2_witness_bytes_read\":%llu,"
              "\"gro2_witness_syncs\":%llu,"
              "\"gro2_plan_value_bytes\":%zu,"
              "\"gro2_plan_misses\":%llu,\"gro2_token_misses\":%llu,"
              "\"gro2_active_ready_reads\":%llu,\"gro2_historical_ready_reads\":%llu,"
              "\"gro2_tiered_checks\":%llu,\"gro2_audit_runs\":%llu,"
              "\"gro2_audit_payload_bytes\":%llu,"
              "\"gro2_process_requests\":%llu,\"gro2_process_ipc_bytes\":%llu,"
              "\"gro2_process_read_bytes\":%llu,\"gro2_process_cpu_ns\":%llu,"
              "\"gro2_quorum_transactions\":%llu,\"gro2_quorum_ns\":%llu,"
              "\"gro2_observe_calls\":%llu,\"gro2_observe_ns\":%llu,"
              "\"gro2_prepare_calls\":%llu,\"gro2_prepare_ns\":%llu,"
              "\"gro2_commit_calls\":%llu,\"gro2_commit_ns\":%llu,"
              "\"gro2_other_calls\":%llu,\"gro2_other_ns\":%llu,"
              "\"gro2_process_roundtrip_ns\":%llu,\"gro2_process_service_ns\":%llu,"
              "\"gro2_rotate_seal_ns\":%llu,"
              "\"gro2_rotate_release_ns\":%llu,"
              "\"gro2_rotate_recover_ns\":%llu,"
              "\"gro2_rotate_stage_ns\":%llu,"
              "\"gro2_rotate_commit_ns\":%llu,"
              "\"gro2_rotate_bind_ns\":%llu,"
              "\"gro2_rotate_confirm_ns\":%llu,"
              "\"manifest_commits\":%llu,"
              "\"manifest_precheck_ns\":%llu,"
              "\"manifest_encode_write_ns\":%llu,"
              "\"manifest_fsync_ns\":%llu,"
              "\"manifest_postcheck_ns\":%llu,"
              "\"gro2_frame_bytes\":%zu,"
              "\"gro2_write_calls\":%llu,\"gro2_bytes_written\":%llu,"
              "\"gro2_durable_syncs\":%llu,\"gro2_file_growth_bytes\":%llu,"
              "\"gro2_write_measurement_errors\":%llu,"
              "\"before_ready_ns\":%lld,\"ready_to_claim_ns\":%lld,\"after_claim_ns\":%lld,"
              "\"ready_owner_submit_ns\":%lld,\"claim_owner_submit_ns\":%lld,"
              "\"ready_queue_ns\":%lld,\"ready_service_ns\":%lld,"
              "\"ready_fsync_ns\":%lld,\"claim_queue_ns\":%lld,"
              "\"claim_service_ns\":%lld,\"claim_fsync_ns\":%lld,"
              "\"claim_fence_acquire_ns\":%llu}\n",
              static_cast<long long>(utc_ms),static_cast<long long>(elapsed),
              static_cast<long long>(timing.scheduled_ns),
              static_cast<long long>(timing.started_ns),
              static_cast<long long>(timing.completed_ns),
              completed,completed,
              queues.requests,queues.completions,unresolved,
              rotation_counter.started.load(std::memory_order_relaxed),
              rotation_counter.finished.load(std::memory_order_relaxed),
              static_cast<unsigned long long>(fixture_bytes),
              continuation.retirement.snapshot.active_segment_frames,
              continuation.retirement.snapshot.archive.segment_frames,
              first_seeded_route(g_persistent_worker_pairs),
              static_cast<unsigned long long>(continuation.retirement.snapshot.archive.packed_bytes),
              g_varied_history ? "true" : "false",
              static_cast<unsigned long long>(initial_logical_base+route_frame_bytes),
              static_cast<unsigned long long>(route_frame_bytes),
              static_cast<unsigned long long>(reads.pread_calls),
              static_cast<unsigned long long>(reads.bytes_returned),
              static_cast<unsigned long long>(reads.archive_bytes_returned),
              static_cast<unsigned long long>(reads.cut_store_bytes_returned),
              static_cast<unsigned long long>(reads.archive_validation_ns),
              static_cast<unsigned long long>(reads.archive_hash_ns),
              static_cast<unsigned long long>(reads.cut_store_verify_ns),
              static_cast<unsigned long long>(reads.archive_compare_bytes),
              static_cast<unsigned long long>(reads.archive_compare_ns),
              static_cast<unsigned long long>(reads.witness_checks),
              static_cast<unsigned long long>(reads.witness_bytes_returned),
              static_cast<unsigned long long>(reads.witness_syncs),
              ems::Gro2SoakRecoveryAuditV1::plan_value_bytes,
              static_cast<unsigned long long>(reads.plan_misses),
              static_cast<unsigned long long>(reads.token_misses),
              static_cast<unsigned long long>(reads.active_ready_reads),
              static_cast<unsigned long long>(reads.historical_ready_reads),
              static_cast<unsigned long long>(reads.tiered_checks),
              static_cast<unsigned long long>(reads.audit_runs),
              static_cast<unsigned long long>(reads.audit_payload_bytes),
              static_cast<unsigned long long>(reads.process_requests),
              static_cast<unsigned long long>(reads.process_ipc_bytes),
              static_cast<unsigned long long>(reads.process_read_bytes),
              static_cast<unsigned long long>(reads.process_cpu_ns),
              static_cast<unsigned long long>(reads.quorum_transactions),
              static_cast<unsigned long long>(reads.quorum_ns),
              static_cast<unsigned long long>(reads.quorum_phases[0].calls),
              static_cast<unsigned long long>(reads.quorum_phases[0].ns),
              static_cast<unsigned long long>(reads.quorum_phases[1].calls),
              static_cast<unsigned long long>(reads.quorum_phases[1].ns),
              static_cast<unsigned long long>(reads.quorum_phases[2].calls),
              static_cast<unsigned long long>(reads.quorum_phases[2].ns),
              static_cast<unsigned long long>(reads.quorum_phases[3].calls),
              static_cast<unsigned long long>(reads.quorum_phases[3].ns),
              static_cast<unsigned long long>(reads.process_roundtrip_ns),
              static_cast<unsigned long long>(reads.process_service_ns),
              static_cast<unsigned long long>(reads.rotation_ns[0]),
              static_cast<unsigned long long>(reads.rotation_ns[1]),
              static_cast<unsigned long long>(reads.rotation_ns[2]),
              static_cast<unsigned long long>(reads.rotation_ns[3]),
              static_cast<unsigned long long>(reads.rotation_ns[4]),
              static_cast<unsigned long long>(reads.rotation_ns[5]),
              static_cast<unsigned long long>(reads.rotation_ns[6]),
              static_cast<unsigned long long>(reads.manifest_commits),
              static_cast<unsigned long long>(reads.manifest_precheck_ns),
              static_cast<unsigned long long>(reads.manifest_encode_write_ns),
              static_cast<unsigned long long>(reads.manifest_fsync_ns),
              static_cast<unsigned long long>(reads.manifest_postcheck_ns),
              ems::Gro2FrameV1{}.size(),
              static_cast<unsigned long long>(writes.write_calls),
              static_cast<unsigned long long>(writes.bytes_written),
              static_cast<unsigned long long>(writes.durable_syncs),
              static_cast<unsigned long long>(writes.file_growth_bytes),
              static_cast<unsigned long long>(writes.measurement_errors),
              static_cast<long long>(before_ready),static_cast<long long>(between),
              static_cast<long long>(after_claim),
              static_cast<long long>(ns(ready.owner_end-ready.owner_start)),
              static_cast<long long>(ns(claim.owner_end-claim.owner_start)),
              static_cast<long long>(ns(ready.dequeued-ready.published)),
              static_cast<long long>(ns(ready.completed-ready.dequeued)),
              g_soak_process ? static_cast<long long>(writes.ready_sync_ns) :
                  static_cast<long long>(ns(ready.sync_end-ready.sync_start)),
              static_cast<long long>(ns(claim.dequeued-claim.published)),
              static_cast<long long>(ns(claim.completed-claim.dequeued)),
              g_soak_process ? static_cast<long long>(writes.unknown_sync_ns) :
                  static_cast<long long>(ns(claim.sync_end-claim.sync_start)),
              static_cast<unsigned long long>(execution_projection::detail::grc2_acquire_ns.load()));
          std::fflush(stdout);
        },memory_results);
    assert(fixture.storage.owner_ready());
    fixture.storage.stop();
    measured_gateway.stop();
    if (g_monitor_soak) {
      int status{};
      assert(monitor_pid>0 && ::write(monitor_link,"Q",1)==1 && ::close(monitor_link)==0 &&
             ::waitpid(monitor_pid,&status,0)==monitor_pid && WIFEXITED(status) &&
             WEXITSTATUS(status)==0);
    }
    const auto expected_rotations=(2*g_persistent_worker_pairs-1)/
        g_soak_active_segment_frames;
    assert(fixture.storage.unresolved().empty() &&
           fixture.state.position_lots(1,10,99)==
               4*g_persistent_worker_pairs &&
           fixture.storage.queue_snapshot().requests==0 &&
           fixture.storage.queue_snapshot().completions==0 &&
           !fixture.storage.queue_snapshot().faulted &&
           rotation_counter.started.load(std::memory_order_relaxed)==expected_rotations &&
           rotation_counter.finished.load(std::memory_order_relaxed)==expected_rotations);
    const auto& retained=*fixture.config.route->continuation;
    std::optional<ems::Gro2ContinuationManifestV1> publication;
    std::optional<ems::Gro2ContinuationManifestSelectionV1> selected;
    if (g_soak_quorum) {
      // Verify the retained generation through the storage child first,
      // then release its writer lock before the independent cold audit.
      {
        ems::Gro2ProcessStoreV1 audit(retained.retirement,*retained.manifest,retained.parallel_history);
        assert(audit.healthy() && audit.retained() && audit.generation()==expected_rotations);
      }
      selected=ems::Gro2ContinuationManifestV1::audit_quorum_v1(
          *retained.manifest,retained.retirement);
    } else {
      publication.emplace(*retained.manifest,retained.retirement);
      selected=publication->latest();
    }
    assert(selected && selected->chain.sealed.size()==expected_rotations);
    ems::Gro2ContinuationCutStoreV1 cut_store(selected->store);
    const auto latest=cut_store.latest();
    assert(latest && retained.manifest->witness.has_value()==g_soak_witness);
    if (g_soak_witness && !g_soak_quorum) assert(publication->witness_matches(*latest));
    ems::Gro2WalV1 persisted(selected->chain,*latest);
    assert(ems::Gro2SoakRecoveryAuditV1::matches(persisted,
        first_seeded_route(g_persistent_worker_pairs),g_soak_history_pairs,
        g_persistent_worker_pairs));
#if defined(__APPLE__)
    if (g_protected_soak) {
      assert(!retained.storage_fault->failed());
      assert(::chflags((dir/"supervisor"/"prefix").c_str(),0)==0);
    }
#endif
    std::filesystem::remove_all(dir);
    return;
  }
  execution_projection::AsyncPartitionStorageOwnerV1 storage(
      config,registry,*manifest);
  if (!hosted && !owner_group) {
    const auto storage_start=storage.start();
    if (fenced_mode && storage_start!=
            execution_projection::PartitionStorageStartStatusV1::Ready)
      std::fprintf(stderr,"GQP2 fenced storage start=%u\n",
          static_cast<unsigned>(storage_start));
    assert(storage_start==execution_projection::PartitionStorageStartStatusV1::Ready);
    assert(storage.bind_owner());
  }
  if (owner_group) {
    auto peer_config=writer_config;
    peer_config.source.partition=8;
    if (owner_group_crash_load)
      peer_config.max_sequence=HostGroupCrashCut::kLoadQuoteRecords;
    if (owner_group_load) peer_config.max_sequence=test::HostGroupLoad::kHotCount;
    auto cold_config=peer_config;
    cold_config.source.partition=9;
    cold_config.max_sequence=test::HostGroupLoad::kColdCount;
    auto peer_quote=quote;
    peer_quote.source=peer_config.source;
    const auto peer_path=dir/"group-peer.gqd";
    const auto cold_path=dir/"group-cold.gqd";
    using execution_projection::CausalSimulationCommandV1;
    const std::array commands{
        CausalSimulationCommandV1{{301,1,7,20,1,301,201,1},
            {1,11,*candidate.decision.intent,902,1,802},86,0,31,702,602,4,100},
        CausalSimulationCommandV1{{302,1,7,20,2,302,202,1},
            {2,12,*candidate_c.decision.intent,903,2,803},87,1,31,703,603,4,100}};
    const auto run_owners=[&](HostGroupCrashCut* crash) {
      strategy_sim::StrategyQuoteEventLoopV1 peer(peer_path,peer_config,
          config.route->reference_path,strategy_sim::DecisionJournalOpenModeV1::CreateNew,
          reference_cut,2);
      std::optional<strategy_sim::StrategyQuoteEventLoopV1> cold;
      if (owner_group_load)
        cold.emplace(cold_path,cold_config,config.route->reference_path,
            strategy_sim::DecisionJournalOpenModeV1::CreateNew,reference_cut,2);
      const HostGroupStrategyRestart recovery{peer_config,*reference_cut};
      std::optional<HostGroupExecutionRecovery> execution_recovery;
      if (owner_group_execution_recovery) {
        assert(candidate_after_restart && candidate_after_restart->decision.intent);
        execution_recovery.emplace(HostGroupExecutionRecovery{registry,*manifest,
            CausalSimulationCommandV1{{303,1,7,20,3,303,203,1},
                {3,13,*candidate_after_restart->decision.intent,903,1,804},88,2,31,704,604,4,100},
            retained_continuation});
      }
      const auto execute_group=[&](HostGroupExecutionPeerV1* second_owner) {
        owner_group_cross_domain_flow(storage,gateway,config,registry,*manifest,commands,
            peer,peer_quote,peer_path,
            owner_group_durable_backpressure ? HostedStoragePause{pause_publication,publication_observed}
                                            : HostedStoragePause{pause_worker,pause_observed},
            cold ? &*cold : nullptr,
            owner_group_load_paused,crash,owner_group_restart ? &recovery : nullptr,
            execution_recovery ? &*execution_recovery : nullptr,
            owner_group_durable_backpressure ? &pause_gateway_consumer : nullptr,
            second_owner);
      };
      if (dual_execution) {
        assert(second_config && second_claims && second_binding);
        execution_projection::AsyncPartitionStorageOwnerV1 second_storage(
            *second_config,*second_registry,*second_manifest);
        struct GatewayProbe {
          std::atomic<std::size_t>& handoffs;
          std::atomic<bool> defer_response;
        } probe{second_handoffs,resume_fill};
        const gateway_sim::AsyncGatewayTraceHookV1 count_second_handoffs{
            nullptr,[](void* context,bool consumed) noexcept {
              if (!consumed) return;
              auto& probe=*static_cast<GatewayProbe*>(context);
              probe.handoffs.fetch_add(1,std::memory_order_release);
              // A concurrent owner poll may already have passed the shutdown
              // check. Keep its response private until that owner faults.
              assert(wait_for<bool>([&]() -> std::optional<bool> {
                if (!probe.defer_response.load(std::memory_order_acquire)) return true;
                return std::nullopt;
              }));
            },&probe};
        gateway_sim::AsyncSimulatedGatewayV1 second_gateway(
            *second_claims,1,&probe.defer_response,nullptr,nullptr,31,count_second_handoffs);
        runtime::InMemoryPartitionExecutorV1 second_executor(1,10,20,1,2);
        assert(second_candidate && second_candidate->decision.intent);
        std::vector second_commands{CausalSimulationCommandV1{
            {401,1,10,20,1,401,211,1},
            {11,21,*second_candidate->decision.intent,902,1,1802},
            87,0,31,1702,1602,4,100}};
        if (resume_fill) second_commands.push_back({
            {405,1,10,20,3,405,212,1},
            {12,22,*next_candidate->decision.intent,903,1,1803},
            88,1,31,1703,1603,4,100});
        HostGroupExecutionPeerV1 second_owner{
            second_storage,second_gateway,*second_config,*second_registry,
            *second_manifest,second_executor,
            {801,1,10,90,1,86,0,1},second_commands,
            second_pause_requested,second_pause_observed,second_handoffs,
            dual_execution_fault_recovery,resume_fill,probe.defer_response};
        execute_group(&second_owner);
      } else {
        execute_group(nullptr);
      }
    };
    if (owner_group_crash || owner_group_crash_load) {
      // Setup workers are stopped above. The child creates all Host workers
      // after the fork and holds the writer endpoints until the parent kills it.
      int witness_pipe[2]{};
      assert(::pipe(witness_pipe)==0);
      const auto child=::fork();
      assert(child>=0);
      if (child==0) {
        assert(::close(witness_pipe[0])==0);
        HostGroupCrashCut cut{witness_pipe[1],owner_group_crash_load ?
            HostGroupCrashCut::kLoadQuoteRecords : 2};
        cut.rotation_crash=rotation_crash;
        cut.load_route_wal=owner_group_crash_load && !rotation_crash;
        active_crash_context=&cut;
        run_owners(&cut);
        ::_exit(2);
      }
      assert(::close(witness_pipe[1])==0);
      kill_at_child_witness(child,witness_pipe[0],HostGroupCrashCut::kWitness);
    } else {
      run_owners(nullptr);
    }
    const auto check_quote_prefix=[&](const auto& path,const auto& config_for_partition,
        std::size_t expected) {
      strategy_sim::DurableQuoteDecisionV1 reopened(path,config_for_partition,
          config.route->reference_path,strategy_sim::DecisionJournalOpenModeV1::RecoverExisting,
          reference_cut);
      const auto records=reopened.verified_prefix();
      if (!records || records->size()!=expected)
        std::fprintf(stderr,"quote recovery mismatch path=%s status=%u size=%zu expected=%zu\n",
            path.c_str(),static_cast<unsigned>(reopened.status()),
            records ? records->size() : 0,expected);
      assert(records && records->size()==expected);
      const auto bytes=std::filesystem::file_size(path);
      auto next=quote;
      next.source=config_for_partition.source;
      for (std::size_t i=0;i<expected;++i) {
        const auto& saved=(*records)[i];
        assert(saved.quote==next && saved.evaluation_time_ns==105+i);
        if (owner_group_crash || owner_group_crash_load) {
          using Decision=strategy_sim::QuoteDecisionStatusV1;
          const auto replay=reopened.evaluate(next,105+i);
          assert(replay.status==(saved.decision.intent ? Decision::ReplayCandidate :
                                                       Decision::ReplayNoSignal));
          assert(replay.reason==saved.decision.reason &&
                 replay.intent.has_value()==saved.decision.intent.has_value());
          if (saved.decision.intent)
            assert(replay.intent->intent_id==saved.decision.intent->intent_id &&
                   replay.intent->limit_price_ticks==saved.decision.intent->limit_price_ticks &&
                   replay.intent->open_quantity_lots==saved.decision.intent->open_quantity_lots);
        }
        ++next.sequence;
        ++next.exchange_time_ns;
        ++next.receive_time_ns;
      }
      assert(std::filesystem::file_size(path)==bytes);
    };
    if (owner_group_load) {
      check_quote_prefix(peer_path,peer_config,test::HostGroupLoad::kHotCount);
      check_quote_prefix(cold_path,cold_config,test::HostGroupLoad::kColdCount);
    } else if (owner_group_execution_recovery) {
      check_quote_prefix(peer_path,peer_config,group_recovery_quote_count(retained_continuation));
    } else if (dual_execution_fault_recovery) {
      check_quote_prefix(peer_path,peer_config,2);
    } else if (owner_group_crash || owner_group_crash_load || owner_group_restart) {
      check_quote_prefix(peer_path,peer_config,owner_group_crash_load ?
          HostGroupCrashCut::kLoadQuoteRecords : 2);
    } else {
      const strategy_sim::DurableQuoteDecisionV1 reopened(peer_path,peer_config,
          config.route->reference_path,
          strategy_sim::DecisionJournalOpenModeV1::RecoverExisting,reference_cut);
      const auto records=reopened.verified_prefix();
      assert(records && records->size()==1 && records->front().quote==peer_quote &&
             records->front().evaluation_time_ns==105 &&
             records->front().decision.intent);
    }
    const auto replay_commands=(owner_group_load || owner_group_crash ||
        owner_group_crash_load || owner_group_restart) ?
        std::span<const CausalSimulationCommandV1>(commands) : std::span<const CausalSimulationCommandV1>{};
    const auto read_routes=[&] { return read_fixture_bytes(config.route->gro2_path); };
    const auto routes_before=(owner_group_crash || owner_group_crash_load) ?
        read_routes() : std::vector<char>{};
    const auto quotes_before=owner_group_crash_load ?
        read_fixture_bytes(peer_path) : std::vector<char>{};
    std::vector<char> routes_after_repair;
    if (rotation_crash) {
      assert(routes_before.size()==2*g_soak_history_pairs*ems::Gro2FrameV1{}.size());
      assert(!std::filesystem::exists(ems::gro2_continuation_path_v1(config.route->gro2_path,1)));
    } else if (owner_group_crash_load) {
      constexpr auto frame_bytes=ems::Gro2FrameV1{}.size();
      assert(!routes_before.empty() && routes_before.size()%frame_bytes==1 &&
             routes_before.size()>frame_bytes*HostGroupCrashCut::kLoadRouteHistoryPairs*2);
      const auto committed_bytes=routes_before.size()-1;
      for (std::size_t offset=0;offset<committed_bytes;offset+=frame_bytes) {
        const auto decoded=ems::decode_gro2(std::span(
            reinterpret_cast<const std::uint8_t*>(routes_before.data()+offset),
            frame_bytes));
        assert(decoded);
      }
      {
        ems::Gro2WalV1 interrupted(config.route->gro2_path,
            ems::Gro2WalOpenModeV1::RecoverExisting);
        assert(interrupted.status()==ems::Gro2WalStatusV1::UncertainTail &&
               !interrupted.healthy());
      }
      std::filesystem::resize_file(config.route->gro2_path,committed_bytes);
      {
        ems::Gro2WalV1 recovered_route(config.route->gro2_path,
            ems::Gro2WalOpenModeV1::RecoverExisting);
        assert(recovered_route.healthy());
        for (std::size_t i=0;
             i<HostGroupCrashCut::kLoadRouteHistoryPairs;++i) {
          const auto plan=kFirstSeededRoute+i;
          assert(recovered_route.ready(plan) &&
                 recovered_route.unknown(plan)==true);
        }
        if (!recovered_route.ready(86) ||
            recovered_route.unknown(86)!=false)
          std::fprintf(stderr,"recovered route plan86 ready=%d unknown=%d frames=%zu\n",
              recovered_route.ready(86).has_value(),
              recovered_route.unknown(86).value_or(false),
              committed_bytes/frame_bytes);
        assert(recovered_route.ready(86) &&
               recovered_route.unknown(86)==false);
      }
      routes_after_repair=read_routes();
    }
    if (owner_group_crash) {
      assert(!routes_before.empty());
      const auto resumed=recover_settlement_snapshot(config,registry,*manifest,2,
          replay_commands,2,4,false,{},RestartCommandCut::SecondPending);
      assert(resumed && resumed->source_cut().sequence==2 && resumed->fills().size()==1);
    }
    if (dual_execution) {
      if (dual_execution_fault_recovery && !resume_fill) {
        const auto recovered_second=recover_settlement_snapshot(
            *second_config,*second_registry,*second_manifest,2,{},1,0,false,{},
            RestartCommandCut::BothCompleted,{},0,4);
        const ems::Gro2WalV1 routes(second_config->route->gro2_path,
            ems::Gro2WalOpenModeV1::RecoverExisting);
        assert(routes.plan_status(87)==ems::Gro2PlanStatusV1::Missing);
        assert(recovered_second && recovered_second->source_cut().sequence==1 &&
               recovered_second->fills().empty() &&
               second_handoffs.load(std::memory_order_acquire)==0);
      } else if (resume_fill) {
        const auto settlement=recover_settlement_snapshot(*second_config,
            *second_registry,*second_manifest,2,{},2,4,false,{},
            RestartCommandCut::BothCompleted,{},8,0,8);
        const execution_projection::CausalSettlementPositionV1 position{1,10,99,8};
        assert(settlement && settlement->source_cut().sequence==3 &&
               settlement->positions().size()==1 && settlement->positions().front()==position &&
               settlement->fills().size()==2 && second_claims->pending()==0 &&
               second_handoffs.load()==1);
        for (std::size_t i=0;i<2;++i) {
          const auto& fill=settlement->fills()[i];
          assert(fill.report.execution_id==1602+i && fill.report.order_id==902+i &&
                 fill.report.quantity_lots==4 && fill.report.price_ticks==100 &&
                 fill.report.envelope.producer_sequence==2+i &&
                 fill.route.gro2.ready.fields[0]==87+i && fill.route.gro2.unknown.fields[0]==87+i);
        }
      } else {
        const auto second_recovered=recover_settlement_snapshot(
            *second_config,*second_registry,*second_manifest,2);
        const execution_projection::CausalSettlementPositionV1 second_position{
            1,10,99,4};
        assert(second_recovered && second_recovered->source_cut().sequence==2 &&
               second_recovered->positions().size()==1 &&
               second_recovered->fills().size()==1 &&
               second_recovered->positions().front()==second_position &&
               second_recovered->fills().front().report.execution_id==1602 &&
               second_recovered->fills().front().route.gro2.ready.fields[0]==87 &&
               second_recovered->fills().front().route.gro2.unknown.fields[0]==87 &&
               second_claims->pending()==0 &&
               second_handoffs.load(std::memory_order_acquire)==1);
      }
    }
    // Time only the final settlement reconstruction. Earlier journal repair,
    // fencing and the first accepted post-restart order have different boundaries.
    const auto snapshot_begin=RouteClock::now();
    const auto recovered=owner_group_crash_load ?
        recover_settlement_snapshot(config,registry,*manifest,2,{},1,0,false,{},
            RestartCommandCut::BothCompleted,{},0,4) :
        recover_settlement_snapshot(config,registry,*manifest,2,replay_commands);
    const auto snapshot_duration=RouteClock::now()-snapshot_begin;
    if (owner_group_crash_load) {
      assert(recovered && recovered->source_cut().sequence==1 &&
             recovered->fills().empty());
    } else {
      assert(recovered && recovered->source_cut().sequence==
                 (owner_group_execution_recovery ? 3 : 2) &&
             recovered->positions().size()==1 &&
             recovered->fills().size()==(owner_group_execution_recovery ? 2 : 1));
      assert((recovered->positions().front()==
             execution_projection::CausalSettlementPositionV1{1,10,99,
                 owner_group_execution_recovery ? 8 : 4}));
      const auto& fill=recovered->fills().front();
      assert(fill.report.execution_id==602 && fill.report.venue_session_id==31 &&
             fill.report.quantity_lots==4 && fill.report.price_ticks==100 &&
             fill.route.gro2.ready.fields[0]==86 &&
             fill.route.gro2.unknown.fields[0]==86 &&
             fill.route.decision.intent.intent_id==candidate.decision.intent->intent_id);
    }
    const auto* fill=owner_group_crash_load ? nullptr : &recovered->fills().front();
    if (owner_group_durable_backpressure && fill) {
      constexpr auto frame_bytes=ems::Gro2FrameV1{}.size();
      assert(durable_group_handoffs.load(std::memory_order_acquire)==1 &&
             fill->route.gro2.ready_offset==2*frame_bytes &&
             fill->route.gro2.unknown_offset==3*frame_bytes);
    }
    if (owner_group_execution_recovery) {
      const auto& fresh=recovered->fills().back();
      assert(fresh.report.execution_id==604 && fresh.report.venue_session_id==31 &&
             fresh.report.quantity_lots==4 && fresh.report.price_ticks==100 &&
             fresh.report.envelope.producer_sequence==3 &&
             fresh.route.gro2.ready.fields[0]==88 && fresh.route.gro2.unknown.fields[0]==88 &&
             fresh.route.decision.intent.intent_id==candidate_after_restart->decision.intent->intent_id);
      if (retained_continuation) {
        assert(config.route->continuation);
        verify_group_route_coordinates(config.route->continuation->retirement.snapshot,
                                       fill->route.gro2,fresh.route.gro2);
      }
    }
    if (owner_group_crash)
      assert(read_routes()==routes_before);
    if (rotation_crash) {
      assert(!quotes_before.empty() && read_fixture_bytes(peer_path)==quotes_before &&
             read_routes()==routes_before);
      const auto& retained=*config.route->continuation;
      ems::Gro2ContinuationManifestV1 generations(*retained.manifest,retained.retirement);
      const auto selected=generations.latest();
      assert(selected && selected->chain.sealed.size()==1);
      ems::Gro2ContinuationCutStoreV1 store(selected->store);
      const auto cut=store.latest();
      assert(cut && cut->active.byte_cut==0);
      ems::Gro2WalV1 wal(selected->chain,*cut);
      assert(wal.healthy() && wal.unknown(kFirstSeededRoute)==true &&
             wal.unknown(kFirstSeededRoute+g_soak_history_pairs-1)==true &&
             wal.ready(86) && wal.unknown(86)==false);
    } else if (owner_group_crash_load) {
      assert(!quotes_before.empty() && read_fixture_bytes(peer_path)==quotes_before &&
             !routes_before.empty() && read_routes()==routes_after_repair &&
             recovered->fills().empty());
      std::fprintf(stderr,
          "issue322_crash_under_load quote_records=%zu quote_journal_bytes=%zu "
          "route_journal_bytes=%zu route_history_pairs=%zu "
          "gro2_torn_tail_bytes=1 recovered_fills=%zu\n",
          HostGroupCrashCut::kLoadQuoteRecords,quotes_before.size(),
          read_routes().size(),HostGroupCrashCut::kLoadRouteHistoryPairs,
          recovered->fills().size());
    }
    if ((owner_group_execution_recovery && retained_continuation) ||
        owner_group_crash_load || rotation_crash) {
      std::fprintf(stderr,
          "gro2_settlement_reconstruction scenario=%s snapshot_ns=%lld fills=%zu\n",
          rotation_crash ? "rotation" : owner_group_crash_load ? "torn_tail" : "retained",
          static_cast<long long>(
              std::chrono::duration_cast<std::chrono::nanoseconds>(snapshot_duration).count()),
          recovered->fills().size());
    }
    std::filesystem::remove_all(dir);
    return;
  }
  auto gate_binding=binding;
  if (scenario==WorkerFlow::OwnerWrongBinding) {
    execution::ExecutionIngressJournal alternate(dir/"alternate.gtw",stream);
    assert(alternate.healthy() && alternate.file_identity());
    gate_binding.ingress_genesis.file=*alternate.file_identity();
    assert(gate_binding.ingress_genesis!=binding.ingress_genesis);
  }
  execution_projection::AppliedIngressProjectionV1 projection(
      state,stream,gate_binding.ingress_genesis.file);
  execution_projection::Grc2CommitGateV1 gate(
      state,projection,storage,gate_binding,*predecessor);
  const auto expected_gate_status=scenario==WorkerFlow::OwnerWrongBinding
      ? execution_projection::Grc2GateInitStatusV1::SourceMismatch
      : execution_projection::Grc2GateInitStatusV1::Ready;
  if (!hosted) assert(gate.initialize()==expected_gate_status);
  if (scenario!=WorkerFlow::Manual) {
    if (hosted) {
      auto peer_config=writer_config;
      peer_config.source.partition=8;
      if (hosted_backpressure) peer_config.max_sequence=kHostedPressureQuoteCount;
      auto peer_quote=quote;
      peer_quote.source=peer_config.source;
      unsigned syncs{};
      strategy_sim::StrategyQuoteEventLoopV1 peer(dir/"hosted-peer.gqd",
          peer_config,dir/"reference.grf",
          strategy_sim::DecisionJournalOpenModeV1::CreateNew,reference_cut,2,
          [&](int fd) {
            if (hosted_backpressure || execution_fault || syncs++!=1)
              return ::fsync(fd);
            errno=EIO;
            return -1;
          });
      const HostedStoragePause pause{pause_worker,pause_observed};
      hosted_cross_domain_flow(
          gate,storage,projection,claims,gateway,state,candidate,candidate_c,
          peer,peer_quote,early_producer,execution_fault,
          hosted_backpressure ? &pause : nullptr,
          reconcile_hosted_report ? &delayed_handoff : nullptr);
      if (hosted_backpressure) {
        const strategy_sim::DurableQuoteDecisionV1 reopened(dir/"hosted-peer.gqd",
            peer_config,dir/"reference.grf",
            strategy_sim::DecisionJournalOpenModeV1::RecoverExisting,reference_cut);
        const auto records=reopened.verified_prefix();
        assert(records && records->size()==kHostedPressureQuoteCount);
        for (std::size_t i=0;i<records->size();++i)
          assert((*records)[i].quote.sequence==peer_quote.sequence+i &&
                 (*records)[i].evaluation_time_ns==105+i);
      }
    } else {
      owner_causal_execution_flow(gate,storage,projection,gateway,state,
          candidate,candidate_c,pause_worker,pause_observed,
          pause_ingress_handoff,ingress_handoff_entered,scenario);
    }
    if (live) {
      const strategy_sim::DurableQuoteDecisionV1 locked_writer(
          config.route->decision_path,decision_config,config.route->reference_path,
          strategy_sim::DecisionJournalOpenModeV1::RecoverExisting);
      assert(locked_writer.status()==strategy_sim::DecisionJournalStatusV1::WriterBusy);
      assert(!strategy.stop());
    }
    if (!hosted) {
      storage.stop();
      gateway.stop();
    }
    assert(storage.unresolved().empty());
    if (scenario==WorkerFlow::OwnerHosted ||
        scenario==WorkerFlow::OwnerHostedBackpressure) {
      using execution_projection::CausalSimulationCommandV1;
      assert(candidate_after_restart && candidate_after_restart->decision.intent);
      const std::array commands{
          CausalSimulationCommandV1{{301,1,7,20,1,301,201,1},
              {1,11,*candidate.decision.intent,902,1,802},86,0,31,702,602,4,100},
          CausalSimulationCommandV1{{302,1,7,20,2,302,202,1},
              {2,12,*candidate_c.decision.intent,903,2,803},87,1,31,703,603,4,100},
          CausalSimulationCommandV1{{303,1,7,20,3,303,203,1},
              {3,13,*candidate_after_restart->decision.intent,903,1,804},88,2,31,704,604,4,100}};
      const auto restarted=recover_settlement_snapshot(config,registry,*manifest,2,commands);
      assert(restarted && restarted->source_cut().sequence==2 &&
             restarted->fills().size()==1 &&
             restarted->fills().front().report.execution_id==602);
    }
    const bool recovered=scenario==WorkerFlow::OwnerRecovery ||
                         scenario==WorkerFlow::OwnerLiveRecovery;
    std::uint64_t historical_bytes{};
    std::uint64_t expected_ready_offset{};
    RetainedRouteTiming retained_timing;
    if (retained_continuation) {
      constexpr std::size_t active_segment_frames=4;
      const bool rotate_during_claim=rotation==RetainedRotation::Unknown ||
                                     rotation==RetainedRotation::CrashBeforeGateway;
      const auto path=config.route->gro2_path;
      if (history_pairs && *history_pairs)
        seed_terminal_routes(path,*history_pairs,std::ios::app);
      std::optional<ems::Gro2WriterRetirementV1> retired;
      std::optional<ems::Gro2RecordV1> seed;
      {
        ems::Gro2WalV1 writer(path,ems::Gro2WalOpenModeV1::RecoverExisting);
        seed=writer.ready(86);
        assert(seed);
        const auto prefix=ems::publish_gro2_prefix_checkpoint_v1(
            dir/"worker-retained.g2p",writer);
        assert(prefix);
        historical_bytes=prefix->cut.byte_cut;
        if (measure_retained_route) {
          assert(history_pairs &&
                 historical_bytes==(2+2*(*history_pairs))*ems::Gro2FrameV1{}.size());
        }
        const auto archive=ems::publish_gro2_segment_archive_v1(
            dir/"worker-sealed",archive_segment_frames,*prefix,writer);
        assert(archive);
        const auto segment_bytes=archive_segment_frames*ems::Gro2FrameV1{}.size();
        assert(archive->segments.size()==1+(historical_bytes-1)/segment_bytes);
        if (measure_retained_route) {
          retained_timing.retained_history_bytes=historical_bytes;
          retained_timing.retained_archive_segments=archive->segments.size();
        }
        const auto tail=dir/"worker-frozen.gro2";
        const auto split=archive_segment_frames==active_segment_frames ?
            ems::publish_gro2_split_snapshot_v1(tail,*archive,writer) :
            ems::publish_gro2_split_snapshot_v1(tail,*archive,writer,active_segment_frames);
        assert(split);
        retired=ems::retire_gro2_writer_v1(*split,writer);
        assert(retired);
      }
      ems::Gro2ContinuationChainV1 chain{*retired,{}};
      const auto generation_path=dir/"worker-retained.g2m";
      std::optional<ems::Gro2ContinuationCutStoreReceiptV1> previous;
      {
        ems::Gro2WalV1 original(chain,ems::Gro2WalOpenModeV1::CreateNew);
        previous=ems::publish_gro2_continuation_cut_store_v1(
            ems::gro2_manifest_cut_path_v1(generation_path,0),original);
        assert(previous);
      }
      const auto generations=ems::publish_gro2_continuation_manifest_v1(
          generation_path,*retired,*previous);
      assert(generations);
      {
        ems::Gro2ContinuationCutStoreV1 store(*previous);
        const auto latest=store.latest();
        assert(latest);
        ems::Gro2WalV1 original(ems::Gro2ContinuationWriterV1{*retired,*latest,
            [&](const ems::Gro2ContinuationCutV1& cut) { return store.retain(cut); }});
        for (std::uint64_t id=100'000;id<100'002;++id) {
          seed->fields[0]=id;
          seed->fields[10]=id;
          assert(original.append_ready(*seed)==ems::Gro2ReadyStatusV1::Appended);
          if (!rotate_during_claim || id==100'000)
            assert(original.append_unknown(id)==ems::Gro2UnknownStatusV1::Appended);
        }
        if (rotation!=RetainedRotation::Ready && !rotate_during_claim) {
          const auto sealed=ems::seal_gro2_continuation_v1(store,original);
          assert(sealed);
          chain.sealed.push_back(*sealed);
        }
      }
      const auto cut_path=ems::gro2_manifest_cut_path_v1(generation_path,1);
      if (rotation==RetainedRotation::Manual || rotation==RetainedRotation::Staged) {
        std::optional<ems::Gro2ContinuationCutStoreReceiptV1> cut;
        {
          ems::Gro2WalV1 active(chain,ems::Gro2WalOpenModeV1::CreateNew);
          cut=ems::publish_gro2_continuation_cut_store_v1(cut_path,active);
          assert(cut && cut->initial.logical_base==historical_bytes+4*ems::Gro2FrameV1{}.size());
        }
        if (rotation==RetainedRotation::Manual) {
          ems::Gro2ContinuationManifestV1 publication(*generations,*retired);
          assert(publication.advance(chain.sealed.back(),*cut));
        }
      }
      const auto before_switch=rotate_during_claim ? 3U : 4U;
      expected_ready_offset=historical_bytes+before_switch*ems::Gro2FrameV1{}.size();
      config.route->continuation=execution_projection::PartitionRouteContinuationV1{
          *retired,{}, {},*generations};
      if (rotation==RetainedRotation::Staged) {
        const auto complete_size=std::filesystem::file_size(cut_path);
        {
          std::ofstream torn(cut_path,std::ios::app|std::ios::binary);
          torn.put('!');
          assert(torn);
        }
        auto bad=config;
        bad.mode=execution_projection::PartitionStorageOpenModeV1::RecoverExisting;
        execution_projection::AsyncPartitionStorageOwnerV1 refused(bad,registry,*manifest);
        assert(refused.start()==
               execution_projection::PartitionStorageStartStatusV1::RouteUnavailable);
        refused.stop();
        {
          ems::Gro2ContinuationManifestV1 publication(*generations,*retired);
          const auto still_sealed=publication.latest();
          assert(still_sealed && still_sealed->chain.sealed.empty() &&
                 std::filesystem::file_size(cut_path)==complete_size+1);
        }
        // Repair only the injected test fixture before testing complete staging.
        std::filesystem::resize_file(cut_path,complete_size);
      }
      if (!live && rotation==RetainedRotation::Manual) {
        const auto hidden=dir/"worker-retained.displaced.g2c";
        std::filesystem::rename(cut_path,hidden);
        auto bad=config;
        bad.mode=execution_projection::PartitionStorageOpenModeV1::RecoverExisting;
        execution_projection::AsyncPartitionStorageOwnerV1 refused(bad,registry,*manifest);
        assert(refused.start()==
               execution_projection::PartitionStorageStartStatusV1::RouteUnavailable);
        refused.stop();
        std::filesystem::rename(hidden,cut_path);
        assert(!recover_settlement_snapshot(config,registry,*manifest,2,{},2,4,false,cut_path));
        assert(!recover_settlement_snapshot(config,registry,*manifest,2,{},2,4,false,
                                             generation_path));
      }
    }
    if (resume_live) {
      using strategy_sim::DecisionJournalOpenModeV1;
      using strategy_sim::StrategyQuoteStartStatusV1;
      using settlement::CausalSettlementInboxSourceV1;
      using settlement::DurableSettlementInboxV1;
      using settlement::SettlementInboxOpenModeV1;
      using settlement::SettlementInboxStatusV1;
      const CausalSettlementInboxSourceV1 inbox_source{stream,source_file};
      const auto inbox_path=dir/"causal-live-restart.gsi";
      if (verify_settlement) {
        auto historical=config;
        historical.route->live_candidate_bytes=0;
        historical.route->approved_rollout.reset();
        const auto original=recover_settlement_snapshot(historical,registry,*manifest,
            candidate_mode==CandidateMode::LiveFullExecutionCapacity ? 1 : 2);
        assert(original && original->source_cut().sequence==2 && original->fills().size()==1);
        DurableSettlementInboxV1 inbox(inbox_path,18,inbox_source,
            SettlementInboxOpenModeV1::CreateNew);
        const auto committed=inbox.deliver(*original);
        assert(committed.status==SettlementInboxStatusV1::Committed &&
               committed.source_cut==original->source_cut());
      }
      strategy_sim::StrategyQuoteEventLoopV1 restarted(
          config.route->decision_path,decision_config,config.route->reference_path,
          DecisionJournalOpenModeV1::RecoverExisting,reference_cut,2);
      const auto rollback_approval_path=dir/"approved-rollback.gra";
      if (initial_approval) {
        {
          strategy_sim::DurableRolloutPolicyV1 ledger(initial_approval->path,rollout_scope,
              strategy_sim::RolloutLedgerOpenModeV1::RecoverExisting,initial_approval);
          config.route->approved_rollout=approve_rollout_stage(ledger,rollback_approval_path,
              {3,3,strategy_sim::RolloutStageV1::BuiltinRollback,
               rollout_cohort,rollout_digest});
        }
        assert(restarted.configure_rollout(
            {rollback_approval_path,rollout_artifacts->plugin,rollout_artifacts->helper}));
      }
      assert(restarted.enable_recovered_history(4096));
      assert(restarted.enable_fresh_candidates(4096));
      assert(restarted.start()==StrategyQuoteStartStatusV1::Ready &&
             restarted.bind_owner() && restarted.bind_producer());
      config.route->recovered_history=restarted.recovered_history_proof();
      assert(config.route->recovered_history && restarted.recovered_prefix().size()==2);
      if (initial_approval) {
        auto stale=config;
        stale.mode=execution_projection::PartitionStorageOpenModeV1::RecoverExisting;
        stale.route->approved_rollout=initial_approval;
        const auto causal_bytes=std::filesystem::file_size(config.grc2_path);
        execution_projection::AsyncPartitionStorageOwnerV1 rejected(stale,registry,*manifest);
        assert(rejected.start()==execution_projection::PartitionStorageStartStatusV1::InvalidConfig &&
               rejected.recovered_grc2().empty() &&
               std::filesystem::file_size(config.grc2_path)==causal_bytes);
      }
      const strategy_sim::DurableQuoteDecisionV1 locked_writer(
          config.route->decision_path,decision_config,config.route->reference_path,
          DecisionJournalOpenModeV1::RecoverExisting);
      assert(locked_writer.status()==strategy_sim::DecisionJournalStatusV1::WriterBusy);
      std::optional<DurableSettlementInboxV1> reopened;
      if (verify_settlement) reopened.emplace(inbox_path,18,inbox_source);
      const bool interrupted_intent=candidate_mode==CandidateMode::LiveInterruptedFillIntent;
      const bool interrupted_fill=interrupted_intent ||
          candidate_mode==CandidateMode::LiveInterruptedDurableFill;
      const bool missing_hold=candidate_mode==CandidateMode::LiveMissingFillHold;
      const bool corrected_fill=candidate_mode==CandidateMode::LiveDurableFill;
      const bool revoked_fill=candidate_mode==CandidateMode::LiveRevokedFill;
      const bool exhausted=candidate_mode==CandidateMode::LiveFullExecutionCapacity;
      const bool durable_fill=corrected_fill || interrupted_fill || missing_hold || revoked_fill ||
          exhausted;
      const auto fill_fixture=exhausted ? DurableFillFixture::Capacity :
          revoked_fill ? DurableFillFixture::Revoke :
          missing_hold ? DurableFillFixture::MissingHold :
          interrupted_intent ? DurableFillFixture::InterruptIntent :
          interrupted_fill ? DurableFillFixture::Interrupt : DurableFillFixture::Complete;
      const auto restored=resume_causal_execution_flow(config,registry,*manifest,candidate,
          *candidate_c.decision.intent,[&] {
            const auto fresh=record_candidate(restarted,third_quote,107);
            if (initial_approval)
              assert(fresh.rollout_status==strategy_sim::StrategyQuoteRolloutStatusV1::Builtin &&
                     fresh.rollout_generation==3 &&
                     fresh.fresh_candidate->receipt.matches_rollout(&*config.route->approved_rollout) &&
                     !fresh.fresh_candidate->receipt.matches_rollout(&*initial_approval));
            return fresh;
          },replace_at_activation,reopened ? &*reopened : nullptr,
          durable_fill ? &config.make_recovered_evidence_verifiers : nullptr,
          fill_fixture,revoke_frozen_correction);
      assert(!restarted.stop());
      assert(!config.route->recovered_history->writer_active());
      if (revoke_frozen_correction) {
        assert(restored && restored->source_cut().sequence==2);
        std::filesystem::remove_all(dir);
        return;
      }
      if (corrected_fill &&
          (std::getenv("GTRADER_TRACE_DURABLE_RISK") || measure_risk_owner_latency())) {
        assert(restored && restored->source_cut().sequence==2);
        reopened.reset();
        std::filesystem::remove_all(dir);
        return;
      }
      if (missing_hold || exhausted) {
        assert(restored && restored->source_cut().sequence==2);
        reopened.reset();
        std::filesystem::remove_all(dir);
        return;
      }
      if (verify_settlement) {
        assert(restored && reopened->latest_lines()->size()==1);
        strategy_sim::StrategyQuoteEventLoopV1 recapturing(
            config.route->decision_path,decision_config,config.route->reference_path,
            DecisionJournalOpenModeV1::RecoverExisting,reference_cut,2);
        if (rollout_artifacts) {
          assert(recapturing.enable_fresh_candidates(4096));
          assert(recapturing.configure_rollout(
              {rollback_approval_path,rollout_artifacts->plugin,rollout_artifacts->helper}));
        }
        assert(recapturing.enable_recovered_history(4096) &&
               recapturing.start()==StrategyQuoteStartStatusV1::Ready);
        config.route->recovered_history=recapturing.recovered_history_proof();
        assert(config.route->recovered_history && recapturing.recovered_prefix().size()==3);
        if (durable_fill) {
          auto missing=config;
          missing.mode=execution_projection::PartitionStorageOpenModeV1::RecoverExisting;
          missing.make_recovered_evidence_verifiers={};
          execution_projection::AsyncPartitionStorageOwnerV1 refused(
              missing,registry,*manifest);
          assert(refused.start()==execution_projection::PartitionStorageStartStatusV1::SourceUnavailable);
          refused.stop();
        }
        if (interrupted_intent) {
          const auto path=trading_sim::grc2_source_witness_path_v1(config.grc1_path);
          const auto ingress_size=std::filesystem::file_size(config.ingress_path);
          auto corrupt=config;
          corrupt.mode=execution_projection::PartitionStorageOpenModeV1::RecoverExisting;
          // Flip a byte inside the last record's canonical report.
          with_in_place_change(path,std::filesystem::file_size(path)-32,false,[&] {
            execution_projection::AsyncPartitionStorageOwnerV1 refused(
                corrupt,registry,*manifest);
            assert(refused.start()==
                   execution_projection::PartitionStorageStartStatusV1::SourceUnavailable);
            refused.stop();
            assert(std::filesystem::file_size(config.ingress_path)==ingress_size);
          });
        }
        const auto next=recover_settlement_snapshot(config,registry,*manifest);
        assert(next && next->source_cut().sequence==(corrected_fill ? 4 : 3) &&
               next->fills().size()==2 &&
               next->fills()[1].route.gro2.ready.version==ems::kGro2LiveProofVersion &&
               next->positions().size()==1 &&
               next->positions().front().lots==(corrected_fill ? 5 : 8));
        if (corrected_fill)
          assert(next->corrections().size()==1 &&
                 next->corrections().front().event().target.execution_id==604);
        const auto advanced=reopened->deliver(*next);
        assert(advanced.status==SettlementInboxStatusV1::Committed &&
               advanced.source_cut==next->source_cut());
        const auto lines=reopened->latest_lines();
        assert(lines && lines->size()==2 && lines->front().original.execution_id==602 &&
               lines->back().original.execution_id==604 &&
               lines->back().effective_lots==(corrected_fill ? 1 : 4));
        assert(!recapturing.stop());
        if (interrupted_fill) {
          trading_sim::Grc2SourceWitnessV1 witness(
              trading_sim::grc2_source_witness_path_v1(config.grc1_path),binding,
              trading_sim::Grc2SourceWitnessOpenModeV1::RecoverExisting);
          assert(witness.high_water()->sequence==3 && !witness.pending_fill());
          oms::DurableReservationLedger oms(dir/"live-fill.omj",
              oms::DurableReservationOpenMode::RecoverExisting);
          assert(oms.command_matches_external_fill(1,914,7,31,804,604,4)==true);
        }
        reopened.reset();
        DurableSettlementInboxV1 final_inbox(inbox_path,18,inbox_source);
        const auto replay=final_inbox.deliver(*next);
        assert(replay.status==SettlementInboxStatusV1::Replay &&
               replay.source_cut==next->source_cut() && final_inbox.latest_lines()->size()==2);
      }
    } else if (recovered) {
      if (rotation==RetainedRotation::CrashBeforeGateway) {
        assert(retained_continuation && candidate_after_restart &&
               candidate_after_restart->decision.intent);
        const execution_projection::CausalSimulationCommandV1 next{{303,1,7,20,3,303,203,1},
            {3,13,*candidate_after_restart->decision.intent,903,1,804},88,2,31,704,604,4,100};
        verify_retained_worker_crash_before_gateway(config,registry,*manifest,next,expected_ready_offset);
        std::filesystem::remove_all(dir);
        return;
      }
      const auto first=resume_causal_execution_flow(config,registry,*manifest,candidate,
          *candidate_c.decision.intent,[&] { return *candidate_after_restart; },
          false,nullptr,nullptr,DurableFillFixture::Complete,false,
          measure_retained_route ? &retained_timing : nullptr);
      const auto second=recover_settlement_snapshot(config,registry,*manifest);
      assert(first && second && second->fills().size()==2 && second->source_cut().sequence==3);
      if (retained_continuation) {
        const auto& old=second->fills().front().route.gro2;
        const auto& appended=second->fills().back().route.gro2;
        assert(std::filesystem::file_size(config.route->gro2_path)==historical_bytes &&
               old.unknown_offset<historical_bytes &&
               appended.ready_offset==expected_ready_offset &&
               appended.path==old.path && appended.inode==old.inode &&
               appended.device==old.device);
      }
      causal_settlement_delivery(dir,*first,*second);
    }
    if (scenario==WorkerFlow::OwnerLive && verify_settlement) {
      config.route->live_candidate_bytes=0;
      const auto batch=recover_settlement_snapshot(config,registry,*manifest);
      assert(batch && batch->fills().size()==1 && batch->source_cut().sequence==2 &&
             batch->positions().size()==1 && batch->positions().front().lots==4);
      const auto& fill=batch->fills().front();
      assert(fill.route.gro2.ready.version==ems::kGro2LiveProofVersion &&
             fill.route.gro2.unknown.version==ems::kGro2LiveProofVersion &&
             fill.route.decision.intent.intent_id==candidate.decision.intent->intent_id);
      using namespace settlement;
      const CausalSettlementInboxSourceV1 source{stream,source_file};
      const auto inbox_path=dir/"causal-live.gsi";
      {
        DurableSettlementInboxV1 inbox(inbox_path,18,source,
            SettlementInboxOpenModeV1::CreateNew);
        const auto committed=inbox.deliver(*batch);
        assert(committed.status==SettlementInboxStatusV1::Committed &&
               committed.source_cut==batch->source_cut());
        assert(inbox.deliver(*batch).status==SettlementInboxStatusV1::Replay);
      }
      const auto recaptured=recover_settlement_snapshot(config,registry,*manifest);
      assert(recaptured && recaptured->source_cut()==batch->source_cut());
      DurableSettlementInboxV1 reopened(inbox_path,18,source);
      const auto replay=reopened.deliver(*recaptured);
      assert(replay.status==SettlementInboxStatusV1::Replay &&
             replay.source_cut==batch->source_cut() &&
             reopened.latest_lines()->size()==1 &&
             reopened.latest_lines()->front().original.execution_id==602);
    }
    if (execution_fault) {
      using execution_projection::CausalSimulationCommandV1;
      assert(candidate_after_restart && candidate_after_restart->decision.intent);
      const std::array retry{
          CausalSimulationCommandV1{{301,1,7,20,1,301,201,1},
              {1,11,*candidate.decision.intent,902,1,802},86,0,31,702,602,4,100}};
      const auto pre_report=recover_settlement_snapshot(config,registry,*manifest,2,
          retry,1,0,false,{},RestartCommandCut::BothCompleted,delayed_handoff);
      assert(pre_report && pre_report->source_cut().sequence==1 &&
             pre_report->fills().empty());
      if (reconcile_hosted_report) {
        const auto replayed_report=recover_settlement_snapshot(
            config,registry,*manifest,2,{},2,4,false,{},RestartCommandCut::BothCompleted,
            {},4,0);
        assert(replayed_report && replayed_report->source_cut().sequence==2 &&
               replayed_report->fills().size()==1 &&
               replayed_report->fills().front().report.execution_id==602);
      }
    }
    const execution::ExecutionIngressJournal reopened(ingress_path,stream,{},
        execution::IngressOpenMode::RecoverExisting,source_file);
    const bool hosted_success=hosted && !early_producer && !execution_fault;
    const bool success=hosted_success || scenario==WorkerFlow::OwnerSuccess ||
                       scenario==WorkerFlow::OwnerBatched ||
                       scenario==WorkerFlow::OwnerLive || resume_live || recovered;
    const bool recovered_report=reconcile_hosted_report;
    const bool ingress_committed=success || recovered_report ||
        scenario==WorkerFlow::OwnerRevokedHandoff;
    const bool resumed=recovered || hosted_success;
    const bool never_started=scenario==WorkerFlow::OwnerWrongBinding ||
                             scenario==WorkerFlow::OwnerWrongLiveScope;
    const auto expected_sequence=scenario==WorkerFlow::OwnerBatched ? 3U :
                                 candidate_mode==CandidateMode::LiveDurableFill ? 4U :
                                 scenario==WorkerFlow::OwnerRevokedHandoff ? 2U :
                                 never_started ? 0U :
                                 resumed ? 3U :
                                 recovered_report ? 2U : success ? 2U : 1U;
    assert(reopened.healthy() &&
           reopened.last_durable_sequence()==expected_sequence &&
           reopened.ledger().snapshot().size()==
               (resumed ? 2U : scenario==WorkerFlow::OwnerBatched ? 2U :
                ingress_committed ? 1U : 0U));
    std::optional<ems::Gro2WalV1> routes;
    if (const auto& retained=config.route->continuation) {
      ems::Gro2ContinuationManifestV1 publication(*retained->manifest,retained->retirement);
      const auto selected=publication.latest();
      assert(selected && (scenario==WorkerFlow::OwnerBatched ||
                          selected->chain.sealed.size()==1));
      ems::Gro2ContinuationCutStoreV1 store(selected->store);
      const auto latest=store.latest();
      const auto active_frames=rotation==RetainedRotation::Unknown ? 1U : 2U;
      assert(latest && latest->active.byte_cut==active_frames*ems::Gro2FrameV1{}.size());
      routes.emplace(selected->chain,*latest);
    } else {
      routes.emplace(config.route->gro2_path,ems::Gro2WalOpenModeV1::RecoverExisting);
    }
    assert(routes->healthy() &&
           routes->ready(86).has_value()==ingress_committed &&
           (routes->unknown(86)==true)==ingress_committed);
    if (scenario==WorkerFlow::OwnerBatched)
      assert(routes->ready(87) && routes->unknown(87)==true);
    if (scenario==WorkerFlow::OwnerLive || resume_live)
      assert(routes->ready(86)->version==ems::kGro2LiveProofVersion);
    if (resume_live && recovered) assert(routes->ready(88)->version==ems::kGro2LiveProofVersion);
    if (retained_continuation) {
      const auto old=routes->capture_unknown(86);
      const auto appended=routes->capture_unknown(88);
      assert(old && appended && old->unknown_offset<historical_bytes &&
             appended->ready_offset==expected_ready_offset && appended->path==old->path &&
             appended->inode==old->inode && appended->device==old->device);
      if (history_pairs && *history_pairs) {
        const auto first=routes->capture_unknown(kFirstSeededRoute);
        const auto seed_bytes=2*(*history_pairs)*ems::Gro2FrameV1{}.size();
        assert(first && first->ready_offset==historical_bytes-seed_bytes &&
               first->unknown_offset==first->ready_offset+ems::Gro2FrameV1{}.size());
      }
    }
    assert((scenario==WorkerFlow::OwnerBatched || !routes->ready(87)) &&
           routes->ready(88).has_value()==resumed &&
           (routes->unknown(88)==true)==resumed);
    if (measure_retained_route) {
      assert(retained_continuation && history_pairs);
      retained_timing.report(*history_pairs,archive_segment_frames);
    }
    std::filesystem::remove_all(dir);
    return;
  }
  const runtime::EventEnvelopeV1 classified{701,1,7,90,1,86,0,1};
  assert(storage.try_submit_non_economic(classified)==
         execution_projection::PartitionStorageSubmitStatusV1::Accepted);
  const auto classified_done=wait_for<
      execution_projection::PartitionStorageCompletionV1>(
          [&] { return storage.try_poll(); });
  assert(classified_done && classified_done->status==
         execution_projection::PartitionStorageCompletionStatusV1::IngressNoEconomic &&
         classified_done->resolved);
  const auto projection_start=std::chrono::steady_clock::now();
  const auto first=[&] {
    TraceHotWindow trace(TraceWindowKind::ClassifiedProjection);
    return projection.apply(*classified_done->resolved);
  }();
  const auto projection_end=std::chrono::steady_clock::now();
  assert(first.status==
         execution_projection::ApplyIngressStatusV1::ClassifiedNoEconomic &&
         first.cut && first.cut->source.prefix.sequence==1);
  const trading_sim::RiskOmsCommandV1 command{
      1,11,*candidate.decision.intent,902,1,802};
  const auto grc2_submit_start=std::chrono::steady_clock::now();
  const auto submitted=[&] {
    TraceHotWindow trace(TraceWindowKind::Grc2Submit);
    return gate.submit(command,*first.cut);
  }();
  const auto grc2_submit_end=std::chrono::steady_clock::now();
  assert(submitted.status==
         execution_projection::Grc2GateSubmitStatusV1::TransportAccepted);
  const auto durable=wait_for<
      execution_projection::PartitionStorageCompletionV1>(
          [&] { return storage.try_poll(); });
  assert(durable && durable->status==
         execution_projection::PartitionStorageCompletionStatusV1::CausalDurable);
  const auto grc2_completion_start=std::chrono::steady_clock::now();
  const auto admitted=[&] {
    TraceHotWindow trace(TraceWindowKind::Grc2Completion);
    return gate.on_completion(*durable);
  }();
  const auto grc2_completion_end=std::chrono::steady_clock::now();
  assert(admitted.status==
         execution_projection::Grc2GateCompletionStatusV1::BusinessApplied &&
         admitted.route_permit && state.reserved_lots({1,10,99})==4);
  if (live) {
    using Submit=execution_projection::PartitionStorageSubmitStatusV1;
    using Completion=execution_projection::PartitionStorageCompletionV1;
    using Status=execution_projection::PartitionStorageCompletionStatusV1;
    if (fenced_mode) {
      assert(storage.try_submit_fenced_common_plugin_route_ready(86,
          *admitted.route_permit,2,31)==Submit::Accepted);
      const auto ready=wait_for<Completion>([&] { return storage.try_poll(); });
      assert(ready && ready->status==Status::RouteReady);
      const auto saved=config.route->common_path.string()+".fenced-saved";
      std::filesystem::rename(config.route->common_path,saved);
      assert(std::filesystem::copy_file(saved,config.route->common_path));
      assert(storage.try_submit_route_claim(86,*admitted.route_permit,
          2,31)==Submit::Accepted);
      const auto replaced=wait_for<Completion>([&] { return storage.try_poll(); });
      assert(replaced && replaced->status==Status::RouteUnavailable &&
          claims.pending()==0 && !gateway.try_poll());
      std::filesystem::remove(config.route->common_path);
      std::filesystem::rename(saved,config.route->common_path);
      assert(storage.try_submit_route_claim(86,*admitted.route_permit,
          2,31)==Submit::Accepted);
      const auto claimed=wait_for<Completion>([&] { return storage.try_poll(); });
      assert(claimed && claimed->status==Status::RouteClaimed);
      const auto routed=wait_for<gateway_sim::AsyncGatewayResponseV1>(
          [&] { return gateway.try_poll(); });
      assert(routed && routed->plan.plan_id==86);
      const auto fill=gateway_sim::SimulatedGatewayV1::fill(
          routed->plan,stream,2,702,602,31,successive ? 2 : 4,100);
      assert(fill && storage.try_submit_trade(*fill)==Submit::Accepted);
      const auto classified=wait_for<Completion>([&] { return storage.try_poll(); });
      assert(classified && classified->status==Status::IngressApplied &&
          classified->resolved);
      const auto applied=projection.apply(*classified->resolved);
      assert(applied.status==execution_projection::ApplyIngressStatusV1::Applied &&
          state.position_lots(1,10,99)==4 &&
          state.reserved_lots({1,10,99})==0);
      storage.stop();
      gateway.stop();
      assert(!strategy.stop());
      const ems::Gro2WalV1 wal(config.route->gro2_path,
          ems::Gro2WalOpenModeV1::RecoverExisting);
      assert(wal.healthy() && wal.ready(86) &&
          wal.ready(86)->version==ems::kGro2CommonPluginProofVersion &&
          wal.unknown(86)==true);
      std::filesystem::remove_all(dir);
      return;
    }
    if (common_mode) {
      const auto& common=*candidate.common_candidate;
      assert(storage.try_submit_common_plugin_route_ready(86,
          *admitted.route_permit,0,31,common.receipt,
          common.raw_record)==Submit::Invalid);
      assert(storage.try_submit_common_plugin_route_ready(86,
          *admitted.route_permit,common.qd_index-1,31,common.receipt,
          common.raw_record)==Submit::Accepted);
      const auto ready=wait_for<Completion>([&] { return storage.try_poll(); });
      assert(ready && ready->status==Status::RouteReady);
      const auto saved=config.route->common_path.string()+".saved";
      std::filesystem::rename(config.route->common_path,saved);
      assert(std::filesystem::copy_file(saved,config.route->common_path));
      assert(storage.try_submit_route_claim(86,*admitted.route_permit,
          common.qd_index-1,31)==Submit::Accepted);
      const auto replaced=wait_for<Completion>([&] { return storage.try_poll(); });
      assert(replaced && replaced->status==Status::RouteUnavailable &&
          claims.pending()==0 && !gateway.try_poll());
      std::filesystem::remove(config.route->common_path);
      std::filesystem::rename(saved,config.route->common_path);
      assert(storage.try_submit_route_claim(86,*admitted.route_permit,
          common.qd_index-1,31)==Submit::Accepted);
      const auto claimed=wait_for<Completion>([&] { return storage.try_poll(); });
      assert(claimed && claimed->status==Status::RouteClaimed);
      const auto routed=wait_for<gateway_sim::AsyncGatewayResponseV1>(
          [&] { return gateway.try_poll(); });
      assert(routed && routed->plan.plan_id==86 &&
          routed->plan.expected_venue_session_id==31);
      const auto fill=gateway_sim::SimulatedGatewayV1::fill(
          routed->plan,stream,2,702,602,31,successive ? 2 : 4,100);
      assert(fill && storage.try_submit_trade(*fill)==Submit::Accepted);
      const auto classified=wait_for<Completion>([&] { return storage.try_poll(); });
      assert(classified && classified->status==Status::IngressApplied &&
          classified->resolved);
      const auto applied=projection.apply(*classified->resolved);
      assert(applied.status==execution_projection::ApplyIngressStatusV1::Applied &&
          state.position_lots(1,10,99)==4 &&
          state.reserved_lots({1,10,99})==0);
      storage.stop();
      gateway.stop();
      assert(!strategy.stop());
      const ems::Gro2WalV1 wal(config.route->gro2_path,
          ems::Gro2WalOpenModeV1::RecoverExisting);
      assert(wal.healthy() && wal.ready(86) &&
          wal.ready(86)->version==ems::kGro2CommonPluginProofVersion &&
          wal.ready(86)->fields[47]==common.receipt.fingerprint() &&
          wal.unknown(86)==true);
      std::filesystem::remove_all(dir);
      return;
    }
    if (promoted_mode) {
      const auto& promoted=*candidate.promoted_candidate;
      assert(promoted.raw_record);
      assert(storage.try_submit_promoted_route_ready(86,
          *admitted.route_permit,0,31,promoted.receipt,
          *promoted.raw_record)==Submit::Invalid);
      owner_allocations=0;
      count_owner_allocations=true;
      const auto submitted=storage.try_submit_promoted_route_ready(86,
          *admitted.route_permit,promoted.qd_index-1,31,
          promoted.receipt,*promoted.raw_record);
      count_owner_allocations=false;
      assert(submitted==Submit::Accepted && owner_allocations==0);
      const auto ready=wait_for<Completion>([&] { return storage.try_poll(); });
      assert(ready && ready->status==Status::RouteReady);
      const auto original_promotion=config.route->promotion_path.string()+".saved";
      std::filesystem::rename(config.route->promotion_path,original_promotion);
      assert(std::filesystem::copy_file(original_promotion,
                                        config.route->promotion_path));
      assert(storage.try_submit_route_claim(86,*admitted.route_permit,
          promoted.qd_index-1,31)==Submit::Accepted);
      const auto replaced=wait_for<Completion>([&] { return storage.try_poll(); });
      assert(replaced && replaced->status==Status::RouteUnavailable &&
             claims.pending()==0 && !gateway.try_poll());
      std::filesystem::remove(config.route->promotion_path);
      std::filesystem::rename(original_promotion,config.route->promotion_path);
      assert(storage.try_submit_route_claim(86,*admitted.route_permit,
          promoted.qd_index-1,31)==Submit::Accepted);
      const auto claimed=wait_for<Completion>([&] { return storage.try_poll(); });
      assert(claimed && claimed->status==Status::RouteClaimed);
      const auto routed=wait_for<gateway_sim::AsyncGatewayResponseV1>(
          [&] { return gateway.try_poll(); });
      assert(routed && routed->plan.plan_id==86 &&
             routed->plan.expected_venue_session_id==31);
      const auto fill=gateway_sim::SimulatedGatewayV1::fill(
          routed->plan,stream,2,702,602,31,successive ? 2 : 4,100);
      if (candidate_mode==CandidateMode::PromotedIngressTamper ||
          candidate_mode==CandidateMode::PromotedWrongSession ||
          candidate_mode==CandidateMode::PromotedOverLimit) {
        if (candidate_mode==CandidateMode::PromotedIngressTamper) {
          const auto replacement=dir/"replaced-promotion.gqp";
          assert(std::filesystem::copy_file(config.route->promotion_path,replacement));
          std::filesystem::rename(replacement,config.route->promotion_path);
        }
        assert(fill);
        auto rejected_fill=*fill;
        if (candidate_mode==CandidateMode::PromotedWrongSession)
          ++rejected_fill.venue_session_id;
        if (candidate_mode==CandidateMode::PromotedOverLimit) {
          assert(routed->plan.side==contracts::Side::Buy && routed->plan.limit_price_ticks==100);
          rejected_fill.price_ticks=101;
        }
        assert(storage.try_submit_trade(rejected_fill)==Submit::Accepted);
        const auto rejected=wait_for<Completion>([&] { return storage.try_poll(); });
        assert(rejected && rejected->status==Status::Unavailable &&
               rejected->ingress && !rejected->resolved &&
               rejected->ingress->status==
                   execution::AsyncIngressCompletionStatusV1::RawDurableUnclassified &&
               state.position_lots(1,10,99)==0 &&
               state.reserved_lots({1,10,99})==4);
        storage.stop();
        gateway.stop();
        assert(!strategy.stop());
        if (candidate_mode==CandidateMode::PromotedOverLimit) {
          execution::ExecutionIngressJournal reopened(ingress_path,stream,{},
              execution::IngressOpenMode::RecoverExisting,source_file);
          const auto raw=reopened.unclassified_raw_report();
          assert(raw && raw->price_ticks==101 && raw->execution_id==602 &&
                 raw->envelope.correlation_id==86 && !reopened.validated_complete_prefix_cut() &&
                 reopened.recovery_status()==execution::JournalRecoveryStatus::UnclassifiedRaw &&
                 reopened.ledger().snapshot().empty() && !rejected->ingress->cut &&
                 rejected->ingress->result.ack==execution::AckLevel::DurableCommitted);
        }
        std::filesystem::remove_all(dir);
        return;
      }
      assert(fill && storage.try_submit_trade(*fill)==Submit::Accepted);
      const auto classified=wait_for<Completion>([&] { return storage.try_poll(); });
      assert(classified && classified->status==Status::IngressApplied &&
             classified->resolved);
      const auto applied=projection.apply(*classified->resolved);
      assert(applied.status==execution_projection::ApplyIngressStatusV1::Applied &&
             state.position_lots(1,10,99)==fill->quantity_lots &&
             state.reserved_lots({1,10,99})==4-fill->quantity_lots);
      const auto second_fill=gateway_sim::SimulatedGatewayV1::fill(
          routed->plan,stream,3,706,606,31,2,100);
      if (successive) {
        assert(second_fill && storage.try_submit_trade(*second_fill)==Submit::Accepted);
        const auto next=wait_for<Completion>([&] { return storage.try_poll(); });
        assert(next && next->resolved &&
               projection.apply(*next->resolved).status==
                   execution_projection::ApplyIngressStatusV1::Applied);
      }
      storage.stop();
      gateway.stop();
      assert(!strategy.stop());
      {
        const ems::Gro2WalV1 wal(config.route->gro2_path,
                                ems::Gro2WalOpenModeV1::RecoverExisting);
        assert(wal.healthy() && wal.ready(86) &&
               wal.ready(86)->version==ems::kGro2PromotedProofVersion &&
               wal.ready(86)->fields[47]==promoted.receipt.fingerprint() &&
               wal.unknown(86)==true);
      }
      execution::ExecutionCorrectionV2 correction{
          703,stream.tenant_id,fill->venue_id,stream.producer_id,stream.epoch,
          successive ? 4U : 3U,901,fill->envelope.event_id,
          {stream.tenant_id,fill->venue_id,fill->venue_session_id,fill->execution_id},
          0,1,execution::CorrectionKindV2::Reverse,
          {stream.tenant_id,stream.producer_id,stream.partition_key,stream.epoch,703},
          {stream.tenant_id,stream.producer_id,stream.partition_key,stream.epoch,
           fill->envelope.event_id},{}};
      const std::int64_t replacement_price=99;
      const std::uint64_t corrected_lots=replace_correction ? 2 : 0;
      if (replace_correction) {
        correction.kind=execution::CorrectionKindV2::Replace;
        correction.replacement=contracts::ReplacementTradeV2{
            fill->account_id,fill->instrument_id,fill->side,fill->order_id,
            fill->order_revision,corrected_lots,replacement_price};
      }
      auto second_correction=correction;
      if (successive) {
        second_correction.source_event_id=707;
        second_correction.source_key.event_id=707;
        second_correction.producer_sequence=restart_between_corrections ? 5 : 6;
        second_correction.correction_id=903;
        second_correction.target_source_event_id=second_fill->envelope.event_id;
        second_correction.target_source_key.event_id=second_fill->envelope.event_id;
        second_correction.target.execution_id=second_fill->execution_id;
        second_correction.kind=execution::CorrectionKindV2::Replace;
        second_correction.replacement=contracts::ReplacementTradeV2{
            second_fill->account_id,second_fill->instrument_id,second_fill->side,
            second_fill->order_id,second_fill->order_revision,1,99};
      }
      std::optional<execution_projection::RecoveredEvidenceVerifiersFactoryV1>
          conflicting_catalog;
      const auto append_correction_group=[&] {
        const auto late_fill=gateway_sim::SimulatedGatewayV1::fill(
            routed->plan,stream,4,704,604,31,1,100);
        assert(late_fill);
        execution::ExecutionIngressJournal ingress(
            ingress_path,stream,{},execution::IngressOpenMode::RecoverExisting,
            source_file);
        const auto correction_path=dir/"group.gtc";
        const auto correction_checkpoint_path=dir/"group.gtr";
        const auto risk_path=dir/"group.grk";
        const auto oms_path=dir/"group.omj";
        oms::DurableReservationLedger oms(oms_path);
        risk::DurableQuantityRiskLedgerV1 risk(
            risk_path,*manifest,registry,risk::RiskJournalOpenModeV1::CreateIfMissing,
            std::vector<const execution::ExecutionIngressJournal*>{&ingress});
        assert(ingress.healthy() && oms.healthy() && risk.healthy());
        assert(risk.set_limit({1,10,99},4));
        assert(oms.add({1,902,1,10,7,99,8,contracts::Side::Buy})==oms::Status::Ok);
        const auto& command=admitted.route_permit->ack().record.command;
        const auto admission=risk.admit(command.risk_command_id,command.intent);
        const auto token=routed->plan.risk_token;
        assert(admission.admission && admission.admission->token==token &&
               risk.bind_route(token,command.order_id,command.order_revision,
                               command.reservation_id));
        assert(oms.reserve_external(command.oms_command_id,1,command.order_id,
            command.order_revision,command.reservation_id,4)==oms::Status::Ok);
        assert(risk::ExternalFillReconcilerV1::apply(
            risk,oms,ingress,token,command.reservation_id,911,*fill)==
            risk::FillReconcileStatusV1::Applied);
        if (successive) {
          assert(risk::ExternalFillReconcilerV1::apply(
              risk,oms,ingress,token,command.reservation_id,913,*second_fill)==
              risk::FillReconcileStatusV1::Applied);
        }
        execution::DurableCorrectionJournalV2 corrections(correction_path);
        const auto binding=execution_flow::bind_correction_file(
            {correction.target,correction.target_source_key,correction.source_key,
             correction.correction_id,912},corrections);
        assert(binding);
        execution_flow::DurableCorrectionRecoveryV2 checkpoint(
            correction_checkpoint_path,*binding);
        assert(checkpoint.healthy() && !checkpoint.checkpointed());
        if (grouped_recovery) {
          assert(ingress.commit_raw_correction(correction).ack==
                 execution::AckLevel::DurableCommitted);
          assert(ingress.append(*late_fill).ack==execution::AckLevel::BusinessApplied);
          assert(ingress.append_non_economic({705,stream.tenant_id,
              stream.partition_key,stream.producer_id,5,0,0,1}).ack==
              execution::AckLevel::BusinessApplied);
          assert(!ingress.validated_classified_prefix_cut(5));
        }
        using Authorization=execution_projection::
            DurableCorrectionRecoveryLocationV1::ResumeAuthorization;
        std::vector<execution_projection::DurableCorrectionRecoveryLocationV1>
            locations{{correction_path,correction_checkpoint_path,
                       Authorization{correction,token,912}}};
        if (successive) {
          const auto second_checkpoint=dir/"second.gtr";
          const auto second_binding=execution_flow::bind_correction_file(
              {second_correction.target,second_correction.target_source_key,
               second_correction.source_key,second_correction.correction_id,914},
              corrections);
          assert(second_binding);
          execution_flow::DurableCorrectionRecoveryV2 prepared(
              second_checkpoint,*second_binding);
          assert(prepared.healthy());
          locations.push_back({correction_path,second_checkpoint,
                               Authorization{second_correction,token,914}});

          auto conflicting=correction;
          conflicting.source_event_id=second_correction.source_event_id;
          conflicting.source_key=second_correction.source_key;
          conflicting.producer_sequence=second_correction.producer_sequence;
          conflicting.correction_id=second_correction.correction_id;
          const auto conflict_binding=execution_flow::bind_correction_file(
              {conflicting.target,conflicting.target_source_key,conflicting.source_key,
               conflicting.correction_id,914},corrections);
          assert(conflict_binding);
          const auto conflict_checkpoint=dir/"conflict.gtr";
          execution_flow::DurableCorrectionRecoveryV2 conflict_gtr(
              conflict_checkpoint,*conflict_binding);
          assert(conflict_gtr.healthy());
          conflicting_catalog=execution_projection::make_durable_recovery_verifiers_factory_v1(
              *manifest,registry,risk_path,oms_path,
              {locations.front(),
               {correction_path,conflict_checkpoint,Authorization{conflicting,token,914}}});
        }
        config.recovery_capacity=correction_capacity ? 2 : successive ? 6 : 5;
        std::vector<execution_projection::DurableFillAuthorizationV1> fill_authorizations;
        if (grouped_recovery) {
          const auto authorize_fill=[&](const execution::TradeReportV1& report,
                                        std::uint64_t oms_command) {
            const auto& envelope=report.envelope;
            fill_authorizations.push_back({
                {stream.tenant_id,stream.producer_id,stream.partition_key,
                 stream.epoch,envelope.event_id},
                envelope.producer_sequence,envelope.correlation_id,report.venue_id,
                report.venue_session_id,report.execution_id,oms_command});
          };
          authorize_fill(*fill,911);
          authorize_fill(*late_fill,913);
        }
        config.make_recovered_evidence_verifiers=
            execution_projection::make_durable_recovery_verifiers_factory_v1(
                *manifest,registry,risk_path,oms_path,
                std::move(locations),std::move(fill_authorizations));
      };
      strategy_sim::StrategyQuoteEventLoopV1 restarted(
          config.route->decision_path,decision_config,
          config.route->reference_path,
          strategy_sim::DecisionJournalOpenModeV1::RecoverExisting,
          reference_cut,2);
      assert(restarted.enable_recovered_history(8192) &&
             restarted.enable_fresh_candidates(8192) &&
             restarted.configure_rollout({active_approval_path,
                 rollout_artifacts->plugin,rollout_artifacts->helper,
                 config.route->promotion_path}) &&
             restarted.start()==strategy_sim::StrategyQuoteStartStatusV1::Ready);
      config.route->recovered_history=restarted.recovered_history_proof();
      config.route->promotion_recovered_history=
          restarted.recovered_promotion_history_proof();
      assert(config.route->recovered_history &&
             config.route->promotion_recovered_history);
      config.mode=execution_projection::PartitionStorageOpenModeV1::RecoverExisting;
      std::optional<execution_projection::CausalSettlementEvidenceBatchV1> before_group;
      if (grouped_recovery) {
        before_group=recover_settlement_snapshot(config,registry,*manifest);
        assert(before_group && before_group->source_cut().sequence==2 &&
               before_group->corrections().empty());
        append_correction_group();
      } else if (active_correction) {
        append_correction_group();
      }
      ems::GatewayClaimQueueV1 recovered_claims(1);
      config.route->gateway_queue=&recovered_claims;
      if (conflicting_catalog) {
        auto conflicting_config=config;
        conflicting_config.make_recovered_evidence_verifiers=*conflicting_catalog;
        const auto before=std::filesystem::file_size(ingress_path);
        execution_projection::AsyncPartitionStorageOwnerV1 conflicting(
            conflicting_config,registry,*manifest);
        assert(conflicting.start()==
               execution_projection::PartitionStorageStartStatusV1::SourceUnavailable);
        conflicting.stop();
        assert(std::filesystem::file_size(ingress_path)==before &&
               std::filesystem::file_size(dir/"group.gtc")==0);
      }
      trading_sim::PreallocatedRiskOmsV1 recovered_state(1,2,3,3,5,1,2,1);
      preload_economic_route_state(recovered_state);
      trading_sim::AsyncRiskOmsJournalWorkerV1 recovered_grc1(
          grc1_path,{7,11,*fingerprint},2,2,4);
      trading_sim::CommitGateV1 recovered_old_gate(
          recovered_state,trading_sim::make_grc1_worker_port(recovered_grc1),7,11);
      execution_projection::AsyncPartitionStorageOwnerV1 recovered(
          config,registry,*manifest);
      execution_projection::AppliedIngressProjectionV1 recovered_projection(
          recovered_state,stream,source_file);
      execution_projection::Grc2CommitGateV1 recovered_gate(
          recovered_state,recovered_projection,recovered,binding,*predecessor);
      execution_projection::CausalRecoveryV1 recovery(
          recovered_state,recovered_old_gate,recovered_grc1,recovered,
          recovered_projection,recovered_gate,binding,config.route->gro2_path,
          registry,*manifest);
      if (active_correction) {
        using Submit=execution_projection::PartitionStorageSubmitStatusV1;
        using Query=execution_projection::Grc2PositionQueryStatusV1;
        using Apply=execution_projection::ApplyIngressStatusV1;
        using Completion=execution_projection::PartitionStorageCompletionV1;
        assert(recovery.recover()==execution_projection::CausalRecoveryStatusV1::Ready);
        const auto before=recovered_gate.query_position({1,10,99});
        assert(before.status==Query::Available && before.snapshot &&
               before.snapshot->position_lots>0);
        const auto token=routed->plan.risk_token;
        assert(recovered_gate.submit_correction(correction,token+1)==Submit::Invalid);
        if (correction_capacity || correction_revoked) {
          assert(recovered_gate.submit_correction(correction,token)==Submit::Accepted);
          const auto done=wait_for<Completion>([&] { return recovered.try_poll(); });
          assert(done && !done->resolved && !done->correction_evidence);
          if (correction_capacity) {
            assert(done->status==execution_projection::
                PartitionStorageCompletionStatusV1::IngressRejected);
            assert(recovered_gate.on_correction_completion(done->request_id).status==
                   Apply::Unavailable);
            assert(std::filesystem::file_size(dir/"group.gtc")==0);
          } else {
            const auto original_journal=dir/"saved-group.gtc";
            if (correction_witness_revoked) {
              const auto path=trading_sim::grc2_source_witness_path_v1(grc1_path);
              std::fstream disk(path,std::ios::in|std::ios::out|std::ios::binary);
              disk.seekg(12);
              const int byte=disk.get();
              assert(byte!=std::char_traits<char>::eof());
              disk.seekp(12);
              disk.put(static_cast<char>(byte^1)).flush();
              assert(disk);
            } else {
              const auto active_journal=correction_anchor_revoked ? config.anchor_path :
                  correction_route_revoked ? config.route->gro2_path : dir/"group.gtc";
              std::filesystem::rename(active_journal,original_journal);
              assert(std::filesystem::copy_file(original_journal,active_journal));
            }
            assert(wait_for<bool>([&]() -> std::optional<bool> {
              return recovered.faulted() ? std::optional{true} : std::nullopt;
            }));
            assert(recovered_gate.query_position({1,10,99}).status==
                   Query::SourceUnavailable);
            recovered.stop();
            const auto unresolved=recovered.unresolved();
            assert(unresolved.size()==1 && unresolved.front().request_id==done->request_id);
            assert(recovered_gate.on_correction_completion(done->request_id).status==
                   Apply::Unavailable);
          }
          assert(recovered_state.position_lots(1,10,99)==before.snapshot->position_lots &&
                 recovered_projection.applied_cut()->source.prefix.sequence==2);
          recovered.stop();
          assert(!restarted.stop());
          std::filesystem::remove_all(dir);
          return;
        }
        {
          const auto checkpoint=dir/"group.gtr";
          const auto saved=dir/"saved-group.gtr";
          const auto ingress_bytes=std::filesystem::file_size(ingress_path);
          std::filesystem::rename(checkpoint,saved);
          assert(std::filesystem::copy_file(saved,checkpoint));
          assert(recovered_gate.submit_correction(correction,token)==Submit::Accepted);
          const auto blocked=wait_for<Completion>([&] { return recovered.try_poll(); });
          assert(blocked && blocked->status==execution_projection::
              PartitionStorageCompletionStatusV1::IngressRejected);
          assert(recovered_gate.on_correction_completion(blocked->request_id).status==
                 Apply::Unavailable);
          assert(std::filesystem::file_size(ingress_path)==ingress_bytes &&
                 std::filesystem::file_size(dir/"group.gtc")==0);
          std::filesystem::remove(checkpoint);
          std::filesystem::rename(saved,checkpoint);
        }
        gateway_sim::AsyncSimulatedGatewayV1 restarted_gateway(
            recovered_claims,1,nullptr,nullptr,nullptr,31);
        assert(restarted_gateway.start()==gateway_sim::AsyncGatewayStartStatusV1::Ready &&
               restarted_gateway.bind_response_owner());
        runtime::InMemoryPartitionExecutorV1 executor(
            stream.tenant_id,stream.partition_key,20,1,2);
        assert(executor.bind_producer());
        const runtime::EventEnvelopeV1 owner_event{
            900,stream.tenant_id,stream.partition_key,20,1,0,0,1};
        const runtime::EventEnvelopeV1 second_owner_event{
            901,stream.tenant_id,stream.partition_key,20,2,0,0,1};
        std::vector<execution_projection::CausalSimulationCorrectionV1> corrections{
            {owner_event,correction,token}};
        if (successive) corrections.push_back({second_owner_event,second_correction,token});
        execution_projection::OwnerCausalExecutionLoopV1 loop(
            executor,recovered_gate,recovered,restarted_gateway,recovered_projection,
            std::nullopt,{},corrections);
        assert(loop.bind_owner());
        const bool trace_correction=candidate_mode==CandidateMode::PromotedActiveCorrection &&
            std::getenv("GTRADER_TRACE_DURABLE_RISK");
        const bool measure_correction=candidate_mode==CandidateMode::PromotedActiveCorrection &&
            measure_risk_owner_latency();
        pause_worker.store(true,std::memory_order_release);
        RiskOwnerLatencySample enqueue;
        const auto wait_for_submission=[&] {
          assert(enqueue.measure([&] { return loop.try_submit(owner_event); })==
                 runtime::PartitionSubmitStatusV1::Accepted);
          return wait_for<bool>([&]() -> std::optional<bool> {
            assert(loop.tick().status!=runtime::EventLoopTickStatusV1::Faulted);
            return recovered.correction_pending() ? std::optional{true} : std::nullopt;
          },!trace_correction && !measure_correction);
        };
        assert(trace_risk_owner(trace_correction,"live_correction_submit",
                                     wait_for_submission,true));
        enqueue.report("live_correction_enqueue");
        assert(recovered_gate.query_position({1,10,99}).status==Query::Pending);
        assert(recovered_gate.submit_correction(correction,token)==Submit::Backpressure);
        assert(trace_risk_owner(trace_correction,"live_correction_complete",[&] {
          pause_worker.store(false,std::memory_order_release);
          return wait_for<bool>([&]() -> std::optional<bool> {
            assert(loop.tick().status!=runtime::EventLoopTickStatusV1::Faulted);
            return loop.completed_commands()==1 ? std::optional{true} : std::nullopt;
          },!trace_correction && !measure_correction);
        }));
        const auto applied=loop.last_completion()->projection;
        assert(applied && applied->status==Apply::Applied && applied->cut &&
               applied->cut->source.prefix.sequence==correction.producer_sequence);
        const auto corrected=trace_risk_owner(trace_correction,
            "live_correction_query",[&] { return recovered_gate.query_position({1,10,99}); });
        assert(corrected.status==Query::Available && corrected.snapshot &&
               corrected.snapshot->position_lots==static_cast<std::int64_t>(successive ? 2 : corrected_lots) &&
               recovered_state.reserved_lots({1,10,99})==fill->quantity_lots-corrected_lots &&
               corrected.snapshot->corrections &&
               corrected.snapshot->corrections->size()==1 &&
               corrected.snapshot->corrections->front().event().tie()==correction.tie());
        if (trace_correction || measure_correction) {
          // End after the live operation so a restart cannot supply the worker sync.
          recovered.stop();
          restarted_gateway.stop();
          assert(!restarted.stop());
          std::filesystem::remove_all(dir);
          return;
        }
        const auto first_proof=corrected.snapshot->corrections->front();
        if (successive && !restart_between_corrections) {
          const runtime::EventEnvelopeV1 ordinary{
              708,stream.tenant_id,stream.partition_key,stream.producer_id,5,0,0,1};
          assert(recovered.try_submit_non_economic(ordinary)==Submit::Accepted);
          const auto intervening=wait_for<Completion>([&] { return recovered.try_poll(); });
          assert(intervening && intervening->resolved &&
                 recovered_projection.apply(*intervening->resolved).status==
                     Apply::ClassifiedNoEconomic);
          assert(loop.try_submit(second_owner_event)==runtime::PartitionSubmitStatusV1::Accepted);
          assert(wait_for<bool>([&]() -> std::optional<bool> {
            assert(loop.tick().status!=runtime::EventLoopTickStatusV1::Faulted);
            return loop.completed_commands()==2 ? std::optional{true} : std::nullopt;
          }));
          const auto applied_second=loop.last_completion()->projection;
          assert(applied_second && applied_second->status==Apply::Applied);
          const auto position=recovered_gate.query_position({1,10,99});
          assert(position.status==Query::Available && position.snapshot &&
                 position.snapshot->position_lots==1 &&
                 position.snapshot->applied_ingress_cut.source.prefix.sequence==
                     second_correction.producer_sequence &&
                 position.snapshot->corrections &&
                 position.snapshot->corrections->size()==2);
          const auto& first=position.snapshot->corrections->front();
          const auto& second=position.snapshot->corrections->back();
          assert(first.correction_prefix()==first_proof.correction_prefix() &&
                 first.checkpoint_prefix()==first_proof.checkpoint_prefix() &&
                 first.oms_prefix()==first_proof.oms_prefix() &&
                 first.risk_prefix().byte_size>first_proof.risk_prefix().byte_size &&
                 second.risk_prefix()==first.risk_prefix());
        }
        assert(recovered_gate.submit_correction(correction,token)==Submit::Accepted);
        const auto replay=wait_for<Completion>([&] { return recovered.try_poll(); });
        assert(replay && recovered_gate.on_correction_completion(
            replay->request_id).status==Apply::Replay);
        recovered.stop();
        restarted_gateway.stop();
        if (restart_between_corrections) {
          execution::ExecutionIngressJournal ingress(
              ingress_path,stream,{},execution::IngressOpenMode::RecoverExisting,
              source_file);
          assert(ingress.commit_raw_correction(second_correction).ack==
                 execution::AckLevel::DurableCommitted);
          assert(!ingress.validated_classification_cut(second_correction));
        }
        const auto settlement_after=recover_settlement_snapshot(config,registry,*manifest);
        assert(settlement_after && settlement_after->source_cut().sequence==
                   (successive ? second_correction.producer_sequence : 3) &&
               settlement_after->corrections().size()==(successive ? 2 : 1));
        if (successive) {
          using InboxStatus=settlement::SettlementInboxStatusV1;
          assert(settlement_after->positions().size()==1 &&
                 settlement_after->positions().front().lots==1 &&
                 settlement_after->corrections().front().event().tie()==correction.tie() &&
                 settlement_after->corrections().back().event().tie()==second_correction.tie());
          const auto path=dir/"successive.gsi";
          const settlement::CausalSettlementInboxSourceV1 source{stream,source_file};
          {
            settlement::DurableSettlementInboxV1 inbox(path,18,source,
                settlement::SettlementInboxOpenModeV1::CreateNew);
            assert(inbox.deliver(*settlement_after).status==InboxStatus::Committed);
          }
          settlement::DurableSettlementInboxV1 inbox(path,18,source);
          const auto lines=inbox.latest_lines();
          assert(lines && lines->size()==2 &&
                 lines->front().original.execution_id==fill->execution_id &&
                 lines->front().effective_lots==0 && lines->front().correction &&
                 lines->front().correction->tie()==correction.tie() &&
                 lines->back().original.execution_id==second_fill->execution_id &&
                 lines->back().effective_lots==1 &&
                 lines->back().effective_price_ticks==99 && lines->back().correction &&
                 lines->back().correction->tie()==second_correction.tie());
          assert(inbox.deliver(*settlement_after).status==InboxStatus::Replay);
        }
        if (replace_correction) {
          using InboxStatus=settlement::SettlementInboxStatusV1;
          const auto inbox_path=dir/"active-replace.gsi";
          const settlement::CausalSettlementInboxSourceV1 inbox_source{stream,source_file};
          {
            settlement::DurableSettlementInboxV1 inbox(inbox_path,18,inbox_source,
                settlement::SettlementInboxOpenModeV1::CreateNew);
            assert(inbox.deliver(*settlement_after).status==InboxStatus::Committed);
          }
          settlement::DurableSettlementInboxV1 inbox(inbox_path,18,inbox_source);
          const auto lines=inbox.latest_lines();
          assert(lines && lines->size()==1);
          const auto& line=lines->front();
          assert(line.original.execution_id==fill->execution_id &&
                 line.effective_lots==corrected_lots &&
                 line.effective_price_ticks==replacement_price &&
                 line.correction && line.correction->tie()==correction.tie());
          assert(inbox.deliver(*settlement_after).status==InboxStatus::Replay);
        }
        assert(!restarted.stop());
        std::filesystem::remove_all(dir);
        return;
      }
      if (grouped_recovery) {
        assert(recovery.recover(execution_projection::CausalRecoveryCaptureV1::SettlementEvidence)==
               execution_projection::CausalRecoveryStatusV1::Ready);
        const auto* batch=recovery.settlement_evidence();
        assert(batch && batch->source_cut().sequence==5 &&
               batch->fills().size()==2 && batch->positions().size()==1 &&
               batch->positions().front().lots==1);
        assert(batch->prefixes().size()==3 &&
               batch->prefixes()[0].sequence==1 &&
               batch->prefixes()[1].sequence==2 &&
               batch->prefixes()[2].sequence==5 &&
               batch->fills()[1].report.envelope.producer_sequence==4 &&
               batch->fills()[1].source.prefix.sequence==5);
        assert(batch->corrections().size()==1 &&
               batch->corrections().front().event().tie()==correction.tie() &&
               batch->corrections().front().source_prefix().sequence==5);
        using InboxStatus=settlement::SettlementInboxStatusV1;
        const settlement::CausalSettlementInboxSourceV1 inbox_source{stream,source_file};
        causal_settlement_delivery(dir,*before_group,*batch);
        {
          settlement::DurableSettlementInboxV1 inbox(dir/"causal.gsi",18,inbox_source);
          const auto lines=inbox.latest_lines();
          assert(lines && lines->size()==2);
          assert((*lines)[0].original.execution_id==602 &&
                 (*lines)[0].effective_lots==0 &&
                 !(*lines)[0].effective_price_ticks && (*lines)[0].correction &&
                 (*lines)[0].correction->tie()==correction.tie());
          assert((*lines)[1].original.execution_id==604 &&
                 (*lines)[1].effective_lots==1 &&
                 (*lines)[1].effective_price_ticks==100 && !(*lines)[1].correction);
          const auto replayed=inbox.deliver(*batch);
          assert(replayed.status==InboxStatus::Replay &&
                 replayed.source_cut==batch->source_cut());
          const auto prior=inbox.deliver(*before_group);
          assert(prior.status==InboxStatus::Replay &&
                 prior.source_cut==before_group->source_cut());
        }
        assert(recovered_projection.applied_cut()->source.prefix.sequence==5 &&
               recovered_state.position_lots(1,10,99)==1 &&
               recovered_state.reserved_lots({1,10,99})==3 &&
               recovered_state.order_view(1,902)->executed==1);
        recovered.stop();

        const auto inbox_path=dir/"causal.gsi";
        reject_impossible_correction_sequence(inbox_path,inbox_source);
        {
          execution::ExecutionIngressJournal ingress(
              ingress_path,stream,{},execution::IngressOpenMode::RecoverExisting,
              source_file);
          oms::DurableReservationLedger oms(dir/"group.omj",
              oms::DurableReservationOpenMode::RecoverExisting);
          execution_flow::DurableCorrectionRecoveryV2 checkpoint(dir/"group.gtr");
          execution::DurableCorrectionJournalV2 journal(dir/"group.gtc",
              execution::CorrectionJournalOpenModeV2::RecoverExisting,
              checkpoint.binding().correction_file);
          const std::vector<risk::RiskCorrectionEvidenceV1> evidence{
              {&ingress,&journal,&checkpoint,&oms}};
          risk::DurableQuantityRiskLedgerV1 risk(
              dir/"group.grk",*manifest,registry,risk::RiskJournalOpenModeV1::RecoverExisting,
              std::vector<const execution::ExecutionIngressJournal*>{&ingress},evidence);
          const auto late_fill=ingress.ledger().find(
              {stream.tenant_id,stream.producer_id,stream.partition_key,704});
          assert(late_fill && ingress.healthy() && oms.healthy() && risk.healthy());
          assert(oms.command_matches_external_fill(stream.tenant_id,913,late_fill->venue_id,
                  late_fill->venue_session_id,routed->plan.reservation_id,
                  late_fill->execution_id,late_fill->quantity_lots)==true);
          assert(risk.verified_fill_binding(routed->plan.risk_token,913,*late_fill,ingress));
          assert(risk.set_limit({1,10,100},1));
        }
        const auto refreshed=recover_settlement_snapshot(config,registry,*manifest);
        assert(refreshed && refreshed->source_cut()==batch->source_cut() &&
               refreshed->corrections().front().risk_prefix().byte_size>
                   batch->corrections().front().risk_prefix().byte_size);
        {
          const auto size=std::filesystem::file_size(inbox_path);
          settlement::DurableSettlementInboxV1 inbox(inbox_path,18,inbox_source);
          const auto replayed=inbox.deliver(*refreshed);
          assert(replayed.status==InboxStatus::Replay &&
                 replayed.source_cut==batch->source_cut() &&
                 std::filesystem::file_size(inbox_path)==size);
        }
        assert(!restarted.stop());
        std::filesystem::remove_all(dir);
        return;
      }
      assert(recovery.recover(
          execution_projection::CausalRecoveryCaptureV1::SettlementEvidence)==
          execution_projection::CausalRecoveryStatusV1::Ready);
      assert(recovered_state.position_lots(1,10,99)==4 &&
             recovered_state.reserved_lots({1,10,99})==0);
      const auto* settlement_evidence=recovery.settlement_evidence();
      assert(settlement_evidence && settlement_evidence->fills().size()==1);
      settlement::DurableSettlementInboxV1 inbox(
          dir/"promoted.gsi",18,{stream,source_file},
          settlement::SettlementInboxOpenModeV1::CreateNew);
      assert(inbox.deliver(*settlement_evidence).status==
             settlement::SettlementInboxStatusV1::Committed);
      recovered.stop();
      assert(!restarted.stop());
      strategy_sim::RolloutConfirmationCutV1 rollback_cut;
      {
        strategy_sim::DurableRolloutPolicyV1 rollout_ledger(
            dir/"rollout.gpr",rollout_scope,
            strategy_sim::RolloutLedgerOpenModeV1::RecoverExisting,
            initial_approval);
        assert(rollout_ledger.status()==strategy_sim::RolloutLedgerStatusV1::Ready &&
               rollout_ledger.append({4,4,
                   strategy_sim::RolloutStageV1::BuiltinRollback,
                   rollout_cohort,rollout_digest}));
        const auto proposed=rollout_ledger.confirmation_cut();
        assert(proposed && strategy_sim::DurableRolloutApprovalV1::publish(
            dir/"approved-rollback.gra",*proposed) &&
            rollout_ledger.attach_confirmed_cut(*proposed));
        assert(rollout_ledger.append({5,5,
            strategy_sim::RolloutStageV1::Shadow,
            rollout_cohort,rollout_digest}));
        const auto next=rollout_ledger.confirmation_cut();
        assert(next && strategy_sim::DurableRolloutApprovalV1::publish(
            dir/"approved-next-shadow.gra",*next));
        rollback_cut=*next;
      }
      strategy_sim::StrategyQuoteEventLoopV1 rolled_back(
          config.route->decision_path,decision_config,
          config.route->reference_path,
          strategy_sim::DecisionJournalOpenModeV1::RecoverExisting,
          reference_cut,2);
      assert(rolled_back.enable_recovered_history(8192) &&
             rolled_back.enable_fresh_candidates(8192) &&
             rolled_back.configure_rollout({dir/"approved-next-shadow.gra",
                 rollout_artifacts->plugin,rollout_artifacts->helper,
                 config.route->promotion_path}) &&
             rolled_back.start()==strategy_sim::StrategyQuoteStartStatusV1::Ready);
      config.route->approved_rollout=rollback_cut;
      config.route->recovered_history=rolled_back.recovered_history_proof();
      config.route->promotion_recovered_history=
          rolled_back.recovered_promotion_history_proof();
      assert(config.route->recovered_history &&
             config.route->promotion_recovered_history);
      ems::GatewayClaimQueueV1 rollback_claims(1);
      config.route->gateway_queue=&rollback_claims;
      const auto rollback_qd=strategy_sim::DurableQuoteDecisionV1::
          read_recovered_history_prefix(config.route->decision_path,
              decision_config,reference_cut->evidence(),
              *config.route->recovered_history);
      const auto rollback_gqp=strategy_sim::DurablePluginDecisionV1::
          read_recovered_history_prefix(config.route->promotion_path,
              *config.route->promotion_binding,
              *config.route->promotion_recovered_history);
      assert(rollback_qd && rollback_gqp &&
             strategy_sim::read_recovered_route_evidence_v1(
                 *rollback_qd,*rollback_gqp,decision_config,3));
      trading_sim::PreallocatedRiskOmsV1 rollback_state(1,2,3,3,5,1,2,1);
      preload_economic_route_state(rollback_state);
      trading_sim::AsyncRiskOmsJournalWorkerV1 rollback_grc1(
          grc1_path,{7,11,*fingerprint},2,2,4);
      trading_sim::CommitGateV1 rollback_old_gate(
          rollback_state,trading_sim::make_grc1_worker_port(rollback_grc1),7,11);
      execution_projection::AsyncPartitionStorageOwnerV1 rollback_owner(
          config,registry,*manifest);
      execution_projection::AppliedIngressProjectionV1 rollback_projection(
          rollback_state,stream,source_file);
      execution_projection::Grc2CommitGateV1 rollback_gate(
          rollback_state,rollback_projection,rollback_owner,binding,*predecessor);
      execution_projection::CausalRecoveryV1 rollback_recovery(
          rollback_state,rollback_old_gate,rollback_grc1,rollback_owner,
          rollback_projection,rollback_gate,binding,config.route->gro2_path,
          registry,*manifest);
      const auto rollback_status=rollback_recovery.recover(
          execution_projection::CausalRecoveryCaptureV1::SettlementEvidence);
      assert(rollback_status==
          execution_projection::CausalRecoveryStatusV1::Ready);
      assert(rollback_state.position_lots(1,10,99)==4 &&
             rollback_recovery.settlement_evidence() &&
             rollback_recovery.settlement_evidence()->fills().size()==1);
      rollback_owner.stop();
      assert(!rolled_back.stop());
      strategy_sim::RolloutConfirmationCutV1 next_promotion_cut;
      {
        strategy_sim::DurableRolloutPolicyV1 rollout_ledger(
            dir/"rollout.gpr",rollout_scope,
            strategy_sim::RolloutLedgerOpenModeV1::RecoverExisting,
            rollback_cut);
        assert(rollout_ledger.status()==strategy_sim::RolloutLedgerStatusV1::Ready);
        for (const auto& [generation,stage] :
            {std::pair{6ULL,strategy_sim::RolloutStageV1::OfflineCanaryVetoOnly},
             std::pair{7ULL,strategy_sim::RolloutStageV1::OfflinePromoted}}) {
          assert(rollout_ledger.append({generation,generation,stage,
              rollout_cohort,rollout_digest}));
          const auto proposed=rollout_ledger.confirmation_cut();
          const auto approval_path=dir/
              ("approved-next-"+std::to_string(generation)+".gra");
          assert(proposed && strategy_sim::DurableRolloutApprovalV1::publish(
              approval_path,*proposed) &&
              rollout_ledger.attach_confirmed_cut(*proposed));
          next_promotion_cut=*proposed;
        }
      }
      strategy_sim::StrategyQuoteEventLoopV1 recovery_only(
          config.route->decision_path,decision_config,
          config.route->reference_path,
          strategy_sim::DecisionJournalOpenModeV1::RecoverExisting,
          reference_cut,2);
      assert(recovery_only.enable_recovered_history(8192) &&
             recovery_only.enable_fresh_candidates(8192) &&
             recovery_only.configure_rollout({dir/"approved-next-7.gra",
                 rollout_artifacts->plugin,rollout_artifacts->helper,
                 config.route->promotion_path}) &&
             recovery_only.start()==
                 strategy_sim::StrategyQuoteStartStatusV1::RecoveryOnly &&
             !recovery_only.bind_owner() && !recovery_only.bind_producer());
      config.route->approved_rollout=next_promotion_cut;
      config.route->recovered_history=recovery_only.recovered_history_proof();
      config.route->promotion_recovered_history=
          recovery_only.recovered_promotion_history_proof();
      assert(config.route->recovered_history &&
             config.route->promotion_recovered_history);
      ems::GatewayClaimQueueV1 next_claims(1);
      config.route->gateway_queue=&next_claims;
      trading_sim::PreallocatedRiskOmsV1 next_state(1,2,3,3,5,1,2,1);
      preload_economic_route_state(next_state);
      trading_sim::AsyncRiskOmsJournalWorkerV1 next_grc1(
          grc1_path,{7,11,*fingerprint},2,2,4);
      trading_sim::CommitGateV1 next_old_gate(
          next_state,trading_sim::make_grc1_worker_port(next_grc1),7,11);
      execution_projection::AsyncPartitionStorageOwnerV1 next_owner(
          config,registry,*manifest);
      execution_projection::AppliedIngressProjectionV1 next_projection(
          next_state,stream,source_file);
      execution_projection::Grc2CommitGateV1 next_gate(
          next_state,next_projection,next_owner,binding,*predecessor);
      execution_projection::CausalRecoveryV1 next_recovery(
          next_state,next_old_gate,next_grc1,next_owner,
          next_projection,next_gate,binding,config.route->gro2_path,
          registry,*manifest);
      assert(next_recovery.recover(
          execution_projection::CausalRecoveryCaptureV1::SettlementEvidence)==
          execution_projection::CausalRecoveryStatusV1::Ready);
      assert(next_state.position_lots(1,10,99)==4 &&
             next_recovery.settlement_evidence() &&
             next_recovery.settlement_evidence()->fills().size()==1);
      next_owner.stop();
      const auto saved_promotion=config.route->promotion_path.string()+".recovery";
      std::filesystem::rename(config.route->promotion_path,saved_promotion);
      assert(std::filesystem::copy_file(saved_promotion,
                                        config.route->promotion_path));
      execution_projection::AsyncPartitionStorageOwnerV1 replaced_history(
          config,registry,*manifest);
      assert(replaced_history.start()==
          execution_projection::PartitionStorageStartStatusV1::RouteUnavailable);
      replaced_history.stop();
      std::filesystem::remove(config.route->promotion_path);
      std::filesystem::rename(saved_promotion,config.route->promotion_path);
      auto legacy=config;
      legacy.route->gro2_path=dir/"legacy-only.gro2";
      {
        ems::Gro2WalV1 legacy_wal(legacy.route->gro2_path);
        auto legacy_ready=*ems::Gro2WalV1(config.route->gro2_path,
            ems::Gro2WalOpenModeV1::RecoverExisting).ready(86);
        legacy_ready.version=ems::kGro2LiveProofVersion;
        legacy_ready.fields[47]=0;
        assert(legacy_wal.append_ready(legacy_ready)==
               ems::Gro2ReadyStatusV1::Appended);
        assert(legacy_wal.has_ready_version(ems::kGro2PromotedProofVersion)==false);
      }
      legacy.route->promotion_recovered_history.reset();
      execution_projection::AsyncPartitionStorageOwnerV1 legacy_owner(
          legacy,registry,*manifest);
      assert(legacy_owner.start()==
          execution_projection::PartitionStorageStartStatusV1::RouteUnavailable);
      legacy_owner.stop();
      auto missing_gqp=config;
      missing_gqp.route->promotion_recovered_history.reset();
      execution_projection::AsyncPartitionStorageOwnerV1 rejected(
          missing_gqp,registry,*manifest);
      assert(rejected.start()==
          execution_projection::PartitionStorageStartStatusV1::RouteUnavailable);
      assert(!recovery_only.stop());
      std::filesystem::remove_all(dir);
      return;
    }
    const auto& proof=*candidate.fresh_candidate;
    assert(storage.try_submit_route_ready(86,*admitted.route_permit,0,31)==
           Submit::Invalid);
    {
      runtime::HotPathIoScopeV1 scope;
      owner_allocations=0;
      count_owner_allocations=true;
      assert(storage.try_submit_route_ready(86,*admitted.route_permit,
          proof.candidate_index,31,proof.receipt)==Submit::Accepted);
      count_owner_allocations=false;
      assert(owner_allocations==0);
    }
    const auto ready=wait_for<Completion>([&] { return storage.try_poll(); });
    assert(ready);
    if (candidate_mode==CandidateMode::WrongEpoch) {
      assert(ready->status==Status::RouteUnavailable);
      assert(storage.try_submit_route_claim(86,*admitted.route_permit,0,31)==
             Submit::Accepted);
      const auto unclaimed=wait_for<Completion>([&] { return storage.try_poll(); });
      assert(unclaimed && unclaimed->status==Status::RouteUnavailable &&
             claims.pending()==0 && !gateway.try_poll());
      storage.stop();
      gateway.stop();
      assert(!strategy.stop());
      const ems::Gro2WalV1 wal(config.route->gro2_path,
                              ems::Gro2WalOpenModeV1::RecoverExisting);
      assert(wal.healthy() && !wal.ready(86) && !wal.unknown(86));
      std::filesystem::remove_all(dir);
      return;
    }
    assert(ready->status==Status::RouteReady);
    const auto verify_restart=[&](const execution::TradeReportV1* late_trade) {
      storage.stop();
      gateway.stop();
      assert(!strategy.stop());
      const auto route_path=config.route->gro2_path;
      const auto ready_bytes=std::filesystem::file_size(route_path);
      ems::GatewayClaimQueueV1 recovered_claims(1);
      config.mode=execution_projection::PartitionStorageOpenModeV1::RecoverExisting;
      const bool live_restart=candidate_mode==CandidateMode::LiveRestartBeforeClaim ||
                              candidate_mode==CandidateMode::LiveRestartAfterClaim;
      std::optional<strategy_sim::StrategyQuoteEventLoopV1> restarted;
      if (live_restart) {
        restarted.emplace(config.route->decision_path,decision_config,
            config.route->reference_path,
            strategy_sim::DecisionJournalOpenModeV1::RecoverExisting,reference_cut,2);
        assert(restarted->enable_recovered_history(4096) &&
               restarted->start()==strategy_sim::StrategyQuoteStartStatusV1::Ready);
        config.route->recovered_history=restarted->recovered_history_proof();
        assert(config.route->recovered_history);
      } else {
        config.route->live_candidate_bytes=0;
      }
      config.route->gateway_queue=&recovered_claims;
      trading_sim::PreallocatedRiskOmsV1 recovered_state(1,2,3,3,5,1,2,1);
      preload_economic_route_state(recovered_state);
      trading_sim::AsyncRiskOmsJournalWorkerV1 recovered_grc1(
          grc1_path,{7,11,*fingerprint},2,2,4);
      trading_sim::CommitGateV1 recovered_old_gate(
          recovered_state,trading_sim::make_grc1_worker_port(recovered_grc1),7,11);
      execution_projection::AsyncPartitionStorageOwnerV1 recovered(
          config,registry,*manifest);
      execution_projection::AppliedIngressProjectionV1 recovered_projection(
          recovered_state,stream,source_file);
      execution_projection::Grc2CommitGateV1 recovered_gate(
          recovered_state,recovered_projection,recovered,binding,*predecessor);
      execution_projection::CausalRecoveryV1 recovery(
          recovered_state,recovered_old_gate,recovered_grc1,recovered,
          recovered_projection,recovered_gate,binding,route_path,registry,*manifest);
      assert(recovery.recover()==execution_projection::CausalRecoveryStatusV1::Ready);
      const auto recovered_permit=recovery.recovered_route_permit(1);
      assert(recovered_permit && recovered_state.reserved_lots({1,10,99})==4 &&
             recovered_projection.applied_cut()->source.prefix.sequence==1);
      gateway_sim::AsyncSimulatedGatewayV1 recovered_gateway(
          recovered_claims,1,nullptr,nullptr,nullptr,31);
      assert(recovered_gateway.start()==gateway_sim::AsyncGatewayStartStatusV1::Ready &&
             recovered_gateway.bind_response_owner());
      if (late_trade) {
        assert(recovered.try_submit_trade(*late_trade)==Submit::Accepted);
        const auto retained=wait_for<Completion>([&] { return recovered.try_poll(); });
        assert(retained && retained->status==Status::Unavailable &&
               retained->ingress && !retained->resolved &&
               retained->ingress->status==
                   execution::AsyncIngressCompletionStatusV1::RawDurableUnclassified &&
               retained->ingress->result.ack==execution::AckLevel::DurableCommitted &&
               recovered_projection.applied_cut()->source.prefix.sequence==1);
      } else {
        assert(recovered.try_submit_route_claim(86,*recovered_permit,0,31)==
               Submit::Accepted);
        const auto rejected_claim=wait_for<Completion>([&] { return recovered.try_poll(); });
        assert(rejected_claim && rejected_claim->status==Status::RouteUnavailable &&
               recovered_claims.pending()==0 && !recovered_gateway.try_poll() &&
               std::filesystem::file_size(route_path)==ready_bytes);
        const auto retried=live_restart ?
            recovered.try_submit_route_ready(86,*recovered_permit,0,31,proof.receipt) :
            recovered.try_submit_route_ready(86,*recovered_permit,0,31);
        assert(retried==Submit::Accepted);
        const auto rejected_ready=wait_for<Completion>([&] { return recovered.try_poll(); });
        assert(rejected_ready && rejected_ready->status==Status::RouteUnavailable &&
               std::filesystem::file_size(route_path)==ready_bytes);
      }
      recovered.stop();
      recovered_gateway.stop();
      if (restarted) assert(!restarted->stop());
      const ems::Gro2WalV1 inspected(route_path,ems::Gro2WalOpenModeV1::RecoverExisting);
      const auto audited=inspected.ready(86);
      assert(inspected.healthy() && audited &&
             audited->version==ems::kGro2LiveProofVersion &&
             inspected.unknown(86)==(late_trade!=nullptr));
      std::filesystem::remove_all(dir);
    };
    if (candidate_mode==CandidateMode::RestartBeforeClaim ||
        candidate_mode==CandidateMode::LiveRestartBeforeClaim) {
      verify_restart(nullptr);
      return;
    }
    pause_worker.store(true,std::memory_order_release);
    assert(wait_for<bool>([&]() -> std::optional<bool> {
      if (pause_observed.load(std::memory_order_acquire)) return true;
      return std::nullopt;
    }));
    for (std::size_t i=0;i<config.request_capacity;++i) {
      assert(storage.try_submit_route_ready(86,*admitted.route_permit,
          proof.candidate_index,31,proof.receipt)==Submit::Accepted);
    }
    assert(storage.try_submit_route_ready(86,*admitted.route_permit,
        proof.candidate_index,31,proof.receipt)==Submit::Backpressure &&
        proof.receipt.prefix_size());
    pause_worker.store(false,std::memory_order_release);
    for (std::size_t i=0;i<config.request_capacity;++i) {
      const auto repeated=wait_for<Completion>([&] { return storage.try_poll(); });
      assert(repeated && repeated->status==Status::RouteReady);
    }
    const auto replace_decisions=[&] {
      const auto replacement=dir/"replacement.gqd";
      assert(std::filesystem::copy_file(config.route->decision_path,replacement));
      std::filesystem::rename(replacement,config.route->decision_path);
    };
    auto third_quote=second_quote;
    ++third_quote.sequence;
    ++third_quote.exchange_time_ns;
    ++third_quote.receive_time_ns;
    const auto third_candidate=record_candidate(strategy,third_quote,107);
    const auto& too_large=*third_candidate.fresh_candidate;
    assert(too_large.receipt.prefix_size()>config.route->live_candidate_bytes &&
           storage.try_submit_route_ready(86,*admitted.route_permit,
               too_large.candidate_index,31,too_large.receipt)==Submit::Invalid);
    if (candidate_mode==CandidateMode::ReplacedBeforeClaim) replace_decisions();
    assert(storage.try_submit_route_claim(86,*admitted.route_permit,0,31)==
           Submit::Accepted);
    const auto claimed=wait_for<Completion>([&] { return storage.try_poll(); });
    if (candidate_mode==CandidateMode::ReplacedBeforeClaim) {
      assert(claimed && claimed->status==Status::RouteUnavailable &&
             claims.pending()==0 && !gateway.try_poll());
      storage.stop();
      gateway.stop();
      assert(!strategy.stop());
      const ems::Gro2WalV1 wal(config.route->gro2_path,
                              ems::Gro2WalOpenModeV1::RecoverExisting);
      assert(wal.healthy() && wal.ready(86) && wal.unknown(86)==false);
      std::filesystem::remove_all(dir);
      return;
    }
    assert(claimed && claimed->status==Status::RouteClaimed);
    const auto response=wait_for<gateway_sim::AsyncGatewayResponseV1>(
        [&] { return gateway.try_poll(); });
    assert(response && response->plan.plan_id==86);
    const auto fill=gateway_sim::SimulatedGatewayV1::fill(
        response->plan,stream,2,702,602,31,4,100);
    assert(fill);
    if (candidate_mode==CandidateMode::RestartAfterClaim ||
        candidate_mode==CandidateMode::LiveRestartAfterClaim) {
      verify_restart(&*fill);
      return;
    }
    std::array<std::uint8_t,execution::kTradeReportMessagePayloadSizeV1> payload{};
    const auto stale=execution::encode_trade_report_message_v1(
        *fill,stream.epoch+1,payload);
    assert(stale && storage.try_submit_trade_message(*stale)==Submit::Invalid);
    const auto message=execution::encode_trade_report_message_v1(
        *fill,stream.epoch,payload);
    if (candidate_mode==CandidateMode::ReplacedBeforeIngress) replace_decisions();
    assert(message && storage.try_submit_trade_message(*message)==Submit::Accepted);
    const auto classified_fill=wait_for<Completion>(
        [&] { return storage.try_poll(); });
    if (candidate_mode==CandidateMode::ReplacedBeforeIngress) {
      assert(classified_fill && classified_fill->status==Status::Unavailable &&
             classified_fill->ingress && !classified_fill->resolved &&
             classified_fill->ingress->status==
                 execution::AsyncIngressCompletionStatusV1::RawDurableUnclassified &&
             classified_fill->ingress->result.ack==execution::AckLevel::DurableCommitted &&
             projection.applied_cut()->source.prefix.sequence==1 &&
             state.position_lots(1,10,99)==0 && state.reserved_lots({1,10,99})==4);
      const auto unavailable_position=gate.query_position(
          {1,10,99},projection.applied_cut());
      assert(unavailable_position.status==
                 execution_projection::Grc2PositionQueryStatusV1::SourceUnavailable &&
             !unavailable_position.snapshot);
      storage.stop();
      gateway.stop();
      assert(!strategy.stop());
      std::filesystem::remove_all(dir);
      return;
    }
    assert(classified_fill && classified_fill->status==Status::IngressApplied &&
           classified_fill->resolved);
    const auto applied=projection.apply(*classified_fill->resolved);
    assert(applied.status==execution_projection::ApplyIngressStatusV1::Applied &&
           applied.cut && applied.cut->source.prefix.sequence==2 &&
           state.position_lots(1,10,99)==4 && state.reserved_lots({1,10,99})==0);

    const trading_sim::RiskOmsCommandV1 second_command{
        2,12,*candidate_c.decision.intent,903,1,803};
    assert(gate.submit(second_command,*applied.cut).status==
           execution_projection::Grc2GateSubmitStatusV1::TransportAccepted);
    const auto second_durable=wait_for<Completion>([&] { return storage.try_poll(); });
    assert(second_durable && second_durable->status==Status::CausalDurable);
    const auto second_admitted=gate.on_completion(*second_durable);
    assert(second_admitted.route_permit);
    const auto& second_proof=*candidate_c.fresh_candidate;
    const auto route_bytes=std::filesystem::file_size(config.route->gro2_path);
    assert(second_proof.receipt.prefix_size()==config.route->live_candidate_bytes &&
           storage.try_submit_route_ready(87,*second_admitted.route_permit,
               second_proof.candidate_index,31,second_proof.receipt)==Submit::Accepted);
    const auto over_budget=wait_for<Completion>([&] { return storage.try_poll(); });
    assert(over_budget && over_budget->status==Status::RouteUnavailable &&
           std::filesystem::file_size(config.route->gro2_path)==route_bytes &&
           claims.pending()==0 && !gateway.try_poll());

    storage.stop();
    gateway.stop();
    assert(storage.unresolved().empty());
    const ems::Gro2WalV1 occupied(config.route->gro2_path,
                                 ems::Gro2WalOpenModeV1::CreateNew);
    assert(!occupied.healthy());
    config.mode=execution_projection::PartitionStorageOpenModeV1::RecoverExisting;
    execution_projection::AsyncPartitionStorageOwnerV1 invalid(config,registry,
                                                               *manifest);
    assert(invalid.start()==
           execution_projection::PartitionStorageStartStatusV1::InvalidConfig);
    assert(!strategy.stop());
    config.route->live_candidate_bytes=0;
    execution_projection::AsyncPartitionStorageOwnerV1 recovered(config,registry,
                                                                 *manifest);
    assert(recovered.start()==
           execution_projection::PartitionStorageStartStatusV1::RecoveryRequired);
    assert(recovered.recovered_grc2().size()==2 &&
           recovered.recovered_resolved().size()==2);
    recovered.stop();
    std::filesystem::remove_all(dir);
    return;
  }
  std::atomic<execution_projection::PartitionStorageSubmitStatusV1>
      wrong_producer{};
  std::thread another_producer([&] {
    wrong_producer.store(storage.try_submit_route_ready(
        86,*admitted.route_permit,0,31),std::memory_order_release);
  });
  another_producer.join();
  assert(wrong_producer.load(std::memory_order_acquire)==
         execution_projection::PartitionStorageSubmitStatusV1::WrongThread);
  pause_worker.store(true,std::memory_order_release);
  const auto pause_deadline=std::chrono::steady_clock::now()+
      std::chrono::seconds(5);
  while (!pause_observed.load(std::memory_order_acquire) &&
         std::chrono::steady_clock::now()<pause_deadline)
    std::this_thread::yield();
  assert(pause_observed.load(std::memory_order_acquire));
  std::chrono::steady_clock::time_point claim_submit_start;
  {
    runtime::HotPathIoScopeV1 hot_path;
    owner_allocations=0;
    count_owner_allocations=true;
    {
      TraceHotWindow trace(TraceWindowKind::RouteReady);
      if (history_pairs) timings.ready.owner_start=RouteClock::now();
      assert(storage.try_submit_route_ready(86,*admitted.route_permit,0,31)==
             execution_projection::PartitionStorageSubmitStatusV1::Accepted);
      if (history_pairs) timings.ready.owner_end=RouteClock::now();
    }
    {
      claim_submit_start=std::chrono::steady_clock::now();
      TraceHotWindow trace(TraceWindowKind::RouteClaim);
      if (history_pairs) timings.claim.owner_start=RouteClock::now();
      assert(storage.try_submit_route_claim(86,*admitted.route_permit,0,31)==
             execution_projection::PartitionStorageSubmitStatusV1::Accepted);
      if (history_pairs) timings.claim.owner_end=RouteClock::now();
    }
    {
      TraceHotWindow trace(TraceWindowKind::RouteBackpressure);
      const auto started=history_pairs ? RouteClock::now() : RouteClock::time_point{};
      assert(storage.try_submit_route_ready(87,*admitted.route_permit,0,31)==
             execution_projection::PartitionStorageSubmitStatusV1::Backpressure);
      if (history_pairs) timings.backpressure_submit=RouteClock::now()-started;
    }
    count_owner_allocations=false;
    assert(owner_allocations==0);
  }
  pause_worker.store(false,std::memory_order_release);
  const auto ready=wait_for<execution_projection::PartitionStorageCompletionV1>(
      [&] { return storage.try_poll(); });
  if (history_pairs) timings.ready.observed=RouteClock::now();
  assert(ready && ready->request_id==86 &&
         ready->kind==execution_projection::PartitionStorageRequestKindV1::RouteReady &&
         ready->status==
         execution_projection::PartitionStorageCompletionStatusV1::RouteReady);
  const auto claimed=wait_for<
      execution_projection::PartitionStorageCompletionV1>(
          [&] { return storage.try_poll(); });
  if (history_pairs) timings.claim.observed=RouteClock::now();
  assert(claimed && claimed->request_id==86 &&
         claimed->kind==execution_projection::PartitionStorageRequestKindV1::RouteClaim &&
         claimed->status==
         execution_projection::PartitionStorageCompletionStatusV1::RouteClaimed);
  if (time_gateway) assert(claims.pending()==1 && !gateway.try_poll());
  const auto gateway_only_start=std::chrono::steady_clock::now();
  if (time_gateway) pause_gateway_consumer.store(false,std::memory_order_release);
  const auto handoff=wait_for<gateway_sim::AsyncGatewayResponseV1>(
      [&] { return gateway.try_poll(); });
  const auto gateway_response=std::chrono::steady_clock::now();
  assert(handoff && handoff->plan.plan_id==86);
  const auto fill=gateway_sim::SimulatedGatewayV1::fill(
      handoff->plan,stream,2,702,602,31,4,100);
  assert(fill);
  const std::array subscriptions{runtime::MessageBusSubscriptionV2{
      stream.tenant_id,execution::kTradeReportMessageKindV1,1,
      stream.partition_key,stream.producer_id}};
  runtime::InProcessMessageBusV1 trade_bus(subscriptions);
  assert(trade_bus.bind_producer()==runtime::QueueStatusV1::Ok &&
         trade_bus.bind_consumer(0)==runtime::QueueStatusV1::Ok);
  {
    std::array<std::uint8_t,execution::kTradeReportMessagePayloadSizeV1> payload{};
    const auto valid=execution::encode_trade_report_message_v1(*fill,stream.epoch,payload);
    assert(valid);
    auto wrong_source=*valid;
    ++wrong_source.envelope.producer_id;
    assert(trade_bus.try_publish(wrong_source)==
           runtime::MessageBusPublishStatusV1::NoSubscriber);
    assert(trade_bus.front(0).status==runtime::QueueStatusV1::Empty);
  }
  const auto transfer_trade=[&](execution_projection::AsyncPartitionStorageOwnerV1& owner,
                                const execution::TradeReportV1& report) {
    if (!transport.empty()) {
      using Transfer=execution_projection::Grc2TradeTransferStatusV1;
      using Submit=execution_projection::PartitionStorageSubmitStatusV1;
      using Completion=execution_projection::PartitionStorageCompletionV1;
      if (transport=="unix") reject_wrong_source_bound_unix(owner,stream,report);
      if (transport=="authenticated-tcp")
        reject_wrong_authenticated_tcp(owner,stream);
      const auto submit_stream=[&](auto& receiver) {
        pause_observed.store(false,std::memory_order_release);
        pause_worker.store(true,std::memory_order_release);
        assert(wait_for<bool>([&]() -> std::optional<bool> {
          if (pause_observed.load(std::memory_order_acquire)) return true;
          return {};
        }));
        for (int i=0;i<2;++i)
          assert(owner.try_submit_non_economic(classified)==Submit::Accepted);
        {
          runtime::HotPathIoScopeV1 owner_scope;
          assert(receiver.transfer_one(owner)==Transfer::Backpressure);
        }
        pause_worker.store(false,std::memory_order_release);
        for (int i=0;i<2;++i) {
          const auto replayed=wait_for<Completion>([&] { return owner.try_poll(); });
          assert(replayed && replayed->request_id==classified.event_id &&
                 replayed->status==
                     execution_projection::PartitionStorageCompletionStatusV1::IngressReplay);
        }
        runtime::HotPathIoScopeV1 owner_scope;
        assert(receiver.transfer_one(owner)==Transfer::Submitted);
        assert(receiver.transfer_one(owner)==Transfer::Idle);
      };
      if (transport=="authenticated-tcp")
        transfer_authenticated_trade(stream,report,submit_stream);
      else transfer_stream_trade(stream,report,transport,submit_stream);
      return;
    }
    std::array<std::uint8_t,execution::kTradeReportMessagePayloadSizeV1> payload{};
    const auto message=execution::encode_trade_report_message_v1(report,stream.epoch,payload);
    assert(message &&
           trade_bus.try_publish(*message)==runtime::MessageBusPublishStatusV1::Published);
    const auto received=trade_bus.front(0);
    assert(received.status==runtime::QueueStatusV1::Ok &&
           owner.try_submit_trade_message(received.message)==
               execution_projection::PartitionStorageSubmitStatusV1::Accepted);
    assert(trade_bus.discard_front(0)==runtime::QueueStatusV1::Ok);
  };
  transfer_trade(storage,*fill);
  const auto fill_done=wait_for<
      execution_projection::PartitionStorageCompletionV1>(
          [&] { return storage.try_poll(); });
  assert(fill_done && fill_done->status==
         execution_projection::PartitionStorageCompletionStatusV1::IngressApplied &&
         fill_done->resolved);
  const auto applied=projection.apply(*fill_done->resolved);
  assert(applied.status==execution_projection::ApplyIngressStatusV1::Applied &&
         applied.cut && applied.cut->source.prefix.sequence==2 &&
         state.reserved_lots({1,10,99})==0 &&
         state.position_lots(1,10,99)==4 &&
         state.order_view(1,902)->executed==4);
  // The source moved beyond the cut in the old permit. Even a different
  // plan ID must not turn that permit into a new Ready or Gateway claim.
  assert(storage.try_submit_route_ready(88,*admitted.route_permit,0,31)==
         execution_projection::PartitionStorageSubmitStatusV1::Accepted);
  const auto stale_ready=wait_for<
      execution_projection::PartitionStorageCompletionV1>(
          [&] { return storage.try_poll(); });
  assert(stale_ready && stale_ready->status==
         execution_projection::PartitionStorageCompletionStatusV1::RouteUnavailable &&
         !gateway.try_poll() && claims.pending()==0);
  const trading_sim::RiskOmsCommandV1 command_c{
      2,12,*candidate_c.decision.intent,903,1,803};
  assert(gate.submit(command_c,*applied.cut).status==
         execution_projection::Grc2GateSubmitStatusV1::TransportAccepted);
  const auto causal_c=wait_for<
      execution_projection::PartitionStorageCompletionV1>(
          [&] { return storage.try_poll(); });
  assert(causal_c && causal_c->status==
         execution_projection::PartitionStorageCompletionStatusV1::CausalDurable);
  const auto admitted_c=gate.on_completion(*causal_c);
  assert(admitted_c.status==
         execution_projection::Grc2GateCompletionStatusV1::BusinessApplied &&
         admitted_c.route_permit && state.reserved_lots({1,10,99})==4);
  const auto ready_submit_start=std::chrono::steady_clock::now();
  assert(storage.try_submit_route_ready(87,*admitted_c.route_permit,1,31)==
         execution_projection::PartitionStorageSubmitStatusV1::Accepted);
  const auto ready_submit_end=std::chrono::steady_clock::now();
  const auto ready_c=wait_for<
      execution_projection::PartitionStorageCompletionV1>(
          [&] { return storage.try_poll(); });
  const auto ready_completion=std::chrono::steady_clock::now();
  assert(ready_c && ready_c->status==
         execution_projection::PartitionStorageCompletionStatusV1::RouteReady);
  storage.stop();
  gateway.stop();
  ems::GatewayClaimQueueV1 replay_claims(1);
  auto replay_config=config;
  replay_config.hooks.route_timing=nullptr;
  replay_config.hooks.route_timing_context=nullptr;
  replay_config.mode=
      execution_projection::PartitionStorageOpenModeV1::RecoverExisting;
  replay_config.route->gateway_queue=&replay_claims;
  const auto route_path=dir/"routes.gro2";
  const auto incomplete_path=dir/"missing-unknown.gro2";
  const auto saved_path=dir/"routes.saved.gro2";
  std::optional<ems::Gro2RecordV1> ready_b,ready_c_record;
  {
    ems::Gro2WalV1 original(
        route_path,ems::Gro2WalOpenModeV1::RecoverExisting);
    assert(original.healthy());
    ready_b=original.ready(86);
    ready_c_record=original.ready(87);
    assert(ready_b && ready_c_record && original.unknown(86)==true &&
           original.unknown(87)==false);
    if (history_pairs) {
      assert(std::filesystem::file_size(route_path)==
             (2*(*history_pairs)+3)*ems::Gro2FrameV1{}.size());
      if (*history_pairs)
        assert(original.unknown(kFirstSeededRoute)==true &&
               original.unknown(kFirstSeededRoute+*history_pairs-1)==true);
    }
  }
  {
    ems::Gro2WalV1 incomplete(incomplete_path);
    assert(incomplete.append_ready(*ready_b)==
           ems::Gro2ReadyStatusV1::Appended);
    assert(incomplete.append_ready(*ready_c_record)==
           ems::Gro2ReadyStatusV1::Appended);
  }
  std::filesystem::rename(route_path,saved_path);
  std::filesystem::rename(incomplete_path,route_path);
  {
    execution_projection::AsyncPartitionStorageOwnerV1 failed_recovery(
        replay_config,registry,*manifest);
    assert(failed_recovery.start()==
           execution_projection::PartitionStorageStartStatusV1::RouteUnavailable);
  }
  std::filesystem::remove(route_path);
  std::filesystem::rename(saved_path,route_path);
  // The failed startup must not consume the same Gateway queue's one-time
  // producer binding; the valid WAL can recover using replay_claims below.
  const auto reject_activation_swap=[&](const std::filesystem::path& target) {
    std::atomic<bool> pause_activation{true},activation_entered{};
    auto interrupted_config=replay_config;
    interrupted_config.hooks.pause_before_recovery_validation=
        &pause_activation;
    interrupted_config.hooks.recovery_validation_entered=
        &activation_entered;
    trading_sim::PreallocatedRiskOmsV1 interrupted_state(1,2,3,3,5,1,2,1);
    assert(interrupted_state.preload_limit({1,10,99},4));
    assert(interrupted_state.preload_order(
        {1,902,1,10,7,99,8,contracts::Side::Buy}));
    assert(interrupted_state.preload_order(
        {1,903,1,10,7,99,8,contracts::Side::Buy}));
    assert(interrupted_state.seal());
    trading_sim::AsyncRiskOmsJournalWorkerV1 interrupted_grc1(
        grc1_path,{7,11,*fingerprint},2,2,4);
    trading_sim::CommitGateV1 interrupted_old_gate(
        interrupted_state,
        trading_sim::make_grc1_worker_port(interrupted_grc1),7,11);
    execution_projection::AsyncPartitionStorageOwnerV1 interrupted_storage(
        interrupted_config,registry,*manifest);
    execution_projection::AppliedIngressProjectionV1 interrupted_projection(
        interrupted_state,stream,source_file);
    execution_projection::Grc2CommitGateV1 interrupted_gate(
        interrupted_state,interrupted_projection,interrupted_storage,
        binding,*predecessor);
    execution_projection::CausalRecoveryV1 interrupted_recovery(
        interrupted_state,interrupted_old_gate,interrupted_grc1,
        interrupted_storage,interrupted_projection,interrupted_gate,binding,
        route_path,registry,*manifest);
    auto swapped_path=target;
    swapped_path+=".activation-swapped";
    std::thread swap_during_activation([&] {
      const auto deadline=std::chrono::steady_clock::now()+
          std::chrono::seconds(5);
      while (!activation_entered.load(std::memory_order_acquire) &&
             std::chrono::steady_clock::now()<deadline)
        std::this_thread::yield();
      assert(activation_entered.load(std::memory_order_acquire));
      std::filesystem::rename(target,swapped_path);
      std::ofstream(target).close();
      pause_activation.store(false,std::memory_order_release);
    });
    const auto interrupted_status=interrupted_recovery.recover();
    swap_during_activation.join();
    assert(interrupted_status==
           execution_projection::CausalRecoveryStatusV1::ActivationFailed);
    std::filesystem::remove(target);
    std::filesystem::rename(swapped_path,target);
  };
  reject_activation_swap(route_path);
  reject_activation_swap(dir/"decision.gqd");
  reject_activation_swap(dir/"reference.grf");
  // Activation failure must also leave replay_claims free for a retry.
  trading_sim::PreallocatedRiskOmsV1 replay_state(1,2,3,3,5,1,2,1);
  assert(replay_state.preload_limit({1,10,99},4));
  assert(replay_state.preload_order(
      {1,902,1,10,7,99,8,contracts::Side::Buy}));
  assert(replay_state.preload_order(
      {1,903,1,10,7,99,8,contracts::Side::Buy}));
  assert(replay_state.seal());
  trading_sim::AsyncRiskOmsJournalWorkerV1 replay_grc1(
      grc1_path,{7,11,*fingerprint},2,2,4);
  trading_sim::CommitGateV1 replay_old_gate(
      replay_state,trading_sim::make_grc1_worker_port(replay_grc1),7,11);
  execution_projection::AsyncPartitionStorageOwnerV1 replay_storage(
      replay_config,registry,*manifest);
  execution_projection::AppliedIngressProjectionV1 replay_projection(
      replay_state,stream,source_file);
  execution_projection::Grc2CommitGateV1 replay_gate(
      replay_state,replay_projection,replay_storage,binding,*predecessor);
  execution_projection::CausalRecoveryV1 recovery(
      replay_state,replay_old_gate,replay_grc1,replay_storage,
      replay_projection,replay_gate,binding,dir/"routes.gro2",registry,
      *manifest);
  using Capture=execution_projection::CausalRecoveryCaptureV1;
  assert(recovery.recover(verify_settlement ? Capture::SettlementEvidence : Capture::Disabled)==
         execution_projection::CausalRecoveryStatusV1::Ready);
  const auto* good_batch=recovery.settlement_evidence();
  assert((good_batch!=nullptr)==verify_settlement);
  const settlement::CausalSettlementInboxSourceV1 inbox_source{stream,source_file};
  const auto inbox_path=dir/"before-quarantine.gsi";
  if (good_batch) {
    settlement::DurableSettlementInboxV1 inbox(inbox_path,18,inbox_source,
        settlement::SettlementInboxOpenModeV1::CreateNew);
    assert(inbox.deliver(*good_batch).status==settlement::SettlementInboxStatusV1::Committed);
  }
  const auto read_inbox=[&] {
    std::ifstream input(inbox_path,std::ios::binary);
    return std::vector<char>(std::istreambuf_iterator<char>(input),{});
  };
  const auto prior_inbox=verify_settlement ? read_inbox() : std::vector<char>{};
  assert(replay_state.reserved_lots({1,10,99})==4 &&
         replay_state.position_lots(1,10,99)==4 &&
         replay_state.order_view(1,902)->executed==4 &&
         replay_claims.pending()==0);
  const auto recovered_permit=recovery.recovered_route_permit(2);
  assert(recovered_permit &&
         recovered_permit->ack().record.sequence==2 &&
         recovered_permit->admission().token==
             admitted_c.route_permit->admission().token);
  std::atomic<bool> wrong_thread_permit{true};
  std::thread wrong_thread([&] {
    wrong_thread_permit.store(
        recovery.recovered_route_permit(2).has_value(),
        std::memory_order_release);
  });
  wrong_thread.join();
  assert(!wrong_thread_permit.load(std::memory_order_acquire));
  std::atomic<bool> pause_replay_gateway{true};
  gateway_sim::AsyncSimulatedGatewayV1 replay_gateway(
      replay_claims,1,&pause_replay_gateway,nullptr,nullptr,31);
  assert(replay_gateway.start()==
         gateway_sim::AsyncGatewayStartStatusV1::Ready);
  assert(replay_gateway.bind_response_owner() &&
         !replay_gateway.try_poll());
  // Neither replay evidence nor a live permit copied from the previous
  // owner can promote a recovered Ready to Unknown or send a Gateway claim.
  const auto before_replay=read_fixture_bytes(route_path);
  for (const auto& permit:{*recovered_permit,*admitted_c.route_permit}) {
    using Submit=execution_projection::PartitionStorageSubmitStatusV1;
    using Completion=execution_projection::PartitionStorageCompletionV1;
    using Status=execution_projection::PartitionStorageCompletionStatusV1;
    assert(replay_storage.try_submit_route_claim(87,permit,1,31)==Submit::Accepted);
    const auto claim=wait_for<Completion>([&] { return replay_storage.try_poll(); });
    assert(claim && claim->status==Status::RouteUnavailable);
    assert(replay_storage.try_submit_route_ready(87,permit,1,31)==Submit::Accepted);
    const auto ready=wait_for<Completion>([&] { return replay_storage.try_poll(); });
    assert(ready && ready->status==Status::RouteUnavailable &&
           replay_claims.pending()==0 && !replay_gateway.try_poll() &&
           read_fixture_bytes(route_path)==before_replay &&
           replay_state.reserved_lots({1,10,99})==4);
  }
  pause_replay_gateway.store(false,std::memory_order_release);
  if (std::getenv("GTRADER_GRC2_LATENCY_REPORT")) {
    const auto ns=[](auto start,auto end) {
      return std::chrono::duration_cast<std::chrono::nanoseconds>(
          end-start).count();
    };
    std::fprintf(stderr,
        "grc2_route_latency_ns projection=%lld grc2_submit=%lld "
        "grc2_completion=%lld submit=%lld ready=%lld gateway=%lld "
        "gateway_only=%lld\n",
        static_cast<long long>(ns(projection_start,projection_end)),
        static_cast<long long>(ns(grc2_submit_start,grc2_submit_end)),
        static_cast<long long>(ns(grc2_completion_start,grc2_completion_end)),
        static_cast<long long>(ns(ready_submit_start,ready_submit_end)),
        static_cast<long long>(ns(ready_submit_start,ready_completion)),
        static_cast<long long>(ns(claim_submit_start,gateway_response)),
        static_cast<long long>(ns(gateway_only_start,gateway_response)));
  }
  auto wrong_session=gateway_sim::SimulatedGatewayV1::fill(
      handoff->plan,stream,3,703,603,31,1,100);
  assert(wrong_session);
  wrong_session->venue_session_id=32;
  std::array<std::uint8_t,execution::kTradeReportMessagePayloadSizeV1> wire{};
  const auto wrong_epoch=execution::encode_trade_report_message_v1(
      *wrong_session,stream.epoch+1,wire);
  assert(wrong_epoch && replay_storage.try_submit_trade_message(*wrong_epoch)==
         execution_projection::PartitionStorageSubmitStatusV1::Invalid);
  transfer_trade(replay_storage,*wrong_session);
  const auto rejected=wait_for<
      execution_projection::PartitionStorageCompletionV1>(
          [&] { return replay_storage.try_poll(); });
  assert(rejected && rejected->status==
         execution_projection::PartitionStorageCompletionStatusV1::Unavailable &&
         !rejected->resolved && replay_storage.faulted() &&
         replay_state.reserved_lots({1,10,99})==4 &&
         replay_state.position_lots(1,10,99)==4 &&
         replay_state.order_view(1,902)->executed==4 &&
         replay_state.order_view(1,903)->executed==0);
  replay_storage.stop();
  replay_gateway.stop();
  execution::ExecutionIngressJournal reopened(ingress_path,stream,{},
      execution::IngressOpenMode::RecoverExisting,source_file);
  const auto raw=reopened.unclassified_raw_report();
  const auto raw_cut=reopened.validated_unclassified_raw_cut();
  assert(!reopened.healthy() && reopened.recovery_status()==
         execution::JournalRecoveryStatus::UnclassifiedRaw &&
         reopened.ledger().snapshot().empty() &&
         !reopened.validated_complete_prefix_cut());
  assert(raw && raw->execution_id==wrong_session->execution_id &&
         raw->venue_session_id==wrong_session->venue_session_id &&
         raw->envelope.correlation_id==wrong_session->envelope.correlation_id &&
         raw_cut && raw_cut->sequence==3 && raw_cut->event_id==703);
  assert(rejected->ingress && !rejected->ingress->cut &&
         rejected->ingress->status==
             execution::AsyncIngressCompletionStatusV1::RawDurableUnclassified &&
         rejected->ingress->result.ack==execution::AckLevel::DurableCommitted);
  execution_projection::AsyncPartitionStorageOwnerV1 quarantined(
      replay_config,registry,*manifest);
  trading_sim::PreallocatedRiskOmsV1 quarantined_state(1,2,3,3,5,1,2,1);
  assert(quarantined_state.preload_limit({1,10,99},4));
  assert(quarantined_state.preload_order(
      {1,902,1,10,7,99,8,contracts::Side::Buy}));
  assert(quarantined_state.preload_order(
      {1,903,1,10,7,99,8,contracts::Side::Buy}));
  assert(quarantined_state.seal());
  trading_sim::AsyncRiskOmsJournalWorkerV1 quarantined_grc1(
      grc1_path,{7,11,*fingerprint},2,2,4);
  trading_sim::CommitGateV1 quarantined_old_gate(
      quarantined_state,trading_sim::make_grc1_worker_port(quarantined_grc1),7,11);
  execution_projection::AppliedIngressProjectionV1 quarantined_projection(
      quarantined_state,stream,source_file);
  execution_projection::Grc2CommitGateV1 quarantined_gate(
      quarantined_state,quarantined_projection,quarantined,binding,*predecessor);
  execution_projection::CausalRecoveryV1 quarantined_recovery(
      quarantined_state,quarantined_old_gate,quarantined_grc1,quarantined,
      quarantined_projection,quarantined_gate,binding,route_path,registry,*manifest);
  assert(quarantined_recovery.recover(
             execution_projection::CausalRecoveryCaptureV1::SettlementEvidence)==
         execution_projection::CausalRecoveryStatusV1::SourceUnavailable &&
         !quarantined_recovery.settlement_evidence());
  if (verify_settlement) {
    assert(!prior_inbox.empty() && read_inbox()==prior_inbox);
    settlement::DurableSettlementInboxV1 inbox(inbox_path,18,inbox_source);
    const auto lines=inbox.latest_lines();
    assert(lines && lines->size()==1 && lines->front().original.execution_id==602);
    assert(inbox.deliver(*good_batch).status==settlement::SettlementInboxStatusV1::Replay &&
           read_inbox()==prior_inbox);
  }
  assert(quarantined.recovered_ingress().empty() &&
         quarantined.recovered_resolved().empty() &&
         quarantined.recovered_source_cuts().empty());
  trading_sim::Grc2SourceWitnessV1 source_witness(
      trading_sim::grc2_source_witness_path_v1(grc1_path),binding,
      trading_sim::Grc2SourceWitnessOpenModeV1::RecoverExisting);
  const auto last_witness=source_witness.high_water();
  const auto& classified_prefix=fill_done->ingress->cut->prefix;
  assert(last_witness && last_witness->sequence==2 &&
         last_witness->byte_size==classified_prefix.byte_size &&
         last_witness->prefix_crc32==classified_prefix.crc32);
  if (history_pairs) timings.report(*history_pairs);
  std::filesystem::remove_all(dir);
}
}

int main(int argc,char** argv) {
  if (argc==2 && std::string_view(argv[1])=="--gro2-storage-child-v1")
    return gtrader::ems::run_gro2_storage_child_v1();
  const auto mode=argc>1 ? std::string_view(argv[1]) : std::string_view{};
  if (argc==2 && mode=="--gro2-soak-crypto") {
    std::array<std::uint8_t,32> digest{};
    return runtime::plugin_sha256_bytes_v1(ems::Gro2FrameV1{},digest) ? 0 : 77;
  }
  if (mode=="large-archive-corruption" || mode=="packed-archive-corruption") {
    std::array<std::uint8_t,32> digest{};
    if (!runtime::plugin_sha256_bytes_v1(ems::Gro2FrameV1{},digest)) return 77;
    g_packed_history=mode=="packed-archive-corruption";
    const auto dir=std::filesystem::temp_directory_path()/
        ("gro2-corrupt-"+std::to_string(::getpid()));
    assert(std::filesystem::create_directory(dir));
    const auto source=g_packed_history ? dir/"packed"/"routes" : dir/"routes";
    g_soak_history_pairs=32768;
    g_soak_archive_frames=1024;
    {
      const auto history=create_soak_route_history(source,64);
      ems::Gro2WalV1 wal(history.retirement,ems::Gro2WalOpenModeV1::RecoverExisting);
      assert(wal.healthy());
      const auto replica=g_packed_history ? dir/"packed"/"archive"/"0.gro2" :
                                          dir/"soak-archive"/"37.gro2";
      if (g_packed_history) {
        assert(!ems::Gro2WalV1(source,ems::Gro2WalOpenModeV1::RecoverExisting).healthy());
        const auto id=kFirstSeededRoute+g_soak_history_pairs-1;
        const auto evidence=wal.capture_unknown(id);
        const auto split=ems::recover_gro2_split_unknown_v1(history.retirement.snapshot,id);
        assert(evidence && split && evidence->unknown_offset==
               (2*g_soak_history_pairs-1)*ems::Gro2FrameV1{}.size() &&
               split->unknown_offset==evidence->unknown_offset &&
               wal.append_unknown(id)==ems::Gro2UnknownStatusV1::AlreadyUnknown);
      }
      for (const auto& path:{replica,source}) {
        struct stat initial_mode{};
        assert(::stat(path.c_str(),&initial_mode)==0 && ::chmod(path.c_str(),0600)==0);
        const int fd=::open(path.c_str(),O_RDWR|O_CLOEXEC);
        assert(::chmod(path.c_str(),initial_mode.st_mode&0777)==0);
        std::uint8_t original{};
        assert(fd>=0 && ::pread(fd,&original,1,101)==1);
        const auto altered=static_cast<std::uint8_t>(original^1U);
        assert(::pwrite(fd,&altered,1,101)==1 && ::fsync(fd)==0);
        assert(!wal.healthy());
        assert(!wal.capture_unknown(kFirstSeededRoute) &&
               wal.append_unknown(kFirstSeededRoute)==ems::Gro2UnknownStatusV1::Unavailable);
        assert(::pwrite(fd,&original,1,101)==1 && ::fsync(fd)==0 && ::close(fd)==0);
        assert(wal.healthy());
      }
    }
    std::filesystem::remove_all(dir);
    return 0;
  }
  const bool reserved_ingress=mode=="owner-loop-reserved-fault-before-ingress-completion";
  const bool reserved_fault=reserved_ingress || mode=="owner-loop-reserved-fault-before-gateway";
  const bool parallel_ingress=reserved_ingress || mode=="owner-loop-quorum-readers-fault-before-ingress-completion";
  const bool parallel_fault=reserved_fault || parallel_ingress || mode=="owner-loop-quorum-readers-fault-before-gateway";
  const bool tiered_ingress=mode=="owner-loop-tiered-fault-before-ingress-completion";
  const bool ingress_fault=parallel_ingress || mode=="owner-loop-quorum-tip-fault-before-ingress-completion" ||
                           mode=="owner-loop-quorum-fault-before-ingress-completion" ||
                           tiered_ingress;
  const bool tiered_fault=mode=="owner-loop-tiered-fault-before-gateway" || tiered_ingress;
  const bool quorum_fault=parallel_fault || mode=="owner-loop-quorum-tip-fault-before-gateway" ||
                          mode=="owner-loop-quorum-fault-before-gateway" ||
                          tiered_fault || ingress_fault;
  g_monitor_loss=mode=="owner-loop-monitor-loss";
  g_seal_timeout=mode=="owner-loop-monitor-seal-timeout";
  if (mode=="owner-loop-monitor-queued-source") g_queued_event=QueuedEvent::Source;
  if (mode=="owner-loop-monitor-queued-replica") g_queued_event=QueuedEvent::Replica;
  if (mode=="owner-loop-monitor-queued-seal") g_queued_event=QueuedEvent::Seal;
  if (mode=="owner-loop-monitor-queued-mirror") g_queued_event=QueuedEvent::Mirror;
  g_revoke_offer=g_queued_event!=QueuedEvent::None || mode=="owner-loop-monitor-revoke-offer";
  g_checked_monitor=g_revoke_offer || mode=="owner-loop-monitor-check-timeout";
  g_monitor_seal=g_checked_monitor || g_seal_timeout || mode=="owner-loop-monitor-seal";
  g_monitor_event=g_monitor_seal || mode=="owner-loop-monitor-event";
  g_monitor_completion=mode=="owner-loop-monitor-completion";
  g_monitor_recovery=mode=="owner-loop-monitor-recovery";
  g_monitor_stall=mode=="owner-loop-monitor-stall";
  g_external_monitor=g_monitor_stall || g_monitor_event || g_monitor_loss || mode=="owner-loop-monitor-report";
  g_parallel_history=parallel_fault || g_monitor_completion || g_monitor_recovery || g_external_monitor || mode=="owner-loop-readers-crash" || mode=="owner-loop-readers-event";
  g_tip_soak=mode=="owner-loop-quorum-tip-fault-before-ingress-completion" ||
      mode=="owner-loop-quorum-tip-fault-before-gateway" || g_parallel_history || mode=="owner-loop-tip-crash" || mode=="owner-loop-tip-event";
  g_local_owner_crash=g_monitor_recovery || mode=="owner-loop-local-owner-crash" ||
      mode=="owner-loop-tip-crash" || mode=="owner-loop-readers-crash";
  g_sealed_fault=mode=="owner-loop-sealed-event" ||
      mode=="owner-loop-tip-event" || mode=="owner-loop-readers-event";
  g_protected_fault=g_sealed_fault || mode=="owner-loop-protected-fault";
  g_local_storage_fault=g_monitor_completion || g_external_monitor || g_local_owner_crash || g_protected_fault || mode=="owner-loop-local-storage-fault";
  if (mode=="owner-loop-process-witness-before-gateway" || quorum_fault || g_local_storage_fault) {
    // Each injection requires a fresh quorum namespace with the same policy.
    const auto configure_fault=[&] {
      if (argc!=4) return 2;
      if (const auto status=configure_soak_quorum(argv[2],argv[3])) return status;
      g_soak_quorum->reserved_append=reserved_fault;
      if (tiered_fault) g_soak_quorum->archive_window_ms=5000;
      assert(g_soak_quorum->archive_window_ms==(tiered_fault ? 5000u : 0u));
      return 0;
    };
    if (quorum_fault) {
      if (const auto status=configure_fault()) return status;
    } else if (argc!=2) return 2;
    std::array<std::uint8_t,32> digest{};
    if (!runtime::plugin_sha256_bytes_v1(ems::Gro2FrameV1{},digest)) return 77;
    if (!g_local_storage_fault) ems::enable_gro2_storage_host_v1();
    g_packed_history=g_varied_history=g_soak_witness=true;
    g_soak_process=!g_local_storage_fault;
    g_soak_active_segment_frames=ingress_fault ? 4 : 1;
    worker_economic_route_flow(ingress_fault ? WorkerFlow::OwnerQuorumFaultBeforeIngressCompletion :
                                              WorkerFlow::OwnerProcessFaultBeforeGateway);
    if (ingress_fault) {
      for (const auto mode:{FenceWait::Unhooked,FenceWait::PauseOnly,FenceWait::NotifyOnly}) {
        if (const auto status=configure_fault()) return status;
        g_fence_wait=mode;
        worker_economic_route_flow(WorkerFlow::OwnerProcessFaultBeforeGateway);
      }
      g_fence_wait=FenceWait::Off;
      // Revoke each independent input after candidate lookup. A concurrent
      // damaged Unknown must still be detected and quarantined.
      for (auto input:{ReportEvidence::Manifest,ReportEvidence::Registry,
                       ReportEvidence::Decision,ReportEvidence::Reference}) {
        g_report_evidence=input;
        for (auto stage:{PlanPause::Resolution,PlanPause::Binding}) {
          for (auto fault:{PlanFault::External,PlanFault::ExternalAndRoute}) {
            if (const auto status=configure_fault()) return status;
            g_ingress_pause=stage;
            g_plan_fault=fault;
            worker_economic_route_flow(WorkerFlow::OwnerQuorumFaultBeforeIngressCompletion);
          }
        }
      }
      g_report_evidence=ReportEvidence::Anchor;
      for (const auto stage:{PlanPause::Reservation,PlanPause::Publication,
                             PlanPause::Binding,PlanPause::Resolution}) {
        for (const auto fault:{PlanFault::Revocation,PlanFault::Route,
                               PlanFault::ExternalAndRoute,PlanFault::External}) {
          // Revocation takes the same fence and is tested before lock acquisition.
          if (stage==PlanPause::Publication && fault==PlanFault::Revocation) continue;
          if (const auto status=configure_fault()) return status;
          g_ingress_pause=stage;
          g_plan_fault=fault;
          worker_economic_route_flow(stage==PlanPause::Reservation || stage==PlanPause::Publication ?
              WorkerFlow::OwnerProcessFaultBeforeGateway :
              WorkerFlow::OwnerQuorumFaultBeforeIngressCompletion);
        }
      }
    }
    return 0;
  }
  if (mode=="owner-loop-soak") {
    if (argc<4 || (argc>7 && argc!=9)) return 2;
    std::uint64_t duration_seconds{},rate_pairs_per_second{};
    const std::string_view duration_text=argv[2],rate_text=argv[3];
    const auto duration_parse=std::from_chars(duration_text.data(),
        duration_text.data()+duration_text.size(),duration_seconds);
    const auto rate_parse=std::from_chars(rate_text.data(),
        rate_text.data()+rate_text.size(),rate_pairs_per_second);
    if (duration_parse.ec!=std::errc{} ||
        duration_parse.ptr!=duration_text.data()+duration_text.size() ||
        rate_parse.ec!=std::errc{} ||
        rate_parse.ptr!=rate_text.data()+rate_text.size() ||
        duration_seconds==0 || duration_seconds>3600 ||
        rate_pairs_per_second==0 || rate_pairs_per_second>100 ||
        duration_seconds*rate_pairs_per_second>kMaxSoakPairs) return 2;
    if (argc>=6) {
      const std::string_view history=argv[5];
      const auto end=history.data()+history.size();
      const auto parsed=std::from_chars(history.data(),end,g_soak_history_pairs);
      if (parsed.ec!=std::errc{} || parsed.ptr!=end ||
          g_soak_history_pairs==0 || g_soak_history_pairs>kMaxPackedHistoryPairs) return 2;
      g_soak_archive_frames=128;
      if (argc>=7) {
        const std::string_view frames=argv[6];
        g_defer_refresh=frames=="packed-varied-window";
        g_storage_trace=g_defer_refresh || frames=="packed-varied-lease-trace" || frames=="packed-varied-readers-trace";
        g_storage_phases=g_storage_trace || frames=="packed-varied-tip-phases";
        g_timer_monitor=frames=="packed-varied-timer-monitor";
        g_checked_monitor=g_timer_monitor || frames=="packed-varied-checked-monitor";
        g_track_soak=g_checked_monitor || frames=="packed-varied-seal-monitor" || frames=="packed-varied-tracked-window";
        if (frames=="packed-varied-tracked-window") {
          g_defer_refresh=true;
          g_storage_trace=g_storage_phases=true;
        }
        g_monitor_lease=g_track_soak || frames=="packed-varied-lease" || frames=="packed-varied-lease-trace";
        g_monitor_soak=g_monitor_lease || frames=="packed-varied-monitor";
        const bool reserved_window=frames=="packed-varied-reserved-window";
        const bool trace_reserved=frames=="packed-varied-reserved-trace";
        const bool reserved=reserved_window || trace_reserved || frames=="packed-varied-reserved";
        if (trace_reserved || reserved_window) g_storage_trace=g_storage_phases=true;
        if (reserved_window) g_defer_refresh=true;
        const bool quorum_readers=reserved || frames=="packed-varied-quorum-readers";
        g_parallel_history=quorum_readers || g_monitor_soak || g_storage_trace || frames=="packed-varied-readers";
        g_tip_soak=frames=="packed-varied-quorum-tip" || g_parallel_history || g_storage_phases || frames=="packed-varied-tip";
        g_protected_soak=g_monitor_soak || frames=="packed-varied-protected";
#if !defined(__APPLE__)
        if (g_protected_soak) return 77;
#endif
        const bool tiered=frames=="packed-varied-tiered";
        const bool quorum=quorum_readers || frames=="packed-varied-quorum-tip" || frames=="packed-varied-quorum" || tiered;
        if (quorum!=(argc==9)) return 2;
        if (quorum) {
          if (const auto status=configure_soak_quorum(argv[7],argv[8])) return status;
          g_soak_quorum->reserved_append=reserved;
          if (tiered) g_soak_quorum->archive_window_ms=5000;
        }
        g_soak_process=frames=="packed-varied-process" || quorum;
        if (frames=="packed" || frames=="packed-varied" ||
            frames=="packed-varied-witness" || g_protected_soak || g_tip_soak || g_soak_process) {
          g_packed_history=true;
          g_varied_history=frames!="packed";
          g_soak_witness=frames=="packed-varied-witness" || g_protected_soak || g_tip_soak || g_soak_process;
        } else {
          const auto last=frames.data()+frames.size();
          const auto geometry=std::from_chars(frames.data(),last,g_soak_archive_frames);
          if (geometry.ec!=std::errc{} || geometry.ptr!=last ||
              !g_soak_archive_frames || g_soak_archive_frames>16'384) return 2;
        }
      }
      if (!g_packed_history && g_soak_history_pairs>32'768) return 2;
    }
    if (argc>=5) {
      const std::string_view frames=argv[4];
      const auto geometry=std::from_chars(
          frames.data(),frames.data()+frames.size(),g_soak_active_segment_frames);
      if (geometry.ec!=std::errc{} || geometry.ptr!=frames.data()+frames.size() ||
          g_soak_active_segment_frames==0 || g_soak_active_segment_frames>16'384)
        return 2;
    }
    std::array<std::uint8_t,32> digest{};
    if (!runtime::plugin_sha256_bytes_v1(ems::Gro2FrameV1{},digest)) return 77;
    if (g_soak_process) gtrader::ems::enable_gro2_storage_host_v1();
    g_persistent_worker_pairs=static_cast<std::size_t>(
        duration_seconds*rate_pairs_per_second);
    g_soak_rate_pps=rate_pairs_per_second;
    worker_economic_route_flow(WorkerFlow::OwnerBatched);
    return 0;
  }
  if (mode=="route-history" || mode=="route-retained-history") {
    std::size_t pairs{};
    const bool retained=mode=="route-retained-history";
    if (argc!=(retained ? 4 : 3)) return 2;
    const std::string_view value=argv[2];
    const auto parsed=std::from_chars(value.data(),value.data()+value.size(),pairs);
    if (parsed.ec!=std::errc{} || parsed.ptr!=value.data()+value.size() || pairs>50'000)
      return 2;
    if (retained) {
      std::size_t frames{};
      const std::string_view geometry=argv[3];
      const auto size=std::from_chars(geometry.data(),geometry.data()+geometry.size(),frames);
      if (size.ec!=std::errc{} || size.ptr!=geometry.data()+geometry.size() ||
          frames<4 || frames>16'384) return 2;
      worker_economic_route_flow(WorkerFlow::OwnerRecovery,{},CandidateMode::Historical,
          false,{},{},pairs,true,false,RetainedRotation::Unknown,frames,true);
      return 0;
    }
    worker_economic_route_flow(WorkerFlow::Manual,{},CandidateMode::Historical,
                              false,{},{},pairs);
    return 0;
  }
  if ((argc==12 || argc==13) &&
      std::string_view(argv[1])=="owner-common-fenced") {
    std::vector<std::filesystem::path> approvals{
        argv[4],argv[5],argv[6],argv[7]};
    if (argc==13) approvals.emplace_back(argv[8]);
    const int offset=argc==13 ? 1 : 0;
    worker_economic_route_flow(WorkerFlow::Manual,{},
        CandidateMode::CommonFenced,false,{},
        CommonArtifacts{argv[2],argv[3],
            std::move(approvals),argv[8+offset],argv[9+offset],
            argv[10+offset],argv[11+offset]});
    return 0;
  }
  if (argc==7 && std::string_view(argv[1])=="owner-common-ready") {
    worker_economic_route_flow(WorkerFlow::Manual,{},
        CandidateMode::CommonReady,false,{},
        CommonArtifacts{argv[2],argv[3],{argv[4],argv[5],argv[6]}});
    return 0;
  }
  if (argc==4) {
    const std::string_view mode(argv[1]);
    if (mode=="owner-loop-full-execution-capacity")
      worker_economic_route_flow(WorkerFlow::OwnerLiveRecovery,{},
          CandidateMode::LiveFullExecutionCapacity,true,RolloutArtifacts{argv[2],argv[3]});
    else if (mode=="owner-loop-revoked-durable-fill")
      worker_economic_route_flow(WorkerFlow::OwnerLiveRecovery,{},
          CandidateMode::LiveRevokedFill,true,RolloutArtifacts{argv[2],argv[3]});
    else if (mode=="owner-loop-interrupted-fill-intent")
      worker_economic_route_flow(WorkerFlow::OwnerLiveRecovery,{},
          CandidateMode::LiveInterruptedFillIntent,true,RolloutArtifacts{argv[2],argv[3]});
    else if (mode=="owner-loop-missing-fill-hold")
      worker_economic_route_flow(WorkerFlow::OwnerLiveRecovery,{},
          CandidateMode::LiveMissingFillHold,true,RolloutArtifacts{argv[2],argv[3]});
    else if (mode=="owner-loop-interrupted-durable-fill")
      worker_economic_route_flow(WorkerFlow::OwnerLiveRecovery,{},
          CandidateMode::LiveInterruptedDurableFill,true,RolloutArtifacts{argv[2],argv[3]});
    else if (mode=="owner-loop-durable-fill") {
      worker_economic_route_flow(WorkerFlow::OwnerLiveRecovery,{},
          CandidateMode::LiveDurableFill,true,RolloutArtifacts{argv[2],argv[3]});
      const std::array<std::uint8_t,1> probe{1};
      std::array<std::uint8_t,32> digest{};
      if (!std::getenv("GTRADER_TRACE_DURABLE_RISK") && !measure_risk_owner_latency() &&
          runtime::plugin_sha256_bytes_v1(probe,digest)) {
        for (const bool revoke:{false,true})
          worker_economic_route_flow(WorkerFlow::OwnerLiveRecovery,{},
              CandidateMode::LiveDurableFill,true,RolloutArtifacts{argv[2],argv[3]},
              {},{},true,revoke,RetainedRotation::Unknown);
      }
    }
    else if (mode=="owner-promoted-over-limit")
      worker_economic_route_flow(WorkerFlow::Manual,{},
          CandidateMode::PromotedOverLimit,false,RolloutArtifacts{argv[2],argv[3]});
    else if (mode=="owner-loop-governed-recovery")
      worker_economic_route_flow(WorkerFlow::OwnerLiveRecovery,{},
          CandidateMode::Live,true,RolloutArtifacts{argv[2],argv[3]});
    else {
      assert(mode=="owner-promoted-ready" ||
             mode=="owner-promoted-grouped-recovery" ||
             mode=="owner-promoted-active-correction" ||
             mode=="owner-promoted-active-replace" ||
             mode=="owner-promoted-successive-corrections" ||
             mode=="owner-promoted-successive-correction-recovery" ||
             mode=="owner-promoted-correction-capacity" ||
             mode=="owner-promoted-correction-revoked" ||
             mode=="owner-promoted-correction-route-revoked" ||
             mode=="owner-promoted-correction-anchor-revoked" ||
             mode=="owner-promoted-correction-witness-revoked" ||
             mode=="owner-promoted-ingress-tamper" ||
             mode=="owner-promoted-wrong-session");
      worker_economic_route_flow(WorkerFlow::Manual,{},
          mode=="owner-promoted-ready" ? CandidateMode::PromotedReady :
          mode=="owner-promoted-grouped-recovery" ?
              CandidateMode::PromotedGroupedRecovery :
          mode=="owner-promoted-active-correction" ?
              CandidateMode::PromotedActiveCorrection :
          mode=="owner-promoted-active-replace" ?
              CandidateMode::PromotedActiveReplace :
          mode=="owner-promoted-successive-corrections" ?
              CandidateMode::PromotedSuccessiveCorrections :
          mode=="owner-promoted-successive-correction-recovery" ?
              CandidateMode::PromotedSuccessiveCorrectionRecovery :
          mode=="owner-promoted-correction-capacity" ?
              CandidateMode::PromotedCorrectionCapacity :
          mode=="owner-promoted-correction-revoked" ?
              CandidateMode::PromotedCorrectionRevoked :
          mode=="owner-promoted-correction-route-revoked" ?
              CandidateMode::PromotedCorrectionRouteRevoked :
          mode=="owner-promoted-correction-anchor-revoked" ?
              CandidateMode::PromotedCorrectionAnchorRevoked :
          mode=="owner-promoted-correction-witness-revoked" ?
              CandidateMode::PromotedCorrectionWitnessRevoked :
          mode=="owner-promoted-ingress-tamper" ?
              CandidateMode::PromotedIngressTamper :
              CandidateMode::PromotedWrongSession,false,
          RolloutArtifacts{argv[2],argv[3]});
    }
    return 0;
  }
  if (argc==2) {
    const std::array<std::pair<std::string_view,CandidateMode>,8> modes{{
        {"live-candidate",CandidateMode::Live},
        {"live-candidate-wrong-epoch",CandidateMode::WrongEpoch},
        {"live-candidate-replaced-before-claim",CandidateMode::ReplacedBeforeClaim},
        {"live-candidate-replaced-before-ingress",CandidateMode::ReplacedBeforeIngress},
        {"live-candidate-restart-before-claim",CandidateMode::RestartBeforeClaim},
        {"live-candidate-restart-after-claim",CandidateMode::RestartAfterClaim},
        {"live-candidate-resume-before-claim",CandidateMode::LiveRestartBeforeClaim},
        {"live-candidate-resume-after-claim",CandidateMode::LiveRestartAfterClaim}}};
    for (const auto& [name,mode]:modes) {
      if (name!=argv[1]) continue;
      worker_economic_route_flow(WorkerFlow::Manual,{},mode);
      return 0;
    }
    const std::string_view scenario=argv[1];
    if (scenario=="unix" || scenario=="tcp" ||
        scenario=="authenticated-tcp") {
      worker_economic_route_flow(WorkerFlow::Manual,scenario);
    } else if (scenario=="causal-settlement-wrong-session") {
      worker_economic_route_flow(WorkerFlow::Manual,{},CandidateMode::Historical,true);
    } else if (scenario=="causal-settlement-live") {
      worker_economic_route_flow(WorkerFlow::OwnerLive,{},CandidateMode::Live,true);
    } else if (scenario=="causal-settlement-live-restart") {
      worker_economic_route_flow(WorkerFlow::OwnerLiveRecovery,{},CandidateMode::Live,true);
    } else if (scenario=="owner-loop") {
      worker_economic_route_flow(WorkerFlow::OwnerSuccess);
    } else if (scenario=="owner-loop-memory-sidecar") {
      g_compare_memory=true;
      g_persistent_worker_pairs=test::MemoryFixture::count;
      g_soak_active_segment_frames=128;
      worker_economic_route_flow(WorkerFlow::OwnerBatched);
    } else if (scenario=="owner-loop-batched") {
      worker_economic_route_flow(WorkerFlow::OwnerBatched);
    } else if (scenario=="owner-loop-hosted") {
      worker_economic_route_flow(WorkerFlow::OwnerHosted);
    } else if (scenario=="owner-loop-hosted-auto-rotation") {
      worker_economic_route_flow(WorkerFlow::OwnerHosted,{},CandidateMode::Historical,
          false,{},{},{},true,false,RetainedRotation::Unknown);
    } else if (scenario=="owner-loop-retained-crash-before-gateway") {
      worker_economic_route_flow(WorkerFlow::OwnerRecovery,{},CandidateMode::Historical,
          false,{},{},{},true,false,RetainedRotation::CrashBeforeGateway);
    } else if (scenario=="owner-loop-group") {
      worker_economic_route_flow(WorkerFlow::OwnerGroup);
    } else if (scenario=="owner-loop-group-restart") {
      worker_economic_route_flow(WorkerFlow::OwnerGroupRestart);
    } else if (scenario=="owner-loop-group-execution-recovery") {
      worker_economic_route_flow(WorkerFlow::OwnerGroupExecutionRecovery);
    } else if (scenario=="owner-loop-group-dual-execution") {
      worker_economic_route_flow(WorkerFlow::OwnerGroupDualExecution);
    } else if (scenario=="owner-loop-group-dual-recovered-fill") {
      worker_economic_route_flow(WorkerFlow::OwnerGroupDualRecoveredFill);
    } else if (scenario=="owner-loop-group-dual-execution-fault-recovery") {
      worker_economic_route_flow(WorkerFlow::OwnerGroupDualExecutionFaultRecovery);
    } else if (scenario=="owner-loop-group-retained-gro2-recovery") {
      worker_economic_route_flow(WorkerFlow::OwnerGroupExecutionRecovery,{},CandidateMode::Historical,
          false,{},{},{},true);
    } else if (scenario=="owner-loop-group-process-crash") {
      worker_economic_route_flow(WorkerFlow::OwnerGroupProcessCrash);
    } else if (scenario=="owner-loop-group-rotation-crash") {
      worker_economic_route_flow(WorkerFlow::OwnerGroupRotationCrash);
    } else if (scenario=="owner-loop-group-process-crash-under-load") {
      worker_economic_route_flow(WorkerFlow::OwnerGroupProcessCrashLoad);
    } else if (scenario=="owner-loop-group-load" || scenario=="owner-loop-group-load-paused") {
      worker_economic_route_flow(scenario=="owner-loop-group-load" ?
          WorkerFlow::OwnerGroupLoad : WorkerFlow::OwnerGroupLoadPaused);
    } else if (scenario=="owner-loop-parallel-execution-load") {
      owner_group_parallel_execution_load();
    } else if (scenario=="owner-loop-group-retained-gro2-backpressure") {
      worker_economic_route_flow(WorkerFlow::OwnerGroupDurableRouteBackpressure);
    } else if (scenario=="owner-loop-hosted-early-producer") {
      worker_economic_route_flow(WorkerFlow::OwnerHostedEarlyProducer);
    } else if (scenario=="owner-loop-hosted-backpressure") {
      worker_economic_route_flow(WorkerFlow::OwnerHostedBackpressure);
    } else if (scenario=="owner-loop-hosted-execution-fault") {
      worker_economic_route_flow(WorkerFlow::OwnerHostedExecutionFaultWithoutReport);
      worker_economic_route_flow(WorkerFlow::OwnerHostedExecutionFault);
    } else if (scenario=="owner-loop-recovery") {
      worker_economic_route_flow(WorkerFlow::OwnerRecovery);
      const std::array<std::uint8_t,1> probe{1};
      std::array<std::uint8_t,32> digest{};
      if (runtime::plugin_sha256_bytes_v1(probe,digest))
        worker_economic_route_flow(WorkerFlow::OwnerRecovery,{},
            CandidateMode::Historical,false,{},{},{},true);
    } else if (scenario=="owner-loop-auto-rotation") {
      const std::array<std::uint8_t,1> probe{1};
      std::array<std::uint8_t,32> digest{};
      if (runtime::plugin_sha256_bytes_v1(probe,digest)) {
        for (const auto rotation:{RetainedRotation::Ready,RetainedRotation::Unknown,
                                  RetainedRotation::Interrupted,RetainedRotation::Staged})
          worker_economic_route_flow(WorkerFlow::OwnerRecovery,{},CandidateMode::Historical,
              false,{},{},{},true,false,rotation);
        worker_economic_route_flow(WorkerFlow::OwnerLiveRecovery,{},CandidateMode::Live,
            true,{},{},{},true,false,RetainedRotation::Unknown);
        worker_economic_route_flow(WorkerFlow::OwnerRecovery,{},CandidateMode::Historical,
            false,{},{},128,true,false,RetainedRotation::Ready,128);
      }
    } else if (scenario=="owner-loop-live") {
      worker_economic_route_flow(WorkerFlow::OwnerLive,{},CandidateMode::Live);
    } else if (scenario=="owner-loop-live-recovery") {
      worker_economic_route_flow(WorkerFlow::OwnerLiveRecovery,{},CandidateMode::Live);
      const std::array<std::uint8_t,1> probe{1};
      std::array<std::uint8_t,32> digest{};
      if (runtime::plugin_sha256_bytes_v1(probe,digest))
        worker_economic_route_flow(WorkerFlow::OwnerLiveRecovery,{},
            CandidateMode::Live,true,{},{},{},true);
    } else if (scenario=="owner-loop-live-recovery-replaced") {
      worker_economic_route_flow(
          WorkerFlow::OwnerLiveRecoveryReplaced,{},CandidateMode::Live);
    } else if (scenario=="owner-loop-wrong-live-scope") {
      worker_economic_route_flow(WorkerFlow::OwnerWrongLiveScope,{},CandidateMode::WrongEpoch);
    } else if (scenario=="owner-loop-wrong-candidate") {
      worker_economic_route_flow(WorkerFlow::OwnerWrongCandidate);
    } else if (scenario=="owner-loop-revoked-handoff") {
      worker_economic_route_flow(WorkerFlow::OwnerRevokedHandoff);
    } else {
      assert(scenario=="owner-loop-wrong-binding");
      worker_economic_route_flow(WorkerFlow::OwnerWrongBinding);
    }
    return 0;
  }
  assert(argc==1);
  trade_report_wire_bytes();
  char name[]="/tmp/gtrader-grc2-route-XXXXXX";
  assert(::mkdtemp(name));
  const std::filesystem::path dir(name);
  const auto ingress_path=dir/"fills.gtw";
  const auto grc1_path=dir/"old.grc1";
  const auto grc2_path=dir/"new.grc2";
  const auto anchor_path=dir/"anchor.gra2";
  const auto gro2_path=dir/"routes.gro2";
  const auto registry_path=dir/"sources.gts";
  const auto manifest_path=dir/"sources.gtm";
  const execution::IngressStreamV1 stream{1,90,7,42};
  execution::IngressFileIdentityV1 source_file{};
  {
    execution::ExecutionIngressJournal ingress(ingress_path,stream);
    execution_flow::DurableIngressSourceRegistry registry(registry_path);
    assert(ingress.healthy());
    source_file=*ingress.file_identity();
    assert(registry.register_source(ingress));
    assert(execution_flow::DurableSourceManifestV1::publish(
        manifest_path,1,registry,{stream}));
  }
  execution_flow::DurableIngressSourceRegistry registry(
      registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
  const auto manifest=execution_flow::DurableSourceManifestV1::recover(
      manifest_path);
  assert(manifest && manifest->matches(registry));
  const auto registry_cut=registry.capture_cut();
  assert(registry_cut);
  const auto manifest_file=manifest->file_identity();
  const trading_sim::Grc2SourceAuthorityV1 authority{
      manifest->generation(),manifest_file.first,manifest_file.second,
      manifest->checksum(),registry_cut->device,registry_cut->inode,
      registry_cut->byte_size,registry_cut->prefix_crc32,
      trading_sim::grc2_path_hash_v1(manifest_path),
      trading_sim::grc2_path_hash_v1(registry_path)};

  const strategy_sim::QuoteSourceV1 quote_source{1,20,3,7};
  const contracts::MarketReferenceV1 market{
      {1,1,"USD",2},{2,1,"America/New_York"},
      {1,10,300,1},{7,99,1,1,2,{1,2},{1,0},{100,0}}};
  auto reference=std::make_unique<
      market_reference::DurableMarketReferenceV1>(dir/"reference.grf");
  assert(reference->publish(1,market)==
         market_reference::ReferencePublishStatusV1::Published);
  const auto reference_cut=reference->current();
  assert(reference_cut);
  const strategy_sim::StrategyIntentConfigV1 decision_config{
      quote_source,10,300,7,99,contracts::Side::Buy,100,4,99,10,10};
  auto decisions=std::make_unique<strategy_sim::DurableQuoteDecisionV1>(
      dir/"decision.gqd",decision_config,dir/"reference.grf",
      strategy_sim::DecisionJournalOpenModeV1::CreateNew,reference_cut);
  const strategy_sim::NormalizedTopOfBookV1 quote{
      quote_source,1,7,99,100,101,{2,1,20241128},98,99,2,4};
  assert(decisions->evaluate(quote,105).intent);
  const auto candidate_a=decisions->candidate_receipt(0);
  auto next_quote=quote;
  next_quote.sequence=2;
  next_quote.exchange_time_ns=101;
  next_quote.receive_time_ns=102;
  assert(decisions->evaluate(next_quote,106).intent);
  const auto candidate=decisions->candidate_receipt(1);
  auto third_quote=next_quote;
  third_quote.sequence=3;
  third_quote.exchange_time_ns=102;
  third_quote.receive_time_ns=103;
  assert(decisions->evaluate(third_quote,107).intent);
  const auto candidate_c=decisions->candidate_receipt(2);
  assert(candidate_a && candidate_a->record_index==1);
  assert(candidate && candidate->intent.open_quantity_lots==4);
  assert(candidate_c && candidate_c->record_index==3);
  strategy_sim::DurableQuoteDecisionV1 busy_decisions(
      dir/"decision.gqd",decision_config,dir/"reference.grf",
      strategy_sim::DecisionJournalOpenModeV1::RecoverExisting);
  assert(busy_decisions.status()==
         strategy_sim::DecisionJournalStatusV1::WriterBusy);
  trading_sim::PreallocatedRiskOmsV1 state(1,3,4,4,6,1,2,1);
  assert(state.preload_limit({1,10,99},12));
  assert(state.preload_order(
      {1,901,1,10,7,99,8,contracts::Side::Buy}));
  assert(state.preload_order(
      {1,902,1,10,7,99,8,contracts::Side::Buy}));
  assert(state.preload_order(
      {1,903,1,10,7,99,8,contracts::Side::Buy}));
  assert(state.seal());
  const auto fingerprint=state.preload_fingerprint(7,11);
  assert(fingerprint);
  trading_sim::AsyncRiskOmsJournalWorkerV1 grc1(
      grc1_path,{7,11,*fingerprint},2,2,4);
  assert(grc1.start()==trading_sim::Grc1WorkerStartStatusV1::Ready);
  assert(grc1.bind_owner());
  trading_sim::CommitGateV1 old_gate(
      state,trading_sim::make_grc1_worker_port(grc1),7,11);
  assert(old_gate.initialize()==trading_sim::CommitGateInitStatusV1::Ready);
  const trading_sim::RiskOmsCommandV1 admit_a{
      1,11,candidate_a->intent,901,1,801};
  assert(old_gate.submit(admit_a).status==
         trading_sim::CommitGateSubmitStatusV1::TransportAccepted);
  const auto old_done=wait_for<trading_sim::CommitGatePollResultV1>(
      [&]() -> std::optional<trading_sim::CommitGatePollResultV1> {
        const auto result=old_gate.poll();
        return result.status==trading_sim::CommitGatePollStatusV1::Pending ?
            std::nullopt : std::optional(result);
      });
  assert(old_done && old_done->cut &&
         old_done->status==
             trading_sim::CommitGatePollStatusV1::BusinessApplied);
  std::optional<ems::RoutePlanV1> legacy_plan;
  {
    auto registered=execution_flow::open_registered_sources(registry);
    assert(registered && registered->size()==1);
    ems::GatewayClaimQueueV1 legacy_claims(1);
    gateway_sim::AsyncSimulatedGatewayV1 legacy_gateway(
        legacy_claims,1,nullptr,nullptr,nullptr,31);
    assert(legacy_gateway.start()==
           gateway_sim::AsyncGatewayStartStatusV1::Ready);
    assert(legacy_gateway.bind_response_owner() &&
           legacy_claims.bind_producer());
    ems::DurableGrc1RouteOutboxV1 legacy_outbox(gro2_path,grc1_path);
    assert(legacy_outbox.enqueue_ready(85,*old_done->cut,*reference_cut,
        *decisions,*candidate_a,*manifest,registry,*registered,31)==
        ems::Gro2ReadyStatusV1::Appended);
    assert(legacy_outbox.claim_fresh(85,*old_done->cut,*reference_cut,
        *decisions,*candidate_a,*manifest,registry,*registered,old_gate,
        legacy_claims,31)==ems::Gro2ClaimStatusV1::Claimed);
    const auto legacy_response=wait_for<gateway_sim::AsyncGatewayResponseV1>(
        [&] { return legacy_gateway.try_poll(); });
    assert(legacy_response && legacy_response->plan.plan_id==85);
    legacy_plan=legacy_response->plan;
    legacy_gateway.stop();
  }
  const auto predecessor=old_gate.freeze_for_causal();
  assert(predecessor && predecessor->sequence==1);
  grc1.stop();

  const trading_sim::Grc2JournalBindingV1 binding{
      {7,11,*fingerprint},*predecessor,
      {stream,source_file,0,0,0},authority};
  ems::GatewayClaimQueueV1 worker_claims(1);
  std::atomic<bool> pause_worker_gateway{true};
  gateway_sim::AsyncSimulatedGatewayV1 worker_gateway(
      worker_claims,1,&pause_worker_gateway,nullptr,nullptr,31);
  assert(worker_gateway.start()==
         gateway_sim::AsyncGatewayStartStatusV1::Ready);
  assert(worker_gateway.bind_response_owner());
  execution_projection::PartitionStorageConfigV1 config{
      ingress_path,grc1_path,grc2_path,anchor_path,binding,2,2,4,
      execution_projection::PartitionStorageOpenModeV1::CreateNew};
  config.route=execution_projection::PartitionRouteWiringV1{
      gro2_path,dir/"decision.gqd",decision_config,
      dir/"reference.grf",*reference_cut,&worker_claims};
  {
    auto aliased=config;
    aliased.route->gro2_path=manifest_path;
    execution_projection::AsyncPartitionStorageOwnerV1 invalid_storage(
        aliased,registry,*manifest);
    assert(invalid_storage.start()==
           execution_projection::PartitionStorageStartStatusV1::InvalidConfig);
  }
  {
    execution_projection::AsyncPartitionStorageOwnerV1 busy_storage(
        config,registry,*manifest);
    assert(busy_storage.start()==
           execution_projection::PartitionStorageStartStatusV1::WriterBusy);
    assert(!std::filesystem::exists(grc2_path) &&
           !std::filesystem::exists(anchor_path));
  }
  decisions.reset();
  reference.reset();
  execution_projection::AsyncPartitionStorageOwnerV1 storage(
      config,registry,*manifest);
  assert(storage.start()==
         execution_projection::PartitionStorageStartStatusV1::Ready);
  assert(storage.bind_owner());
  execution_projection::AppliedIngressProjectionV1 projection(
      state,stream,source_file);
  execution_projection::Grc2CommitGateV1 gate(
      state,projection,storage,binding,*predecessor);
  assert(gate.initialize()==
         execution_projection::Grc2GateInitStatusV1::Ready);
  // Keep a separate live witness for the standalone adapter fault fixtures.
  // It observes both writes in this generation, before any restart.
  const auto adapter_anchor_path=dir/"adapter.gra2";
  struct stat journal_info{};
  assert(::stat(grc2_path.c_str(),&journal_info)==0 && journal_info.st_size==0);
  trading_sim::Grc2TransitionAnchorV1 anchor(adapter_anchor_path,grc2_path,binding,
      trading_sim::Grc2AnchorOpenModeV1::PublishNew,
      {static_cast<std::uint64_t>(journal_info.st_dev),
       static_cast<std::uint64_t>(journal_info.st_ino)});
  assert(anchor.healthy());
  const auto fill_a=gateway_sim::SimulatedGatewayV1::fill(
      *legacy_plan,stream,1,701,601,31,4,100);
  assert(fill_a);
  assert(storage.try_submit_trade(*fill_a)==
         execution_projection::PartitionStorageSubmitStatusV1::Accepted);
  const auto ingress_done=wait_for<
      execution_projection::PartitionStorageCompletionV1>(
          [&] { return storage.try_poll(); });
  assert(ingress_done && ingress_done->status==
         execution_projection::PartitionStorageCompletionStatusV1::IngressApplied &&
         ingress_done->ingress && ingress_done->resolved);
  const auto applied=projection.apply(*ingress_done->resolved);
  assert(applied.status==
         execution_projection::ApplyIngressStatusV1::Applied &&
         applied.cut && applied.cut->source.prefix.sequence==1 &&
         state.reserved_lots({1,10,99})==0 &&
         state.position_lots(1,10,99)==4);
  const trading_sim::RiskOmsCommandV1 command{
      2,12,candidate->intent,902,1,802};
  assert(gate.submit(command,*applied.cut).status==
         execution_projection::Grc2GateSubmitStatusV1::TransportAccepted);
  const auto causal_done=wait_for<
      execution_projection::PartitionStorageCompletionV1>(
          [&] { return storage.try_poll(); });
  assert(causal_done && causal_done->status==
         execution_projection::PartitionStorageCompletionStatusV1::CausalDurable);
  const auto admitted=gate.on_completion(*causal_done);
  assert(admitted.status==
         execution_projection::Grc2GateCompletionStatusV1::BusinessApplied &&
         admitted.route_permit && state.reserved_lots({1,10,99})==4);
  {
    runtime::HotPathIoScopeV1 hot_path;
    assert(storage.try_submit_route_ready(
        84,*admitted.route_permit,1,31)==
        execution_projection::PartitionStorageSubmitStatusV1::Accepted);
  }
  const auto worker_ready=wait_for<
      execution_projection::PartitionStorageCompletionV1>(
          [&] { return storage.try_poll(); });
  assert(worker_ready && worker_ready->status==
         execution_projection::PartitionStorageCompletionStatusV1::RouteReady);
  {
    runtime::HotPathIoScopeV1 hot_path;
    assert(storage.try_submit_route_claim(
        84,*admitted.route_permit,1,31)==
        execution_projection::PartitionStorageSubmitStatusV1::Accepted);
  }
  const auto worker_claimed=wait_for<
      execution_projection::PartitionStorageCompletionV1>(
          [&] { return storage.try_poll(); });
  assert(worker_claimed && worker_claimed->status==
         execution_projection::PartitionStorageCompletionStatusV1::RouteClaimed &&
         worker_claims.pending()==1);
  const trading_sim::RiskOmsCommandV1 command_c{
      3,13,candidate_c->intent,903,1,803};
  assert(gate.submit(command_c,*applied.cut).status==
         execution_projection::Grc2GateSubmitStatusV1::TransportAccepted);
  const auto causal_c=wait_for<
      execution_projection::PartitionStorageCompletionV1>(
          [&] { return storage.try_poll(); });
  assert(causal_c && causal_c->status==
         execution_projection::PartitionStorageCompletionStatusV1::CausalDurable);
  const auto admitted_c=gate.on_completion(*causal_c);
  assert(admitted_c.status==
         execution_projection::Grc2GateCompletionStatusV1::BusinessApplied &&
         admitted_c.route_permit && state.reserved_lots({1,10,99})==8);
  assert(storage.try_submit_route_ready(87,*admitted_c.route_permit,2,31)==
         execution_projection::PartitionStorageSubmitStatusV1::Accepted);
  const auto worker_ready_c=wait_for<
      execution_projection::PartitionStorageCompletionV1>(
          [&] { return storage.try_poll(); });
  assert(worker_ready_c && worker_ready_c->status==
         execution_projection::PartitionStorageCompletionStatusV1::RouteReady);
  assert(storage.try_submit_route_claim(87,*admitted_c.route_permit,2,31)==
         execution_projection::PartitionStorageSubmitStatusV1::Accepted);
  const auto worker_full=wait_for<
      execution_projection::PartitionStorageCompletionV1>(
          [&] { return storage.try_poll(); });
  assert(worker_full && worker_full->status==
         execution_projection::PartitionStorageCompletionStatusV1::RouteBackpressure &&
         worker_claims.pending()==1);
  pause_worker_gateway.store(false,std::memory_order_release);
  const auto worker_response=wait_for<gateway_sim::AsyncGatewayResponseV1>(
      [&] { return worker_gateway.try_poll(); });
  assert(worker_response && worker_response->plan.plan_id==84 &&
         worker_response->plan.expected_venue_session_id==31);
  assert(anchor.witness_write(admitted.route_permit->ack()));
  const auto short_anchor_path=dir/"before-witness.gra2";
  assert(std::filesystem::copy_file(adapter_anchor_path,short_anchor_path));
  assert(anchor.witness_write(admitted_c.route_permit->ack()) &&
         anchor.recovery_sequence()==0);
  std::optional<execution_projection::Grc2RoutePermitV1> replay_evidence;
  storage.stop();
  worker_gateway.stop();
  {
    ems::GatewayClaimQueueV1 replay_claims(1);
    auto replay_config=config;
    replay_config.mode=
        execution_projection::PartitionStorageOpenModeV1::RecoverExisting;
    replay_config.route->gateway_queue=&replay_claims;
    trading_sim::PreallocatedRiskOmsV1 replay_state(1,3,4,4,6,1,2,1);
    assert(replay_state.preload_limit({1,10,99},12));
    assert(replay_state.preload_order(
        {1,901,1,10,7,99,8,contracts::Side::Buy}));
    assert(replay_state.preload_order(
        {1,902,1,10,7,99,8,contracts::Side::Buy}));
    assert(replay_state.preload_order(
        {1,903,1,10,7,99,8,contracts::Side::Buy}));
    assert(replay_state.seal());
    trading_sim::AsyncRiskOmsJournalWorkerV1 replay_grc1(
        grc1_path,{7,11,*fingerprint},2,2,4);
    trading_sim::CommitGateV1 replay_old_gate(
        replay_state,trading_sim::make_grc1_worker_port(replay_grc1),7,11);
    execution_projection::AsyncPartitionStorageOwnerV1 replay_storage(
        replay_config,registry,*manifest);
    execution_projection::AppliedIngressProjectionV1 replay_projection(
        replay_state,stream,source_file);
    execution_projection::Grc2CommitGateV1 replay_gate(
        replay_state,replay_projection,replay_storage,binding,*predecessor);
    execution_projection::CausalRecoveryV1 recovery(
        replay_state,replay_old_gate,replay_grc1,replay_storage,
        replay_projection,replay_gate,binding,gro2_path,registry,*manifest);
    assert(recovery.recover()==
           execution_projection::CausalRecoveryStatusV1::Ready);
    assert(replay_state.position_lots(1,10,99)==4 &&
           replay_state.reserved_lots({1,10,99})==8 &&
           replay_state.order_view(1,901)->executed==4 &&
           replay_state.order_view(1,902)->external==4 &&
           replay_state.order_view(1,903)->external==4 &&
           replay_claims.pending()==0);
    assert(recovery.recovered_route_permit(1) &&
           recovery.recovered_route_permit(2));
    replay_evidence=recovery.recovered_route_permit(2);
    replay_storage.stop();
  }

  // Kill a separate process after Unknown fsync but before the reserved
  // Gateway slot becomes visible. Recovery must keep Unknown one-way.
  const auto killed_gro2_path=dir/"killed-before-publish.gro2";
  int durable_pipe[2]{};
  assert(::pipe(durable_pipe)==0);
  const auto child=::fork();
  assert(child>=0);
  if (child==0) {
    assert(::close(durable_pipe[0])==0);
    execution::ExecutionIngressJournal child_ingress(
        ingress_path,stream,{},execution::IngressOpenMode::RecoverExisting,
        source_file);
    const auto child_reference=
        market_reference::DurableMarketReferenceV1::recover_trusted(
            dir/"reference.grf");
    strategy_sim::DurableQuoteDecisionV1 child_decisions(
        dir/"decision.gqd",decision_config,dir/"reference.grf",
        strategy_sim::DecisionJournalOpenModeV1::RecoverExisting);
    assert(child_ingress.healthy() && anchor.healthy() &&
           child_reference && child_decisions.healthy());
    std::atomic<bool> pause_publish{true},entered_publish{};
    execution_projection::Grc2RouteOutboxV1 child_outbox(
        killed_gro2_path,grc2_path,child_ingress,anchor,
        *child_reference,child_decisions,*manifest,registry,
        ems::Gro2WalOpenModeV1::CreateIfMissing,{},
        &pause_publish,&entered_publish);
    assert(child_outbox.enqueue_ready(94,*admitted.route_permit,1,31)==
           ems::Gro2ReadyStatusV1::Appended);
    ems::GatewayClaimQueueV1 child_claims(1);
    gateway_sim::AsyncSimulatedGatewayV1 child_gateway(
        child_claims,1,nullptr,nullptr,nullptr,31);
    assert(child_gateway.start()==
           gateway_sim::AsyncGatewayStartStatusV1::Ready);
    assert(child_claims.bind_producer());
    std::thread witness([&] {
      assert(child_gateway.bind_response_owner());
      const auto deadline=std::chrono::steady_clock::now()+
          std::chrono::seconds(5);
      while (!entered_publish.load(std::memory_order_acquire) &&
             std::chrono::steady_clock::now()<deadline)
        std::this_thread::yield();
      assert(entered_publish.load(std::memory_order_acquire));
      assert(child_outbox.unknown(94)==true &&
             child_claims.pending()==0 && !child_gateway.try_poll());
      const std::uint8_t durable=0x5a;
      assert(::write(durable_pipe[1],&durable,1)==1);
    });
    assert(child_outbox.claim_fresh(
        94,*admitted.route_permit,1,31,child_claims)==
        ems::Gro2ClaimStatusV1::Claimed);
    witness.join();
    ::_exit(2); // The parent must kill before publication.
  }
  assert(::close(durable_pipe[1])==0);
  kill_at_child_witness(child,durable_pipe[0],0x5a);
  {
    ems::Gro2WalV1 killed_recovered(
        killed_gro2_path,ems::Gro2WalOpenModeV1::RecoverExisting);
    assert(killed_recovered.healthy() &&
           killed_recovered.ready(94)->version==3 &&
           killed_recovered.unknown(94)==true);
  }

  execution::ExecutionIngressJournal active_ingress(
      ingress_path,stream,{},execution::IngressOpenMode::RecoverExisting,
      source_file);
  assert(active_ingress.healthy() && anchor.healthy() &&
         anchor.verifies_witnessed_ack(admitted.route_permit->ack()));
  const auto recovered_reference=
      market_reference::DurableMarketReferenceV1::recover_trusted(
          dir/"reference.grf");
  assert(recovered_reference);
  strategy_sim::DurableQuoteDecisionV1 recovered_decisions(
      dir/"decision.gqd",decision_config,dir/"reference.grf",
      strategy_sim::DecisionJournalOpenModeV1::RecoverExisting);
  assert(recovered_decisions.healthy() &&
         recovered_decisions.verifies_candidate(*candidate));
  {
    const auto promoted_qd_path=dir/"promoted-route.gqd";
    const auto promoted_gqp_path=dir/"promoted-route.gqp";
    const auto promoted_approval_path=dir/"promoted-route.gpa";
    const strategy_sim::RolloutScopeV1 scope{1,20,3,7,7,99};
    const strategy_sim::RolloutCohortV1 cohort{1,3,1};
    strategy_sim::ArtifactSha256V1 artifact{};
    artifact.fill(0x5a);
    strategy_sim::DurableRolloutPolicyV1 policy(dir/"promoted-route.gpr",scope,
        strategy_sim::RolloutLedgerOpenModeV1::CreateNew);
    (void)approve_rollout_stage(policy,dir/"promoted-shadow.gpa",
        {1,1,strategy_sim::RolloutStageV1::Shadow,cohort,artifact});
    (void)approve_rollout_stage(policy,dir/"promoted-canary.gpa",
        {2,2,strategy_sim::RolloutStageV1::OfflineCanaryVetoOnly,cohort,artifact});
    const auto approved=approve_rollout_stage(policy,promoted_approval_path,
        {3,3,strategy_sim::RolloutStageV1::OfflinePromoted,cohort,artifact});
    strategy_sim::DurableQuoteDecisionV1 promoted_qd(promoted_qd_path,
        decision_config,dir/"reference.grf",
        strategy_sim::DecisionJournalOpenModeV1::CreateNew,
        recovered_reference,{},{},{},true);
    assert(promoted_qd.healthy() && promoted_qd.evaluate(quote,105).intent &&
           promoted_qd.evaluate(next_quote,106).intent &&
           promoted_qd.evaluate(third_quote,107).intent);
    const auto raw=promoted_qd.trusted_quote_record_receipt(2,4096);
    const auto qd_crc=promoted_qd.record_frame_crc(2);
    assert(raw && qd_crc);
    std::array<std::uint8_t,276> qd_header{};
    const int qd_fd=::open(promoted_qd_path.c_str(),O_RDONLY|O_CLOEXEC);
    struct stat qd_info{};
    assert(qd_fd>=0 && ::fstat(qd_fd,&qd_info)==0 &&
           ::pread(qd_fd,qd_header.data(),qd_header.size(),0)==
               static_cast<ssize_t>(qd_header.size()) && ::close(qd_fd)==0);
    const strategy_sim::PluginDecisionBindingV1 promotion_binding{
        scope,promoted_qd_path,static_cast<std::uint64_t>(qd_info.st_dev),
        static_cast<std::uint64_t>(qd_info.st_ino),qd_header,
        promoted_approval_path,approved,artifact};
    strategy_sim::DurablePluginDecisionV1 promoted_gqp(promoted_gqp_path,
        promotion_binding,strategy_sim::PluginDecisionOpenModeV1::CreateNew);
    assert(promoted_gqp.status()==strategy_sim::PluginDecisionStatusV1::Ready);
    assert(promoted_gqp.append({3,*qd_crc,3,107,3,true,candidate_c->intent})==
           strategy_sim::PluginDecisionAppendV1::Applied);
    const auto promotion=promoted_gqp.mint_candidate_receipt(3,4096);
    assert(promotion);
    execution_projection::Grc2LiveCandidateSourceV1 promoted_source{
        promoted_qd_path,dir/"reference.grf",decision_config,8192,
        approved,{}};
    promoted_source.promotion_path=promoted_gqp_path;
    promoted_source.promotion_binding=promotion_binding;
    execution_projection::Grc2RouteOutboxV1 promoted_outbox(
        dir/"promoted-routes.gro2",grc2_path,active_ingress,anchor,
        *recovered_reference,promoted_source,*manifest,registry);
    assert(promoted_outbox.healthy());
    assert(promoted_outbox.enqueue_promoted_ready(87,*admitted_c.route_permit,
        2,31,*promotion,*raw)==ems::Gro2ReadyStatusV1::Appended);
    const auto ready=promoted_outbox.ready(87);
    assert(ready && ready->version==ems::kGro2PromotedProofVersion &&
           ready->fields[47]==promotion->fingerprint() &&
           promoted_outbox.unknown(87)==false);
    ems::GatewayClaimQueueV1 no_claims(1);
    assert(promoted_outbox.claim_fresh(87,*admitted_c.route_permit,2,31,
        no_claims)==ems::Gro2ClaimStatusV1::Unavailable &&
        no_claims.pending()==0);
    const int tamper=::open(promoted_gqp_path.c_str(),O_RDWR|O_CLOEXEC);
    assert(tamper>=0);
    const auto tail=::lseek(tamper,-8,SEEK_END);
    std::uint8_t changed{};
    assert(tail>0 && ::pread(tamper,&changed,1,tail)==1);
    changed^=1;
    assert(::pwrite(tamper,&changed,1,tail)==1 &&
           ::fsync(tamper)==0 && ::close(tamper)==0);
    assert(promoted_outbox.enqueue_promoted_ready(88,*admitted_c.route_permit,
        2,31,*promotion,*raw)==ems::Gro2ReadyStatusV1::Unavailable &&
        !promoted_outbox.ready(88) && !promoted_outbox.unknown(88));
  }
  {
    const auto governed_path=dir/"rollout-audit.gqd";
    using Mode=strategy_sim::DecisionJournalOpenModeV1;
    {
      strategy_sim::DurableQuoteDecisionV1 recorded(governed_path,decision_config,
          dir/"reference.grf",Mode::CreateNew,*recovered_reference,{},{},{},true);
      assert(recorded.healthy() && recorded.evaluate(quote,105).intent &&
             recorded.evaluate(next_quote,106).intent);
    }
    strategy_sim::DurableQuoteDecisionV1 governed(governed_path,decision_config,
        dir/"reference.grf",Mode::RecoverExisting);
    assert(governed.healthy() && governed.requires_rollout() &&
           governed.candidate_receipt(1));
    execution_projection::Grc2RouteOutboxV1 historical_outbox(
        dir/"rollout-audit.gro2",grc2_path,active_ingress,anchor,*recovered_reference,
        governed,*manifest,registry,ems::Gro2WalOpenModeV1::CreateIfMissing);
    assert(historical_outbox.healthy() && historical_outbox.enqueue_ready(
        86,*admitted.route_permit,1,31)==ems::Gro2ReadyStatusV1::Unavailable &&
        !historical_outbox.ready(86) && !historical_outbox.unknown(86));
  }
  execution_projection::Grc2RouteOutboxV1 wrong_path(
      dir/"wrong.gro2",dir/"wrong.grc2",active_ingress,anchor,
      *recovered_reference,recovered_decisions,*manifest,registry,
      ems::Gro2WalOpenModeV1::CreateIfMissing);
  assert(wrong_path.enqueue_ready(86,*admitted.route_permit,1,31)==
         ems::Gro2ReadyStatusV1::Unavailable);
  // The worker has stopped. The following separate GRO2 file is an
  // adapter-only fault fixture, never a second live partition writer.
  execution_projection::Grc2RouteOutboxV1 outbox(
      dir/"standalone-routes.gro2",grc2_path,active_ingress,anchor,
      *recovered_reference,
      recovered_decisions,
      *manifest,registry,ems::Gro2WalOpenModeV1::CreateIfMissing);
  assert(outbox.healthy());
  execution_projection::Grc2RouteOutboxV1 mixed_outbox(
      gro2_path,grc2_path,active_ingress,anchor,*recovered_reference,
      recovered_decisions,*manifest,registry,
      ems::Gro2WalOpenModeV1::RecoverExisting);
  assert(mixed_outbox.healthy());
  {
    trading_sim::Grc2TransitionAnchorV1 restarted(anchor_path,grc2_path,binding,
        trading_sim::Grc2AnchorOpenModeV1::RecoverExisting);
    assert(restarted.healthy() && restarted.recovery_sequence()==2);
    trading_sim::Grc2TransitionAnchorV1 caught_up(short_anchor_path,grc2_path,binding,
        trading_sim::Grc2AnchorOpenModeV1::RecoverExisting);
    const std::array acks{admitted.route_permit->ack(),admitted_c.route_permit->ack()};
    assert(caught_up.recovery_sequence()==1 && caught_up.catch_up(acks) &&
           caught_up.recovery_sequence()==2);
    execution_projection::Grc2RouteOutboxV1 recovered_outbox(
        dir/"recovered.gro2",grc2_path,active_ingress,restarted,*recovered_reference,
        recovered_decisions,*manifest,registry,ems::Gro2WalOpenModeV1::CreateNew);
    assert(recovered_outbox.healthy() && recovered_outbox.enqueue_ready(
        87,*admitted_c.route_permit,2,31)==ems::Gro2ReadyStatusV1::Unavailable &&
        !recovered_outbox.ready(87));
    assert(replay_evidence && outbox.enqueue_ready(87,*replay_evidence,2,31)==
           ems::Gro2ReadyStatusV1::Unavailable && !outbox.ready(87));
  }
  const auto legacy_bound=mixed_outbox.session_bound_unknown_plan_for_source(
      85,applied.cut->source);
  assert(legacy_bound && legacy_bound->plan_id==85 &&
         legacy_bound->expected_venue_session_id==31);
  assert(outbox.enqueue_ready(86,*admitted.route_permit,0,31)==
         ems::Gro2ReadyStatusV1::Unavailable);
  assert(outbox.enqueue_ready(86,*admitted.route_permit,1,31)==
         ems::Gro2ReadyStatusV1::Appended);
  assert(outbox.enqueue_ready(87,*admitted.route_permit,1,31)==
         ems::Gro2ReadyStatusV1::Conflict);
  assert(outbox.enqueue_ready(87,*admitted_c.route_permit,2,31)==
         ems::Gro2ReadyStatusV1::Appended);
  assert(outbox.ready(86) && outbox.ready(86)->version==3 &&
         outbox.ready(86)->fields[16]==1 &&
         outbox.ready(86)->fields[46]==31);
  ems::GatewayClaimQueueV1 claims(1);
  std::atomic<bool> pause_gateway{true};
  gateway_sim::AsyncSimulatedGatewayV1 gateway(
      claims,2,&pause_gateway,nullptr,nullptr,31);
  assert(gateway.start()==gateway_sim::AsyncGatewayStartStatusV1::Ready);
  assert(gateway.bind_response_owner() && claims.bind_producer());
  {
    constexpr auto frame_bytes=ems::Gro2FrameV1{}.size();
    enum class Failure {
      None,ReadyRetention,UnknownRetention,RetentionChangesHistory,PublicationAuthority
    };
    const auto verify_continuation_claim=[&](const std::filesystem::path& root,
                                              Failure failure) {
      assert(std::filesystem::create_directory(root));
      const auto original=root/"routes.gro2";
      std::optional<ems::Gro2WriterRetirementV1> retirement;
      {
        ems::Gro2WalV1 seed(original);
        assert(seed.append_ready(*outbox.ready(86))==ems::Gro2ReadyStatusV1::Appended);
        const auto prefix=ems::publish_gro2_prefix_checkpoint_v1(root/"cut.g2p",seed);
        if (!prefix) {
          const std::array<std::uint8_t,1> probe{1};
          std::array<std::uint8_t,32> digest;
          assert(!runtime::plugin_sha256_bytes_v1(probe,digest));
          return;
        }
        const auto archive=ems::publish_gro2_segment_archive_v1(
            root/"history",2,*prefix,seed);
        assert(archive);
        const auto frozen=ems::publish_gro2_split_snapshot_v1(
            root/"frozen.gro2",*archive,seed);
        assert(frozen);
        retirement=ems::retire_gro2_writer_v1(*frozen,seed);
        assert(retirement);
      }
      auto retained_path=root;
      retained_path+=".retained-cut";
      std::optional<ems::Gro2ContinuationCutStoreReceiptV1> retained_receipt;
      {
        ems::Gro2WalV1 bootstrap(*retirement,ems::Gro2WalOpenModeV1::CreateNew);
        retained_receipt=ems::publish_gro2_continuation_cut_store_v1(retained_path,bootstrap);
        assert(retained_receipt && retained_receipt->initial.active.byte_cut==0);
      }
      std::optional<ems::Gro2ContinuationCutStoreV1> cut_store(std::in_place,*retained_receipt);
      auto committed=cut_store->latest();
      assert(committed && committed->active.byte_cut==0);
      const auto old_segment=root/"history"/"0.gro2";
      std::optional<std::uint8_t> original_byte;
      if (failure==Failure::RetentionChangesHistory) {
        std::filesystem::permissions(old_segment,std::filesystem::perms::owner_write,
                                     std::filesystem::perm_options::add);
        std::ifstream file(old_segment,std::ios::binary);
        char first{};
        file.get(first);
        assert(file);
        original_byte=static_cast<std::uint8_t>(first);
      }
      const auto change_history=[&](std::uint8_t value) {
        const int fd=::open(old_segment.c_str(),O_WRONLY|O_CLOEXEC);
        assert(fd>=0 && ::pwrite(fd,&value,1,0)==1 && ::fsync(fd)==0 && ::close(fd)==0);
      };
      ems::GatewayClaimQueueV1 continuation_claims(1);
      std::atomic<bool> pause{true};
      gateway_sim::AsyncSimulatedGatewayV1 continuation_gateway(
          continuation_claims,2,&pause,nullptr,nullptr,31);
      assert(continuation_gateway.start()==gateway_sim::AsyncGatewayStartStatusV1::Ready);
      assert(continuation_gateway.bind_response_owner() && continuation_claims.bind_producer());
      {
        execution_projection::Grc2RouteOutboxV1 missing_provider(
            ems::Gro2ContinuationWriterV1{*retirement,*committed,{}},
            grc2_path,active_ingress,anchor,*recovered_reference,recovered_decisions,
            *manifest,registry);
        assert(!missing_provider.healthy() &&
               missing_provider.claim_fresh(86,*admitted.route_permit,1,31,
                   continuation_claims)==ems::Gro2ClaimStatusV1::IoError &&
               continuation_claims.pending()==0);
      }
      bool saw_unknown_cut=false;
      const auto retain=[&](const ems::Gro2ContinuationCutV1& cut) {
        assert(continuation_claims.pending()==0);
        if (cut.active.byte_cut==frame_bytes && failure==Failure::ReadyRetention)
          return false;
        if (cut.active.byte_cut==2*frame_bytes) {
          saw_unknown_cut=true;
          if (failure==Failure::UnknownRetention) {
            auto displaced=retained_path;
            displaced+=".displaced";
            std::filesystem::rename(retained_path,displaced);
            const bool saved=cut_store->retain(cut);
            std::filesystem::rename(displaced,retained_path);
            return saved;
          }
        }
        if (!cut_store->retain(cut)) return false;
        committed=cut;
        if (cut.active.byte_cut==2*frame_bytes && original_byte &&
            failure==Failure::RetentionChangesHistory)
          change_history(static_cast<std::uint8_t>(*original_byte^1));
        return true;
      };
      const bool ready_failure=failure==Failure::ReadyRetention;
      {
        execution_projection::Grc2RouteOutboxV1 successor(
            ems::Gro2ContinuationWriterV1{*retirement,*committed,retain},
            grc2_path,active_ingress,anchor,*recovered_reference,recovered_decisions,
            *manifest,registry);
        assert(successor.healthy() && successor.unknown(86)==false);
        const auto ready=successor.enqueue_ready(87,*admitted_c.route_permit,2,31);
        if (ready_failure) {
          assert(ready==ems::Gro2ReadyStatusV1::IoError && !successor.healthy() &&
                 committed->active.byte_cut==0 && continuation_claims.pending()==0);
        } else {
          assert(ready==ems::Gro2ReadyStatusV1::Appended &&
                 committed->active.byte_cut==frame_bytes);
          assert(successor.claim_fresh(86,*admitted.route_permit,1,32,continuation_claims)==
                 ems::Gro2ClaimStatusV1::Unavailable && !saw_unknown_cut);
          bool verified_authority=false;
          const auto verify_authority=[&] {
            verified_authority=true;
            assert(committed->active.byte_cut==2*frame_bytes &&
                   successor.unknown(86)==true && continuation_claims.pending()==0);
            return failure!=Failure::PublicationAuthority;
          };
          const auto result=successor.claim_fresh(
              86,*admitted.route_permit,1,31,continuation_claims,verify_authority);
          assert(saw_unknown_cut);
          if (failure==Failure::UnknownRetention) {
            assert(result==ems::Gro2ClaimStatusV1::IoError && !successor.healthy() &&
                   continuation_claims.pending()==0 && !verified_authority &&
                   committed->active.byte_cut==frame_bytes);
          } else if (failure==Failure::RetentionChangesHistory) {
            assert(result==ems::Gro2ClaimStatusV1::IoError && !successor.healthy() &&
                   continuation_claims.pending()==0 && !verified_authority &&
                   committed->active.byte_cut==2*frame_bytes);
            change_history(*original_byte);
          } else if (failure==Failure::PublicationAuthority) {
            assert(result==ems::Gro2ClaimStatusV1::Unavailable && verified_authority &&
                   continuation_claims.pending()==0);
          } else {
            assert(result==ems::Gro2ClaimStatusV1::Claimed && verified_authority &&
                   continuation_claims.pending()==1);
            pause.store(false,std::memory_order_release);
            const auto sent=wait_for<gateway_sim::AsyncGatewayResponseV1>(
                [&] { return continuation_gateway.try_poll(); });
            assert(sent && sent->plan.plan_id==86 &&
                   sent->plan.expected_venue_session_id==31);
          }
        }
      }
      failure=Failure::None;
      const auto expected_bytes=committed->active.byte_cut;
      cut_store.emplace(*retained_receipt);
      committed=cut_store->latest();
      assert(committed && committed->active.byte_cut==expected_bytes);
      execution_projection::Grc2RouteOutboxV1 recovered_successor(
          ems::Gro2ContinuationWriterV1{*retirement,*committed,retain},
          grc2_path,active_ingress,anchor,*recovered_reference,recovered_decisions,
          *manifest,registry);
      assert(recovered_successor.healthy() && recovered_successor.unknown(86)==!ready_failure &&
             continuation_claims.pending()==0);
      if (ready_failure) {
        assert(committed->active.byte_cut==frame_bytes &&
               recovered_successor.enqueue_ready(87,*admitted_c.route_permit,2,31)==
               ems::Gro2ReadyStatusV1::Replay);
      } else {
        assert(committed->active.byte_cut==2*frame_bytes &&
               recovered_successor.claim_fresh(
                   86,*admitted.route_permit,1,31,continuation_claims)==
               ems::Gro2ClaimStatusV1::AlreadyUnknown);
      }
      continuation_gateway.stop();
    };
    verify_continuation_claim(dir/"continuation-claim-success",Failure::None);
    verify_continuation_claim(dir/"continuation-ready-retention",Failure::ReadyRetention);
    verify_continuation_claim(dir/"continuation-unknown-retention",Failure::UnknownRetention);
    verify_continuation_claim(dir/"continuation-history-change",Failure::RetentionChangesHistory);
    verify_continuation_claim(dir/"continuation-publication",Failure::PublicationAuthority);
  }
  execution_projection::Grc2RouteOutboxV1 killed_outbox(
      killed_gro2_path,grc2_path,active_ingress,anchor,
      *recovered_reference,recovered_decisions,*manifest,registry,
      ems::Gro2WalOpenModeV1::RecoverExisting);
  assert(killed_outbox.unknown(94)==true &&
         killed_outbox.claim_fresh(
             94,*admitted.route_permit,1,31,claims)==
             ems::Gro2ClaimStatusV1::AlreadyUnknown &&
         claims.pending()==0);
  assert(killed_outbox.claim_fresh(94,*admitted.route_permit,1,32,claims)==
         ems::Gro2ClaimStatusV1::Unavailable);
  {
    execution_projection::Grc2RouteOutboxV1 revoked_outbox(
        dir/"revoked-authority.gro2",grc2_path,active_ingress,anchor,
        *recovered_reference,recovered_decisions,*manifest,registry,
        ems::Gro2WalOpenModeV1::CreateIfMissing);
    assert(revoked_outbox.enqueue_ready(86,*admitted.route_permit,1,31)==
           ems::Gro2ReadyStatusV1::Appended);
    bool checked_after_commit=false;
    const auto authority=[&] {
      checked_after_commit=revoked_outbox.unknown(86)==true;
      return !checked_after_commit;
    };
    assert(revoked_outbox.claim_fresh(
        86,*admitted.route_permit,1,31,claims,authority)==
        ems::Gro2ClaimStatusV1::Unavailable);
    assert(checked_after_commit && revoked_outbox.unknown(86)==true &&
           claims.pending()==0);
  }
  {
    execution_projection::Grc2RouteOutboxV1 replaced_outbox(
        dir/"route-changed-during-authority.gro2",grc2_path,active_ingress,anchor,
        *recovered_reference,recovered_decisions,*manifest,registry,
        ems::Gro2WalOpenModeV1::CreateIfMissing);
    assert(replaced_outbox.enqueue_ready(86,*admitted.route_permit,1,31)==
           ems::Gro2ReadyStatusV1::Appended);
    const auto moved_anchor=dir/"authority-check-moved-anchor";
    const auto replace_route_evidence=[&] {
      std::filesystem::rename(adapter_anchor_path,moved_anchor);
      return true;
    };
    const auto status=replaced_outbox.claim_fresh(
        86,*admitted.route_permit,1,31,claims,replace_route_evidence);
    std::filesystem::rename(moved_anchor,adapter_anchor_path);
    assert(status==ems::Gro2ClaimStatusV1::Unavailable &&
           replaced_outbox.unknown(86)==true && claims.pending()==0);
  }
  // A canonical rewrite of a different Ready must block publication while
  // the active plan keeps its durable one-way Unknown after reconciliation.
  for (const bool during_sync:{true,false}) {
    using Claim=ems::Gro2ClaimStatusV1;
    const auto prefix_path=dir/(during_sync ? "prefix-changed-during-unknown-sync.gro2" :
                                             "prefix-changed-during-authority.gro2");
    constexpr auto frame_size=ems::Gro2FrameV1{}.size();
    const auto rewrite_second_frame=[](int fd,const ems::Gro2FrameV1& frame) {
      assert(::pwrite(fd,frame.data(),frame.size(),frame_size)==
             static_cast<ssize_t>(frame.size()));
    };
    ems::Gro2FrameV1 altered{},original{};
    bool mutate_on_sync=false;
    {
      execution_projection::Grc2RouteOutboxV1 protected_outbox(
          prefix_path,grc2_path,active_ingress,anchor,*recovered_reference,
          recovered_decisions,*manifest,registry,ems::Gro2WalOpenModeV1::CreateIfMissing,
          [&](int fd) {
            if (mutate_on_sync) rewrite_second_frame(fd,altered);
            return ::fsync(fd);
          });
      assert(protected_outbox.enqueue_ready(86,*admitted.route_permit,1,31)==
             ems::Gro2ReadyStatusV1::Appended);
      assert(protected_outbox.enqueue_ready(87,*admitted_c.route_permit,2,31)==
             ems::Gro2ReadyStatusV1::Appended);
      auto second=protected_outbox.ready(87);
      assert(second);
      const auto saved=ems::encode_gro2(*second);
      ++second->fields[12];
      const auto changed=ems::encode_gro2(*second);
      assert(saved && changed && *saved!=*changed && ems::decode_gro2(*changed));
      original=*saved;
      altered=*changed;

      const int fd=::open(prefix_path.c_str(),O_WRONLY|O_CLOEXEC);
      assert(fd>=0);
      bool checked_at_publication=false;
      const auto verify_authority=[&] {
        assert(!during_sync && protected_outbox.unknown(86)==true && claims.pending()==0);
        checked_at_publication=true;
        rewrite_second_frame(fd,altered);
        assert(::fsync(fd)==0);
        return true;
      };
      mutate_on_sync=during_sync;
      const auto status=protected_outbox.claim_fresh(
          86,*admitted.route_permit,1,31,claims,verify_authority);
      assert(checked_at_publication==!during_sync);
      assert(status==(during_sync ? Claim::IoError : Claim::Unavailable));
      assert(claims.pending()==0 && !gateway.try_poll());
      rewrite_second_frame(fd,original);
      assert(::fsync(fd)==0 && ::close(fd)==0);
    }
    assert(std::filesystem::file_size(prefix_path)==3*frame_size);
    execution_projection::Grc2RouteOutboxV1 reopened(
        prefix_path,grc2_path,active_ingress,anchor,*recovered_reference,
        recovered_decisions,*manifest,registry,ems::Gro2WalOpenModeV1::RecoverExisting);
    assert(reopened.unknown(86)==true && reopened.unknown(87)==false);
    assert(reopened.claim_fresh(86,*admitted.route_permit,1,31,claims)==
           Claim::AlreadyUnknown && claims.pending()==0);
  }
  execution_projection::Grc2RouteOutboxV1 wrong_session_outbox(
      dir/"wrong-session.gro2",grc2_path,active_ingress,anchor,
      *recovered_reference,recovered_decisions,*manifest,registry,
      ems::Gro2WalOpenModeV1::CreateIfMissing);
  assert(wrong_session_outbox.enqueue_ready(
      90,*admitted.route_permit,1,32)==ems::Gro2ReadyStatusV1::Appended);
  assert(wrong_session_outbox.claim_fresh(
      90,*admitted.route_permit,1,32,claims)==
      ems::Gro2ClaimStatusV1::Unavailable);
  assert(wrong_session_outbox.unknown(90)==false && claims.pending()==0);
  const auto moved_manifest=dir/"moved-sources.gtm";
  std::filesystem::rename(manifest_path,moved_manifest);
  std::ofstream(manifest_path).close();
  assert(outbox.claim_fresh(86,*admitted.route_permit,1,31,claims)==
         ems::Gro2ClaimStatusV1::Unavailable);
  assert(outbox.unknown(86)==false && claims.pending()==0);
  std::filesystem::remove(manifest_path);
  std::filesystem::rename(moved_manifest,manifest_path);
  const auto moved_registry=dir/"moved-sources.gts";
  std::filesystem::rename(registry_path,moved_registry);
  std::ofstream(registry_path).close();
  assert(outbox.claim_fresh(86,*admitted.route_permit,1,31,claims)==
         ems::Gro2ClaimStatusV1::Unavailable);
  assert(outbox.unknown(86)==false && claims.pending()==0);
  std::filesystem::remove(registry_path);
  std::filesystem::rename(moved_registry,registry_path);
  const auto moved_reference=dir/"moved-reference.grf";
  std::filesystem::rename(dir/"reference.grf",moved_reference);
  std::ofstream(dir/"reference.grf").close();
  assert(outbox.claim_fresh(86,*admitted.route_permit,1,31,claims)==
         ems::Gro2ClaimStatusV1::Unavailable);
  assert(outbox.unknown(86)==false && claims.pending()==0);
  std::filesystem::remove(dir/"reference.grf");
  std::filesystem::rename(moved_reference,dir/"reference.grf");
  const auto moved_ingress=dir/"moved-fills.gtw";
  std::filesystem::rename(ingress_path,moved_ingress);
  std::ofstream(ingress_path).close();
  assert(outbox.claim_fresh(86,*admitted.route_permit,1,31,claims)==
         ems::Gro2ClaimStatusV1::Unavailable);
  assert(outbox.unknown(86)==false && claims.pending()==0);
  std::filesystem::remove(ingress_path);
  std::filesystem::rename(moved_ingress,ingress_path);
  int sync_count{};
  {
    execution_projection::Grc2RouteOutboxV1 failed_sync(
        dir/"failed-sync.gro2",grc2_path,active_ingress,anchor,
        *recovered_reference,recovered_decisions,*manifest,registry,
        ems::Gro2WalOpenModeV1::CreateIfMissing,
        [&](int fd) {
          if (++sync_count==2) { errno=EIO; return -1; }
          return ::fsync(fd);
        });
    assert(failed_sync.enqueue_ready(91,*admitted.route_permit,1,31)==
           ems::Gro2ReadyStatusV1::Appended);
    assert(failed_sync.claim_fresh(91,*admitted.route_permit,1,31,claims)==
           ems::Gro2ClaimStatusV1::IoError);
  }
  assert(claims.pending()==0);
  execution_projection::Grc2RouteOutboxV1 recovered_failed_sync(
      dir/"failed-sync.gro2",grc2_path,active_ingress,anchor,
      *recovered_reference,recovered_decisions,*manifest,registry,
      ems::Gro2WalOpenModeV1::RecoverExisting);
  assert(recovered_failed_sync.healthy() &&
         recovered_failed_sync.unknown(91)==true &&
         recovered_failed_sync.claim_fresh(
             91,*admitted.route_permit,1,31,claims)==
             ems::Gro2ClaimStatusV1::AlreadyUnknown &&
         claims.pending()==0);
  const char* fault_name="";
  const auto reject_changed_authority=[&] {
    const auto ready_status=outbox.enqueue_ready(
        95,*admitted.route_permit,1,31);
    if (ready_status!=ems::Gro2ReadyStatusV1::Unavailable)
      std::fprintf(stderr,"fault %s Ready status %d\n",fault_name,
                   static_cast<int>(ready_status));
    assert(ready_status==ems::Gro2ReadyStatusV1::Unavailable);
    const auto claim_status=outbox.claim_fresh(
        86,*admitted.route_permit,1,31,claims);
    if (claim_status!=ems::Gro2ClaimStatusV1::Unavailable)
      std::fprintf(stderr,"fault %s Claim status %d\n",fault_name,
                   static_cast<int>(claim_status));
    assert(claim_status==ems::Gro2ClaimStatusV1::Unavailable);
    assert(!outbox.ready(95) && outbox.unknown(86)==false &&
           claims.pending()==0);
  };
  // Change bytes under the same inode, not merely the named path. The
  // manifest and registry variants keep their frames' CRCs valid while
  // changing the registered producer/member identity.
  fault_name="Ingress";
  with_in_place_change(ingress_path,0,false,reject_changed_authority);
  fault_name="GQD1";
  with_in_place_change(dir/"decision.gqd",0,false,
                       reject_changed_authority);
  fault_name="GRF1";
  with_in_place_change(dir/"reference.grf",0,false,
                       reject_changed_authority);
  fault_name="manifest member";
  with_in_place_change(manifest_path,37,true,reject_changed_authority);
  fault_name="registry cut";
  with_in_place_change(registry_path,25,true,reject_changed_authority);
  auto missing_witness=adapter_anchor_path;
  missing_witness+=".missing";
  fault_name="missing GRC2 anchor witness";
  std::filesystem::rename(adapter_anchor_path,missing_witness);
  reject_changed_authority();
  std::filesystem::rename(missing_witness,adapter_anchor_path);
  assert(outbox.claim_fresh(86,*admitted.route_permit,1,31,claims)==
         ems::Gro2ClaimStatusV1::Claimed);
  assert(claims.pending()==1);
  assert(outbox.claim_fresh(87,*admitted_c.route_permit,2,31,claims)==
         ems::Gro2ClaimStatusV1::Backpressure);
  assert(outbox.unknown(87)==false && claims.pending()==1);
  pause_gateway.store(false,std::memory_order_release);
  const auto response=wait_for<gateway_sim::AsyncGatewayResponseV1>(
      [&] { return gateway.try_poll(); });
  assert(response && response->status==
         gateway_sim::AsyncGatewayResponseStatusV1::HandoffObserved &&
         response->plan.plan_id==86 &&
         response->plan.expected_venue_session_id==31 &&
         outbox.unknown(86)==true);
  assert(outbox.claim_fresh(87,*admitted_c.route_permit,2,31,claims)==
         ems::Gro2ClaimStatusV1::Claimed);
  const auto response_c=wait_for<gateway_sim::AsyncGatewayResponseV1>(
      [&] { return gateway.try_poll(); });
  assert(response_c && response_c->plan.plan_id==87 &&
         outbox.unknown(87)==true);
  const auto fill=gateway_sim::SimulatedGatewayV1::fill(
      response->plan,stream,2,702,602,31,4,100);
  assert(fill);
  const auto committed=active_ingress.commit_durable(*fill);
  assert(committed.status==execution::IngressAppendStatus::DurableCommitted);
  const auto classified_fill=active_ingress.apply_committed();
  assert(classified_fill.status==
         execution::IngressAppendStatus::BusinessApplied);
  const auto source_cut=active_ingress.validated_complete_prefix_cut();
  assert(source_cut && source_cut->sequence==2);
  const execution::AsyncIngressSourceCutV1 report_source{
      stream,source_file,*source_cut};
  execution_projection::Grc2RouteOutboxV1 advanced_source(
      dir/"advanced.gro2",grc2_path,active_ingress,anchor,
      *recovered_reference,recovered_decisions,*manifest,registry,
      ems::Gro2WalOpenModeV1::CreateIfMissing);
  assert(advanced_source.enqueue_ready(92,*admitted.route_permit,1,31)==
         ems::Gro2ReadyStatusV1::Unavailable);
  assert(active_ingress.validates_complete_prefix_cut(
      applied.cut->source.prefix));
  assert(active_ingress.validates_complete_prefix_cut(
      report_source.prefix));
  assert(anchor.verifies_witnessed_ack(admitted.route_permit->ack()));
  const auto bound=outbox.session_bound_unknown_plan_for_source(
      86,report_source);
  assert(bound && bound->plan_id==86 &&
         bound->risk_token==admitted.route_permit->admission().token);
  auto wrong_cut=report_source;
  wrong_cut.prefix.crc32^=1;
  assert(!outbox.session_bound_unknown_plan_for_source(86,wrong_cut));
  auto noncanonical=*outbox.ready(86);
  noncanonical.fields[0]=93;
  noncanonical.fields[20]|=1ULL<<32U;
  {
    ems::Gro2WalV1 raw(dir/"noncanonical.gro2");
    assert(raw.append_ready(noncanonical)==
           ems::Gro2ReadyStatusV1::Appended);
    assert(raw.append_unknown(93)==
           ems::Gro2UnknownStatusV1::Appended);
  }
  execution_projection::Grc2RouteOutboxV1 changed_crc(
      dir/"noncanonical.gro2",grc2_path,active_ingress,anchor,
      *recovered_reference,recovered_decisions,*manifest,registry);
  assert(!changed_crc.session_bound_unknown_plan_for_source(
      93,report_source));
  gateway.stop();
  std::filesystem::remove_all(dir);
  worker_economic_route_flow();
}
