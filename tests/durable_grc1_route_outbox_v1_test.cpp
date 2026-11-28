#include <gtrader/ems/durable_grc1_route_outbox_v1.hpp>

#include <cassert>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <thread>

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
  ems::DurableGrc1RouteOutboxV1 outbox(root/"route.gro2",grc_path);
  assert(outbox.healthy());
  assert(outbox.enqueue_ready(70,*result.cut,*reference_cut,decisions,
      *candidate,*manifest,registry,*sources)==
      ems::Gro2ReadyStatusV1::Appended);
  assert(outbox.unknown(70)==false);
  assert(outbox.enqueue_ready(70,*result.cut,*reference_cut,decisions,
      *candidate,*manifest,registry,*sources)==
      ems::Gro2ReadyStatusV1::Replay);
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
  std::filesystem::remove_all(root);
}
