#include <gtrader/ems/durable_grc1_route_outbox_v1.hpp>
#include <gtrader/gateway_sim/async_simulated_gateway_v1.hpp>
#include <gtrader/gateway_sim/simulated_gateway_v1.hpp>

#include <cassert>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <thread>
#include <fcntl.h>
#include <unistd.h>

using namespace gtrader;

namespace {
struct GatewayClaimProbe {
  std::chrono::steady_clock::time_point before;
  std::uint64_t successful_ns{};
  std::uint64_t successful_count{};
};
void before_gateway_claim(void* context) noexcept {
  auto& probe=*static_cast<GatewayClaimProbe*>(context);
  probe.before=std::chrono::steady_clock::now();
}
void after_gateway_claim(void* context,bool consumed) noexcept {
  if (!consumed) return;
  auto& probe=*static_cast<GatewayClaimProbe*>(context);
  probe.successful_ns=static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now()-probe.before).count());
  ++probe.successful_count;
}
struct GatewayTraceContext {
  bool emitted{},inside{};
};
void before_gateway_trace(void* context) noexcept {
  auto& trace=*static_cast<GatewayTraceContext*>(context);
  if (trace.emitted) return;
  constexpr char begin[]="GTRADER_SPSC_BEGIN:gateway_claim\n";
  assert(::write(STDERR_FILENO,begin,sizeof(begin)-1)==sizeof(begin)-1);
  trace.inside=true;
  trace.emitted=true;
  if (std::getenv("GTRADER_SPSC_TRACE_INJECT_IO")) {
    const int fd=::open("/dev/null",O_RDONLY|O_CLOEXEC);
    assert(fd>=0);
    assert(::close(fd)==0);
  }
}
void after_gateway_trace(void* context,bool) noexcept {
  auto& trace=*static_cast<GatewayTraceContext*>(context);
  if (!trace.inside) return;
  constexpr char end[]="GTRADER_SPSC_END:gateway_claim\n";
  assert(::write(STDERR_FILENO,end,sizeof(end)-1)==sizeof(end)-1);
  trace.inside=false;
}
} // namespace

