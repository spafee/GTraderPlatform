#include <gtrader/ems/durable_grc1_route_outbox_v1.hpp>
#include <gtrader/gateway_sim/async_simulated_gateway_v1.hpp>

#include <cassert>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <thread>
#include <unistd.h>

using namespace gtrader;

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
  execution_flow::DurableIngressSourceRegistry registry(registry_path,
      execution_flow::SourceRegistryOpenMode::RecoverExisting);
  const auto manifest=execution_flow::DurableSourceManifestV1::recover(
      manifest_path);
  auto sources=execution_flow::open_registered_sources(registry);
  assert(manifest && sources && sources->size()==1);
  const strategy_sim::QuoteSourceV1 quote_source{1,20,3,7};
  const contracts::MarketReferenceV1 market{
      {1,1,"USD",2},{2,1,"America/New_York"},
      {1,10,300,1},{7,99,1,1,2,{1,2},{1,0},{100,0}}};
  market_reference::DurableMarketReferenceV1 reference(root/"reference.grf");
  assert(reference.publish(1,market)==
         market_reference::ReferencePublishStatusV1::Published);
  const auto reference_cut=reference.current();
  assert(reference_cut);
  const strategy_sim::StrategyIntentConfigV1 config{
      quote_source,10,300,7,99,contracts::Side::Buy,100,4,99,10,10};
  strategy_sim::DurableQuoteDecisionV1 decisions(root/"decision.gqd",config,
      root/"reference.grf",strategy_sim::DecisionJournalOpenModeV1::CreateNew,
      reference_cut);
  const strategy_sim::NormalizedTopOfBookV1 quote{
      quote_source,1,7,99,100,101,{2,1,20241128},98,99,2,4};
  assert(decisions.evaluate(quote,105).intent);
  const auto candidate=decisions.candidate_receipt(0);
  assert(candidate);
  trading_sim::PreallocatedRiskOmsV1 state(1,1,2,2,4);
  assert(state.preload_limit({1,10,99},10));
  assert(state.preload_order({1,901,1,10,7,99,8,contracts::Side::Buy}));
  assert(state.seal());
  const auto fingerprint=state.preload_fingerprint(7,11);
  assert(fingerprint);
  const auto grc_path=root/"commands.grc1";
  trading_sim::AsyncRiskOmsJournalWorkerV1 worker(grc_path,
      {7,11,*fingerprint},2,2,4);
  assert(worker.start()==trading_sim::Grc1WorkerStartStatusV1::Ready);
  assert(worker.bind_owner());
  trading_sim::CommitGateV1 gate(state,
      trading_sim::make_grc1_worker_port(worker),7,11);
  assert(gate.initialize()==trading_sim::CommitGateInitStatusV1::Ready);
  trading_sim::PreallocatedRiskOmsV1 foreign_state(1,1,2,2,4);
  assert(foreign_state.preload_limit({1,10,99},10));
  assert(foreign_state.preload_order(
      {1,901,1,10,7,99,8,contracts::Side::Buy}));
  assert(foreign_state.seal());
  trading_sim::CommitGateV1 foreign_gate(foreign_state,
      trading_sim::make_grc1_worker_port(worker),7,11);
  assert(foreign_gate.initialize()==
         trading_sim::CommitGateInitStatusV1::Ready);
  const trading_sim::RiskOmsCommandV1 command{
      1,11,candidate->intent,901,1,801};
  assert(gate.submit(command).status==
         trading_sim::CommitGateSubmitStatusV1::TransportAccepted);
  const auto deadline=std::chrono::steady_clock::now()+
      std::chrono::seconds(5);
  trading_sim::CommitGatePollResultV1 result;
  while ((result=gate.poll()).status==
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
  assert(outbox.enqueue_ready(70,*result.cut,*reference_cut,decisions,
      *candidate,*manifest,registry,*sources)==
      ems::Gro2ReadyStatusV1::Appended);
  assert(outbox.unknown(70)==false);
  assert(outbox.enqueue_ready(70,*result.cut,*reference_cut,decisions,
      *candidate,*manifest,registry,*sources)==
      ems::Gro2ReadyStatusV1::Replay);
  ems::GatewayClaimQueueV1 foreign_queue(1);
  assert(foreign_queue.bind_producer());
  assert(outbox.claim_fresh(70,*result.cut,*reference_cut,decisions,
      *candidate,*manifest,registry,*sources,foreign_gate,foreign_queue)==
      ems::Gro2ClaimStatusV1::Unavailable);
  assert(outbox.unknown(70)==false && foreign_queue.pending()==0);
  ems::DurableGrc1RouteOutboxV1 wrong_grc(
      root/"wrong-route.gro2",root/"absent.grc1");
  assert(wrong_grc.enqueue_ready(72,*result.cut,*reference_cut,decisions,
      *candidate,*manifest,registry,*sources)==
      ems::Gro2ReadyStatusV1::Unavailable);
  auto bad_candidate=*candidate;
  bad_candidate.intent.open_quantity_lots++;
  assert(outbox.enqueue_ready(71,*result.cut,*reference_cut,decisions,
      bad_candidate,*manifest,registry,*sources)==
      ems::Gro2ReadyStatusV1::Unavailable);
  ems::GatewayClaimQueueV1 gateway_queue(1);
  std::atomic<bool> may_pop{};
  std::atomic<ems::Gro2ClaimStatusV1> claim_status{
      ems::Gro2ClaimStatusV1::Unavailable};
  std::thread gateway([&] {
    assert(gateway_queue.bind_consumer());
    const auto deadline=std::chrono::steady_clock::now()+
        std::chrono::seconds(5);
    while (!unknown_sync_entered.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now()<deadline)
      std::this_thread::yield();
    assert(unknown_sync_entered.load(std::memory_order_acquire));
    assert(!gateway_queue.try_pop()); // reserved, but Unknown not synced
    allow_unknown_sync.store(true,std::memory_order_release);
    while (!may_pop.load(std::memory_order_acquire))
      std::this_thread::yield();
    const auto plan=gateway_queue.try_pop();
    assert(plan && plan->plan_id==70 && plan->risk_token==
           result.cut->admission().token);
  });
  std::thread outbox_thread([&] {
    assert(gateway_queue.bind_producer());
    claim_status.store(outbox.claim_fresh(70,*result.cut,*reference_cut,
        decisions,*candidate,*manifest,registry,*sources,gate,
        gateway_queue),std::memory_order_release);
  });
  outbox_thread.join();
  assert(claim_status.load(std::memory_order_acquire)==
         ems::Gro2ClaimStatusV1::Claimed && outbox.unknown(70)==true &&
         gateway_queue.pending()==1);
  assert(outbox.claim_fresh(70,*result.cut,*reference_cut,decisions,
      *candidate,*manifest,registry,*sources,gate,gateway_queue)==
      ems::Gro2ClaimStatusV1::AlreadyUnknown);
  may_pop.store(true,std::memory_order_release);
  gateway.join();
  const auto uncertain_outbox_path=root/"uncertain-route.gro2";
  {
    int failed_sync_count{};
    ems::DurableGrc1RouteOutboxV1 uncertain(
        uncertain_outbox_path,grc_path,
        ems::Gro2WalOpenModeV1::CreateIfMissing,[&](int fd) {
          if (++failed_sync_count==2) { errno=EIO; return -1; }
          return ::fsync(fd);
        });
    assert(uncertain.enqueue_ready(75,*result.cut,*reference_cut,decisions,
        *candidate,*manifest,registry,*sources)==
        ems::Gro2ReadyStatusV1::Appended);
    ems::GatewayClaimQueueV1 denied_queue(1);
    assert(denied_queue.bind_producer());
    assert(uncertain.claim_fresh(75,*result.cut,*reference_cut,decisions,
        *candidate,*manifest,registry,*sources,gate,denied_queue)==
        ems::Gro2ClaimStatusV1::IoError);
    assert(denied_queue.pending()==0 && !uncertain.healthy());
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
      decisions,*candidate,*manifest,registry,*sources)==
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
        *reference_cut,decisions,*candidate,*manifest,registry,*sources,
        gate,simulated_queue),std::memory_order_release);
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
  ems::DurableGrc1RouteOutboxV1 stopped_outbox(
      root/"stopped-route.gro2",grc_path);
  assert(stopped_outbox.enqueue_ready(76,*result.cut,*reference_cut,decisions,
      *candidate,*manifest,registry,*sources)==
      ems::Gro2ReadyStatusV1::Appended);
  assert(!outbox.unknown(71));
  bad_candidate=*candidate;
  bad_candidate.frame_crc^=1;
  assert(outbox.enqueue_ready(71,*result.cut,*reference_cut,decisions,
      bad_candidate,*manifest,registry,*sources)==
      ems::Gro2ReadyStatusV1::Unavailable);
  const auto empty_cut=(*sources)[0]->validated_wal_cut();
  assert(empty_cut && empty_cut->first==0);
  {
    std::ofstream changed_wal(ingress_path,std::ios::binary|std::ios::app);
    changed_wal.put('X');
    changed_wal.flush();
    assert(changed_wal);
  }
  assert(outbox.enqueue_ready(71,*result.cut,*reference_cut,decisions,
      *candidate,*manifest,registry,*sources)==
      ems::Gro2ReadyStatusV1::Unavailable);
  std::filesystem::resize_file(ingress_path,empty_cut->first);
  assert((*sources)[0]->validated_wal_cut());
  const execution::TradeReportV1 report{
      runtime::EventEnvelopeV1{1,1,7,90,1,800,700,1},
      101,101,3,10,4001,7,99,contracts::Side::Buy,4,12345};
  assert((*sources)[0]->commit_durable(report).status==
         execution::IngressAppendStatus::DurableCommitted);
  assert(outbox.enqueue_ready(71,*result.cut,*reference_cut,decisions,
      *candidate,*manifest,registry,*sources)==
      ems::Gro2ReadyStatusV1::Unavailable);
  assert(!outbox.unknown(71));
  worker.stop();
  ems::GatewayClaimQueueV1 stopped_queue(1);
  assert(stopped_queue.bind_producer());
  assert(stopped_outbox.claim_fresh(76,*result.cut,*reference_cut,decisions,
      *candidate,*manifest,registry,*sources,gate,stopped_queue)==
      ems::Gro2ClaimStatusV1::Unavailable);
  assert(stopped_outbox.unknown(76)==false && stopped_queue.pending()==0);
  std::filesystem::remove_all(root);
}