int main() {
  char directory[]="/tmp/gtrader-grc1-outbox-XXXXXX";
  assert(::mkdtemp(directory));
  const auto root=std::filesystem::path(directory);
  const auto ingress_path=root/"fills.gtw";
  const auto registry_path=root/"sources.gts";
  const auto manifest_path=root/"sources.gtm";
  const execution::IngressStreamV1 stream{1,90,7,42};
  {
    execution::ExecutionIngressJournal ingress(ingress_path,stream);
    execution_flow::DurableIngressSourceRegistry registry(registry_path);
    assert(ingress.healthy() && registry.register_source(ingress));
    assert(execution_flow::DurableSourceManifestV1::publish(
        manifest_path,1,registry,{stream}));
  }
  auto registry=std::make_shared<execution_flow::DurableIngressSourceRegistry>(
      registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
  auto manifest_value=execution_flow::DurableSourceManifestV1::recover(
      manifest_path);
  auto sources_value=execution_flow::open_registered_sources(*registry);
  assert(manifest_value && sources_value && sources_value->size()==1);
  auto manifest=std::make_shared<execution_flow::DurableSourceManifestV1>(
      std::move(*manifest_value));
  auto sources=std::make_shared<execution_flow::OpenedIngressSourcesV1>(
      std::move(*sources_value));
  const strategy_sim::QuoteSourceV1 quote_source{1,20,3,7};
  const contracts::MarketReferenceV1 market{
      {1,1,"USD",2},{2,1,"America/New_York"},
      {1,10,300,1},{7,99,1,1,2,{1,2},{1,0},{100,0}}};
  market_reference::DurableMarketReferenceV1 reference(root/"reference.grf");
  assert(reference.publish(1,market)==
         market_reference::ReferencePublishStatusV1::Published);
  const auto reference_value=reference.current();
  assert(reference_value);
  auto reference_cut=std::make_shared<
      market_reference::TrustedMarketReferenceCutV1>(*reference_value);
  const strategy_sim::StrategyIntentConfigV1 config{
      quote_source,10,300,7,99,contracts::Side::Buy,100,4,99,10,10};
  auto decisions=std::make_shared<strategy_sim::DurableQuoteDecisionV1>(
      root/"decision.gqd",config,root/"reference.grf",
      strategy_sim::DecisionJournalOpenModeV1::CreateNew,reference_value);
  const strategy_sim::NormalizedTopOfBookV1 quote{
      quote_source,1,7,99,100,101,{2,1,20241128},98,99,2,4};
  assert(decisions->evaluate(quote,105).intent);
  const auto candidate_value=decisions->candidate_receipt(0);
  assert(candidate_value);
  auto candidate=std::make_shared<strategy_sim::DurableCandidateReceiptV1>(
      *candidate_value);
  auto state=std::make_shared<trading_sim::PreallocatedRiskOmsV1>(
      1,1,2,2,4);
  assert(state->preload_limit({1,10,99},10));
  assert(state->preload_order({1,901,1,10,7,99,8,contracts::Side::Buy}));
  assert(state->seal());
  const auto fingerprint=state->preload_fingerprint(7,11);
  assert(fingerprint);
  const auto grc_path=root/"commands.grc1";
  auto worker=std::make_shared<trading_sim::AsyncRiskOmsJournalWorkerV1>(
      grc_path,trading_sim::Grc1IdentityV1{7,11,*fingerprint},2,2,4);
  assert(worker->start()==trading_sim::Grc1WorkerStartStatusV1::Ready);
  assert(worker->bind_owner());
  auto gate=std::make_shared<trading_sim::CommitGateV1>(
      state,worker,7,11);
  assert(gate->initialize()==trading_sim::CommitGateInitStatusV1::Ready);
  trading_sim::PreallocatedRiskOmsV1 foreign_state(1,1,2,2,4);
  assert(foreign_state.preload_limit({1,10,99},10));
  assert(foreign_state.preload_order(
      {1,901,1,10,7,99,8,contracts::Side::Buy}));
  assert(foreign_state.seal());
  trading_sim::CommitGateV1 foreign_gate(foreign_state,
      trading_sim::make_grc1_worker_port(*worker),7,11);
  assert(foreign_gate.initialize()==
         trading_sim::CommitGateInitStatusV1::Ready);
  const trading_sim::RiskOmsCommandV1 command{
      1,11,candidate->intent,901,1,801};
  assert(gate->submit(command).status==
         trading_sim::CommitGateSubmitStatusV1::TransportAccepted);
  const auto deadline=std::chrono::steady_clock::now()+
      std::chrono::seconds(5);
  trading_sim::CommitGatePollResultV1 result;
  while ((result=gate->poll()).status==
             trading_sim::CommitGatePollStatusV1::Pending &&
         std::chrono::steady_clock::now()<deadline)
    std::this_thread::yield();
  assert(result.status==trading_sim::CommitGatePollStatusV1::BusinessApplied &&
         result.cut);
  std::atomic<int> sync_count{};
  std::atomic<bool> unknown_sync_entered{},allow_unknown_sync{};
  ems::DurableGrc1RouteOutboxV1 outbox(root/"route.gro2",grc_path,
      ems::Gro2WalOpenModeV1::CreateIfMissing,[&](int fd) {
        if (sync_count.fetch_add(1,std::memory_order_acq_rel)==1) {
          unknown_sync_entered.store(true,std::memory_order_release);
          while (!allow_unknown_sync.load(std::memory_order_acquire))
            std::this_thread::yield();
        }
        return ::fsync(fd);
      });
  assert(outbox.healthy());
  assert(outbox.enqueue_ready(70,*result.cut,*reference_cut,*decisions,
      *candidate,*manifest,*registry,*sources)==
      ems::Gro2ReadyStatusV1::Appended);
  assert(outbox.unknown(70)==false);
  assert(outbox.enqueue_ready(70,*result.cut,*reference_cut,*decisions,
      *candidate,*manifest,*registry,*sources)==
      ems::Gro2ReadyStatusV1::Replay);
  ems::GatewayClaimQueueV1 foreign_queue(1);
  assert(foreign_queue.bind_producer());
  assert(outbox.claim_fresh(70,*result.cut,*reference_cut,*decisions,
      *candidate,*manifest,*registry,*sources,foreign_gate,foreign_queue)==
      ems::Gro2ClaimStatusV1::Unavailable);
  assert(outbox.unknown(70)==false && foreign_queue.pending()==0);
  ems::DurableGrc1RouteOutboxV1 wrong_grc(
      root/"wrong-route.gro2",root/"absent.grc1");
  assert(wrong_grc.enqueue_ready(72,*result.cut,*reference_cut,*decisions,
      *candidate,*manifest,*registry,*sources)==
      ems::Gro2ReadyStatusV1::Unavailable);
  auto bad_candidate=*candidate;
  bad_candidate.intent.open_quantity_lots++;
  assert(outbox.enqueue_ready(71,*result.cut,*reference_cut,*decisions,
      bad_candidate,*manifest,*registry,*sources)==
      ems::Gro2ReadyStatusV1::Unavailable);
  ems::GatewayClaimQueueV1 bound_without_gateway(1);
  assert(bound_without_gateway.bind_producer());
  assert(bound_without_gateway.bind_consumer());
  assert(outbox.claim_fresh(70,*result.cut,*reference_cut,*decisions,
      *candidate,*manifest,*registry,*sources,*gate,
      bound_without_gateway)==ems::Gro2ClaimStatusV1::Unavailable);
  assert(outbox.unknown(70)==false &&
         bound_without_gateway.pending()==0);
  ems::GatewayClaimQueueV1 gateway_queue(1);
  std::atomic<bool> may_pop{true};
  gateway_sim::AsyncSimulatedGatewayV1 gateway(
      gateway_queue,1,&may_pop);
  assert(gateway.start()==gateway_sim::AsyncGatewayStartStatusV1::Ready);
  assert(gateway.bind_response_owner());
  std::atomic<ems::Gro2ClaimStatusV1> claim_status{
      ems::Gro2ClaimStatusV1::Unavailable};
  std::thread outbox_thread([&] {
    assert(gateway_queue.bind_producer());
    claim_status.store(outbox.claim_fresh(70,*result.cut,*reference_cut,
        *decisions,*candidate,*manifest,*registry,*sources,*gate,
        gateway_queue),std::memory_order_release);
  });
  const auto gateway_sync_deadline=std::chrono::steady_clock::now()+
      std::chrono::seconds(5);
  while (!unknown_sync_entered.load(std::memory_order_acquire) &&
         std::chrono::steady_clock::now()<gateway_sync_deadline)
    std::this_thread::yield();
  assert(unknown_sync_entered.load(std::memory_order_acquire));
  assert(!gateway.try_poll() && gateway_queue.pending()==0);
  // Reserved, but durable Unknown has not synced: nothing is visible.
  allow_unknown_sync.store(true,std::memory_order_release);
  outbox_thread.join();
  assert(claim_status.load(std::memory_order_acquire)==
         ems::Gro2ClaimStatusV1::Claimed && outbox.unknown(70)==true &&
         gateway_queue.pending()==1);
  assert(outbox.claim_fresh(70,*result.cut,*reference_cut,*decisions,
      *candidate,*manifest,*registry,*sources,*gate,gateway_queue)==
      ems::Gro2ClaimStatusV1::AlreadyUnknown);
  may_pop.store(false,std::memory_order_release);
  gateway_sim::AsyncGatewayResponseV1 consumed;
  bool observed=false;
  while (!observed &&
         std::chrono::steady_clock::now()<gateway_sync_deadline) {
    if (const auto response=gateway.try_poll()) {
      consumed=*response;
      observed=true;
    } else std::this_thread::yield();
  }
  assert(observed && consumed.plan.plan_id==70 &&
         consumed.plan.risk_token==result.cut->admission().token);
  gateway.stop();
  assert(!outbox.session_bound_unknown_plan(70)); // legacy V1 stays legacy
  const auto bound_route_path=root/"bound-route.gro2";
  {
    ems::DurableGrc1RouteOutboxV1 bound_outbox(bound_route_path,grc_path);
    assert(bound_outbox.enqueue_ready(85,*result.cut,*reference_cut,
        *decisions,*candidate,*manifest,*registry,*sources,31)==
        ems::Gro2ReadyStatusV1::Appended);
    assert(!bound_outbox.session_bound_unknown_plan(85)); // Ready only
    assert(bound_outbox.enqueue_ready(85,*result.cut,*reference_cut,
        *decisions,*candidate,*manifest,*registry,*sources,32)==
        ems::Gro2ReadyStatusV1::Conflict);
    ems::GatewayClaimQueueV1 bound_queue(1);
    gateway_sim::AsyncSimulatedGatewayV1 bound_gateway(
        bound_queue,1,nullptr,nullptr,nullptr,31);
    assert(bound_gateway.start()==
           gateway_sim::AsyncGatewayStartStatusV1::Ready);
    assert(bound_gateway.bind_response_owner());
    assert(bound_queue.bind_producer());
    assert(bound_outbox.claim_fresh(85,*result.cut,*reference_cut,
        *decisions,*candidate,*manifest,*registry,*sources,*gate,
        bound_queue,32)==ems::Gro2ClaimStatusV1::Unavailable);
    assert(bound_outbox.unknown(85)==false && bound_queue.pending()==0);
    assert(bound_outbox.claim_fresh(85,*result.cut,*reference_cut,
        *decisions,*candidate,*manifest,*registry,*sources,*gate,
        bound_queue,31)==ems::Gro2ClaimStatusV1::Claimed);
    const auto bound_plan=bound_outbox.session_bound_unknown_plan(85);
    assert(bound_plan && bound_plan->plan_id==85 &&
           bound_plan->expected_venue_session_id==31 &&
           bound_plan->risk_token==result.cut->admission().token);
    std::optional<gateway_sim::AsyncGatewayResponseV1> bound_response;
    const auto bound_deadline=std::chrono::steady_clock::now()+
        std::chrono::seconds(5);
    while (!(bound_response=bound_gateway.try_poll()) &&
           std::chrono::steady_clock::now()<bound_deadline)
      std::this_thread::yield();
    assert(bound_response && bound_response->plan==*bound_plan);
    assert(!gateway_sim::SimulatedGatewayV1::fill(
        *bound_plan,stream,1,801,601,32,2,bound_plan->limit_price_ticks));
    const auto matching=gateway_sim::SimulatedGatewayV1::fill(
        *bound_plan,stream,1,801,601,31,2,bound_plan->limit_price_ticks);
    assert(matching && matching->venue_session_id==31 &&
           matching->envelope.causation_id==85);
    bound_gateway.stop();
  }
  {
    ems::DurableGrc1RouteOutboxV1 recovered_bound(bound_route_path,
        grc_path,ems::Gro2WalOpenModeV1::RecoverExisting);
    const auto restored=recovered_bound.session_bound_unknown_plan(85);
    assert(restored && restored->expected_venue_session_id==31 &&
           restored->order_id==901 && restored->reservation_id==801);
  }
  {
    ems::DurableGrc1RouteOutboxV1 blocked_outbox(
        root/"blocked-session.gro2",grc_path);
    assert(blocked_outbox.enqueue_ready(86,*result.cut,*reference_cut,
        *decisions,*candidate,*manifest,*registry,*sources,31)==
        ems::Gro2ReadyStatusV1::Appended);
    ems::GatewayClaimQueueV1 blocked_queue(1);
    gateway_sim::AsyncSimulatedGatewayV1 wrong_gateway(
        blocked_queue,1,nullptr,nullptr,nullptr,32);
    assert(wrong_gateway.start()==
           gateway_sim::AsyncGatewayStartStatusV1::Ready);
    assert(wrong_gateway.bind_response_owner());
    assert(blocked_queue.bind_producer());
    assert(blocked_outbox.claim_fresh(86,*result.cut,*reference_cut,
        *decisions,*candidate,*manifest,*registry,*sources,*gate,
        blocked_queue,31)==ems::Gro2ClaimStatusV1::Claimed);
    const auto inspect_until=std::chrono::steady_clock::now()+
        std::chrono::milliseconds(100);
    while (std::chrono::steady_clock::now()<inspect_until)
      std::this_thread::yield();
    assert(blocked_queue.pending()==1 && !wrong_gateway.try_poll());
    ::alarm(5);
    wrong_gateway.stop();
    ::alarm(0);
    assert(blocked_queue.pending()==1);
  }
  const auto uncertain_outbox_path=root/"uncertain-route.gro2";
  {
    int failed_sync_count{};
    ems::DurableGrc1RouteOutboxV1 uncertain(
        uncertain_outbox_path,grc_path,
        ems::Gro2WalOpenModeV1::CreateIfMissing,[&](int fd) {
          if (++failed_sync_count==2) { errno=EIO; return -1; }
          return ::fsync(fd);
        });
    assert(uncertain.enqueue_ready(75,*result.cut,*reference_cut,*decisions,
        *candidate,*manifest,*registry,*sources)==
        ems::Gro2ReadyStatusV1::Appended);
    ems::GatewayClaimQueueV1 denied_queue(1);
    assert(denied_queue.bind_producer());
    gateway_sim::AsyncSimulatedGatewayV1 denied_gateway(denied_queue,1);
    assert(denied_gateway.start()==
           gateway_sim::AsyncGatewayStartStatusV1::Ready);
    assert(uncertain.claim_fresh(75,*result.cut,*reference_cut,*decisions,
        *candidate,*manifest,*registry,*sources,*gate,denied_queue)==
        ems::Gro2ClaimStatusV1::IoError);
    assert(denied_queue.pending()==0 && !uncertain.healthy());
    denied_gateway.stop();
  }
  {
    ems::Gro2WalV1 recovered(
        uncertain_outbox_path,ems::Gro2WalOpenModeV1::RecoverExisting);
    assert(recovered.healthy() && recovered.unknown(75)==true);
  }
  std::atomic<int> simulated_sync_count{};
  std::atomic<bool> simulated_sync_entered{},allow_simulated_sync{};
  ems::DurableGrc1RouteOutboxV1 simulated_outbox(
      root/"simulated-route.gro2",grc_path,
      ems::Gro2WalOpenModeV1::CreateIfMissing,[&](int fd) {
        if (simulated_sync_count.fetch_add(1,std::memory_order_acq_rel)==1) {
          simulated_sync_entered.store(true,std::memory_order_release);
          while (!allow_simulated_sync.load(std::memory_order_acquire))
            std::this_thread::yield();
        }
        return ::fsync(fd);
      });
  assert(simulated_outbox.enqueue_ready(77,*result.cut,*reference_cut,
      *decisions,*candidate,*manifest,*registry,*sources)==
      ems::Gro2ReadyStatusV1::Appended);
  ems::GatewayClaimQueueV1 simulated_queue(1);
  gateway_sim::AsyncSimulatedGatewayV1 simulated_gateway(simulated_queue,1);
  assert(simulated_gateway.start()==
      gateway_sim::AsyncGatewayStartStatusV1::Ready);
  assert(simulated_gateway.bind_response_owner());
  assert(!simulated_gateway.try_poll());
  std::atomic<ems::Gro2ClaimStatusV1> simulated_claim{
      ems::Gro2ClaimStatusV1::Unavailable};
  std::thread simulated_outbox_thread([&] {
    assert(simulated_queue.bind_producer());
    simulated_claim.store(simulated_outbox.claim_fresh(77,*result.cut,
        *reference_cut,*decisions,*candidate,*manifest,*registry,*sources,
        *gate,simulated_queue),std::memory_order_release);
  });
  const auto sync_deadline=std::chrono::steady_clock::now()+
      std::chrono::seconds(5);
  while (!simulated_sync_entered.load(std::memory_order_acquire) &&
         std::chrono::steady_clock::now()<sync_deadline)
    std::this_thread::yield();
  assert(simulated_sync_entered.load(std::memory_order_acquire));
  assert(!simulated_gateway.try_poll() && simulated_queue.pending()==0);
  allow_simulated_sync.store(true,std::memory_order_release);
  simulated_outbox_thread.join();
  assert(simulated_claim.load(std::memory_order_acquire)==
         ems::Gro2ClaimStatusV1::Claimed);
  std::optional<gateway_sim::AsyncGatewayResponseV1> response;
  const auto response_deadline=std::chrono::steady_clock::now()+
      std::chrono::seconds(5);
  while (!(response=simulated_gateway.try_poll()) &&
         std::chrono::steady_clock::now()<response_deadline)
    std::this_thread::yield();
  assert(response && response->plan.plan_id==77 &&
         response->status==gateway_sim::AsyncGatewayResponseStatusV1::
             HandoffObserved);
  assert(simulated_outbox.unknown(77)==true);
  assert(!simulated_gateway.try_poll());
  simulated_gateway.stop();
  ems::DurableGrc1RouteOutboxV1 stopped_gateway_outbox(
      root/"stopped-gateway-route.gro2",grc_path);
  assert(stopped_gateway_outbox.enqueue_ready(80,*result.cut,
      *reference_cut,*decisions,*candidate,*manifest,*registry,*sources)==
      ems::Gro2ReadyStatusV1::Appended);
  ems::GatewayClaimQueueV1 closed_queue(1);
  gateway_sim::AsyncSimulatedGatewayV1 closed_gateway(closed_queue,1);
  assert(closed_gateway.start()==
      gateway_sim::AsyncGatewayStartStatusV1::Ready);
  closed_gateway.stop();
  assert(closed_queue.bind_producer());
  assert(stopped_gateway_outbox.claim_fresh(80,*result.cut,*reference_cut,
      *decisions,*candidate,*manifest,*registry,*sources,*gate,
      closed_queue)==ems::Gro2ClaimStatusV1::Unavailable);
  assert(stopped_gateway_outbox.unknown(80)==false &&
         closed_queue.pending()==0);
  int throw_sync_count{};
  ems::DurableGrc1RouteOutboxV1 throwing_outbox(
      root/"throwing-route.gro2",grc_path,
      ems::Gro2WalOpenModeV1::CreateIfMissing,[&](int fd) {
        if (++throw_sync_count==2)
          throw std::runtime_error("injected Unknown sync failure");
        return ::fsync(fd);
      });
  assert(throwing_outbox.enqueue_ready(84,*result.cut,*reference_cut,
      *decisions,*candidate,*manifest,*registry,*sources)==
      ems::Gro2ReadyStatusV1::Appended);
  ems::GatewayClaimQueueV1 throwing_queue(1);
  gateway_sim::AsyncSimulatedGatewayV1 throwing_gateway(throwing_queue,1);
  assert(throwing_gateway.start()==
      gateway_sim::AsyncGatewayStartStatusV1::Ready);
  assert(throwing_queue.bind_producer());
  bool sync_threw{};
  try {
    (void)throwing_outbox.claim_fresh(84,*result.cut,*reference_cut,
        *decisions,*candidate,*manifest,*registry,*sources,*gate,
        throwing_queue);
  } catch (const std::runtime_error&) {
    sync_threw=true;
  }
  assert(sync_threw && throwing_queue.pending()==0);
  ::alarm(5);
  throwing_gateway.stop();
  ::alarm(0);
  ems::DurableGrc1RouteOutboxV1 stopped_outbox(
      root/"stopped-route.gro2",grc_path);
  assert(stopped_outbox.enqueue_ready(76,*result.cut,*reference_cut,*decisions,
      *candidate,*manifest,*registry,*sources)==
      ems::Gro2ReadyStatusV1::Appended);
  const auto recovered_route_path=root/"recovered-route.gro2";
  const auto recovered_bound_path=root/"recovered-bound-route.gro2";
  {
    ems::DurableGrc1RouteOutboxV1 recovered_seed(
        recovered_route_path,grc_path);
    assert(recovered_seed.enqueue_ready(82,*result.cut,*reference_cut,
        *decisions,*candidate,*manifest,*registry,*sources)==
        ems::Gro2ReadyStatusV1::Appended);
    ems::DurableGrc1RouteOutboxV1 bound_seed(
        recovered_bound_path,grc_path);
    assert(bound_seed.enqueue_ready(87,*result.cut,*reference_cut,
        *decisions,*candidate,*manifest,*registry,*sources,31)==
        ems::Gro2ReadyStatusV1::Appended);
  }
  worker->stop();
  auto replay_worker=std::make_shared<
      trading_sim::AsyncRiskOmsJournalWorkerV1>(
      grc_path,trading_sim::Grc1IdentityV1{7,11,*fingerprint},2,2,4);
  assert(replay_worker->start()==
         trading_sim::Grc1WorkerStartStatusV1::Ready);
  assert(replay_worker->bind_owner());
  auto replay_state=std::make_shared<trading_sim::PreallocatedRiskOmsV1>(
      1,1,2,2,4);
  assert(replay_state->preload_limit({1,10,99},10));
  assert(replay_state->preload_order(
      {1,901,1,10,7,99,8,contracts::Side::Buy}));
  assert(replay_state->seal());
  auto replay_gate=std::make_shared<trading_sim::CommitGateV1>(
      replay_state,replay_worker,7,11);
  assert(replay_gate->initialize()==
         trading_sim::CommitGateInitStatusV1::Ready);
  const auto replay_receipt=replay_gate->replayed_receipt(1);
  assert(replay_receipt);
  ems::DurableGrc1RouteOutboxV1 recovered_outbox(recovered_route_path,
      grc_path,ems::Gro2WalOpenModeV1::RecoverExisting);
  ems::GatewayClaimQueueV1 recovered_queue(1);
  GatewayClaimProbe gateway_probe;
  GatewayTraceContext trace_context;
  const bool trace_gateway=std::getenv("GTRADER_SPSC_TRACE_WINDOW") &&
      std::string_view(std::getenv("GTRADER_SPSC_TRACE_WINDOW"))=="gateway_claim";
  std::atomic<bool> trace_pause{trace_gateway};
  const gateway_sim::AsyncGatewayTraceHookV1 gateway_trace{
      before_gateway_claim,after_gateway_claim,&gateway_probe};
  const gateway_sim::AsyncGatewayTraceHookV1 syscall_trace{
      before_gateway_trace,after_gateway_trace,&trace_context};
  gateway_sim::AsyncSimulatedGatewayV1 recovered_gateway(
      recovered_queue,1,trace_gateway ? &trace_pause : nullptr,
      nullptr,nullptr,0,
      trace_gateway ? syscall_trace :
      std::getenv("GTRADER_SPSC_BENCHMARK_SAMPLE") ? gateway_trace :
          gateway_sim::AsyncGatewayTraceHookV1{});
  assert(recovered_gateway.start()==
      gateway_sim::AsyncGatewayStartStatusV1::Ready);
  assert(recovered_gateway.bind_response_owner());
  assert(recovered_queue.bind_producer());
  assert(recovered_outbox.claim_recovered(83,*replay_receipt,*reference_cut,
      *decisions,*candidate,*manifest,*registry,*sources,*replay_gate,
      recovered_queue)==ems::Gro2ClaimStatusV1::Missing);
  const auto claim_start=std::chrono::steady_clock::now();
  const auto measured_claim=recovered_outbox.claim_recovered(82,*replay_receipt,*reference_cut,
      *decisions,*candidate,*manifest,*registry,*sources,*replay_gate,
      recovered_queue);
  const auto claim_end=std::chrono::steady_clock::now();
  assert(measured_claim==ems::Gro2ClaimStatusV1::Claimed);
  trace_pause.store(false,std::memory_order_release);
  std::optional<gateway_sim::AsyncGatewayResponseV1> recovered_response;
  const auto gateway_start=std::chrono::steady_clock::now();
  const auto recovered_deadline=std::chrono::steady_clock::now()+
      std::chrono::seconds(5);
  while (!(recovered_response=recovered_gateway.try_poll()) &&
         std::chrono::steady_clock::now()<recovered_deadline)
    std::this_thread::yield();
  const auto gateway_end=std::chrono::steady_clock::now();
  assert(recovered_response && recovered_response->plan.plan_id==82);
  assert(recovered_outbox.claim_recovered(82,*replay_receipt,*reference_cut,
      *decisions,*candidate,*manifest,*registry,*sources,*replay_gate,
      recovered_queue)==ems::Gro2ClaimStatusV1::AlreadyUnknown);
  recovered_gateway.stop();
  if (std::getenv("GTRADER_SPSC_BENCHMARK_SAMPLE"))
    assert(gateway_probe.successful_count==1 &&
           gateway_probe.successful_ns>0);
  ems::DurableGrc1RouteOutboxV1 recovered_bound_outbox(
      recovered_bound_path,grc_path,
      ems::Gro2WalOpenModeV1::RecoverExisting);
  assert(!recovered_bound_outbox.session_bound_unknown_plan(87));
  ems::GatewayClaimQueueV1 recovered_bound_queue(1);
  gateway_sim::AsyncSimulatedGatewayV1 recovered_bound_gateway(
      recovered_bound_queue,1,nullptr,nullptr,nullptr,31);
  assert(recovered_bound_gateway.start()==
         gateway_sim::AsyncGatewayStartStatusV1::Ready);
  assert(recovered_bound_queue.bind_producer());
  assert(recovered_bound_outbox.claim_recovered(87,*replay_receipt,
      *reference_cut,*decisions,*candidate,*manifest,*registry,*sources,
      *replay_gate,recovered_bound_queue,32)==
      ems::Gro2ClaimStatusV1::Unavailable);
  assert(recovered_bound_outbox.unknown(87)==false &&
         recovered_bound_queue.pending()==0);
  assert(recovered_bound_outbox.claim_recovered(87,*replay_receipt,
      *reference_cut,*decisions,*candidate,*manifest,*registry,*sources,
      *replay_gate,recovered_bound_queue,31)==
      ems::Gro2ClaimStatusV1::Claimed);
  const auto recovered_bound_plan=
      recovered_bound_outbox.session_bound_unknown_plan(87);
  assert(recovered_bound_plan &&
         recovered_bound_plan->expected_venue_session_id==31);
  recovered_bound_gateway.stop();
  replay_worker->stop();
  assert(!outbox.unknown(71));
  bad_candidate=*candidate;
  bad_candidate.frame_crc^=1;
  assert(outbox.enqueue_ready(71,*result.cut,*reference_cut,*decisions,
      bad_candidate,*manifest,*registry,*sources)==
      ems::Gro2ReadyStatusV1::Unavailable);
  const auto empty_cut=(*sources)[0]->validated_wal_cut();
  assert(empty_cut && empty_cut->first==0);
  {
    std::ofstream changed_wal(ingress_path,std::ios::binary|std::ios::app);
    changed_wal.put('X');
    changed_wal.flush();
    assert(changed_wal);
  }
  assert(outbox.enqueue_ready(71,*result.cut,*reference_cut,*decisions,
      *candidate,*manifest,*registry,*sources)==
      ems::Gro2ReadyStatusV1::Unavailable);
  std::filesystem::resize_file(ingress_path,empty_cut->first);
  assert((*sources)[0]->validated_wal_cut());
  const execution::TradeReportV1 report{
      runtime::EventEnvelopeV1{1,1,7,90,1,800,700,1},
      101,101,3,10,4001,7,99,contracts::Side::Buy,4,12345};
  assert((*sources)[0]->commit_durable(report).status==
         execution::IngressAppendStatus::DurableCommitted);
  assert(outbox.enqueue_ready(71,*result.cut,*reference_cut,*decisions,
      *candidate,*manifest,*registry,*sources)==
      ems::Gro2ReadyStatusV1::Unavailable);
  assert(!outbox.unknown(71));
  ems::GatewayClaimQueueV1 stopped_queue(1);
  assert(stopped_queue.bind_producer());
  assert(stopped_outbox.claim_fresh(76,*result.cut,*reference_cut,*decisions,
      *candidate,*manifest,*registry,*sources,*gate,stopped_queue)==
      ems::Gro2ClaimStatusV1::Unavailable);
  assert(stopped_outbox.unknown(76)==false && stopped_queue.pending()==0);
  if (std::getenv("GTRADER_SPSC_BENCHMARK_SAMPLE")) {
    const auto durable_ns=std::chrono::duration_cast<std::chrono::nanoseconds>(
        claim_end-claim_start).count();
    const auto gateway_ns=std::chrono::duration_cast<std::chrono::nanoseconds>(
        gateway_end-gateway_start).count();
    std::fprintf(stderr,
        "{\"scenario\":\"grc1_claim\",\"capacity\":1,\"iterations\":1,"
        "\"transport_ns\":%llu,\"durable_ns\":%llu,"
        "\"gateway_ns\":%llu,\"gateway_side_ns\":%llu,"
        "\"allocations\":null,"
        "\"publish_ns\":null,\"take_apply_ns\":null,"
        "\"batch_elapsed_ns\":null}\n",
        static_cast<unsigned long long>(durable_ns+gateway_ns),
        static_cast<unsigned long long>(durable_ns),
        static_cast<unsigned long long>(gateway_ns),
        static_cast<unsigned long long>(gateway_probe.successful_ns));
  }
  std::filesystem::remove_all(root);
}
