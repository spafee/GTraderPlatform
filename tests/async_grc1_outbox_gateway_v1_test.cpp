#include <gtrader/ems/async_grc1_outbox_worker_v1.hpp>
#include <gtrader/gateway_sim/async_simulated_gateway_v1.hpp>

#include <atomic>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <thread>
#include <type_traits>
#include <unistd.h>

using namespace gtrader;
static_assert(!std::is_move_constructible_v<
    ems::FrozenAsyncOutboxJournalsV1>);
static_assert(!std::is_move_assignable_v<ems::AsyncOutboxEvidenceV1>);

namespace {
template<class T,class Poll>
std::optional<T> wait_for(Poll&& poll) {
  const auto deadline=std::chrono::steady_clock::now()+
      std::chrono::seconds(5);
  std::optional<T> value;
  while (!(value=poll()) && std::chrono::steady_clock::now()<deadline)
    std::this_thread::yield();
  return value;
}
}

int main() {
  char directory[]="/tmp/gtrader-async-outbox-XXXXXX";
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
  auto registry=std::make_unique<
      execution_flow::DurableIngressSourceRegistry>(
      registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
  auto manifest=execution_flow::DurableSourceManifestV1::recover(
      manifest_path);
  auto opened=execution_flow::open_registered_sources(*registry);
  assert(manifest && opened && opened->size()==1);
  auto sources=std::make_unique<execution_flow::OpenedIngressSourcesV1>(
      std::move(*opened));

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
  auto decisions=std::make_unique<strategy_sim::DurableQuoteDecisionV1>(
      root/"decision.gqd",config,root/"reference.grf",
      strategy_sim::DecisionJournalOpenModeV1::CreateNew,reference_cut);
  const strategy_sim::NormalizedTopOfBookV1 quote{
      quote_source,1,7,99,100,101,{2,1,20241128},98,99,2,4};
  assert(decisions->evaluate(quote,105).intent);
  const auto candidate=decisions->candidate_receipt(0);
  assert(candidate);
  auto second_quote=quote;
  second_quote.sequence=2;
  second_quote.exchange_time_ns=100;
  second_quote.receive_time_ns=101;
  assert(decisions->evaluate(second_quote,106).intent);
  const auto second_candidate=decisions->candidate_receipt(1);
  assert(second_candidate &&
         second_candidate->intent.intent_id!=candidate->intent.intent_id);

  auto state=std::make_shared<trading_sim::PreallocatedRiskOmsV1>(
      1,2,2,2,4,1,2,1);
  assert(state->preload_limit({1,10,99},10));
  assert(state->preload_order({1,901,1,10,7,99,8,contracts::Side::Buy}));
  assert(state->preload_order({1,902,1,10,7,99,8,contracts::Side::Buy}));
  assert(state->seal());
  const auto fingerprint=state->preload_fingerprint(7,11);
  assert(fingerprint);
  const auto grc_path=root/"commands.grc1";
  auto journal=std::make_shared<
      trading_sim::AsyncRiskOmsJournalWorkerV1>(grc_path,
      trading_sim::Grc1IdentityV1{7,11,*fingerprint},2,2,4);
  assert(journal->start()==trading_sim::Grc1WorkerStartStatusV1::Ready);
  assert(journal->bind_owner());
  auto gate=std::make_shared<trading_sim::CommitGateV1>(
      state,journal,7,11);
  assert(gate->initialize()==trading_sim::CommitGateInitStatusV1::Ready);
  const trading_sim::RiskOmsCommandV1 command{
      1,11,candidate->intent,901,1,801};
  assert(gate->submit(command).status==
         trading_sim::CommitGateSubmitStatusV1::TransportAccepted);
  const auto deadline=std::chrono::steady_clock::now()+
      std::chrono::seconds(5);
  trading_sim::CommitGatePollResultV1 applied;
  while ((applied=gate->poll()).status==
             trading_sim::CommitGatePollStatusV1::Pending &&
         std::chrono::steady_clock::now()<deadline)
    std::this_thread::yield();
  assert(applied.status==trading_sim::CommitGatePollStatusV1::BusinessApplied &&
         applied.cut);

  auto frozen=std::make_shared<ems::FrozenAsyncOutboxJournalsV1>(
      *reference_cut,*candidate,std::move(*manifest),
      std::move(decisions),std::move(registry),std::move(sources));
  assert(frozen->valid() && !decisions && !registry && !sources);
  auto evidence=std::make_shared<ems::AsyncOutboxEvidenceV1>(frozen,gate);
  auto second_evidence=std::make_shared<ems::AsyncOutboxEvidenceV1>(
      frozen,gate,*second_candidate);
  ems::GatewayClaimQueueV1 start_stop_claims(1);
  std::atomic<bool> pause_before_bind{true},entered_before_bind{};
  gateway_sim::AsyncSimulatedGatewayV1 start_stop_gateway(
      start_stop_claims,1,nullptr,&pause_before_bind,&entered_before_bind);
  std::atomic<gateway_sim::AsyncGatewayStartStatusV1> start_stop_status{
      gateway_sim::AsyncGatewayStartStatusV1::Ready};
  std::thread start_stop_thread([&] {
    start_stop_status.store(start_stop_gateway.start(),
        std::memory_order_release);
  });
  const auto bind_deadline=std::chrono::steady_clock::now()+
      std::chrono::seconds(5);
  while (!entered_before_bind.load(std::memory_order_acquire) &&
         std::chrono::steady_clock::now()<bind_deadline)
    std::this_thread::yield();
  assert(entered_before_bind.load(std::memory_order_acquire));
  start_stop_gateway.stop();
  start_stop_thread.join();
  assert(start_stop_claims.admission_closed() &&
         start_stop_status.load(std::memory_order_acquire)==
             gateway_sim::AsyncGatewayStartStatusV1::InvalidConfig);
  ems::GatewayClaimQueueV1 claims(1);
  gateway_sim::AsyncSimulatedGatewayV1 gateway(
      claims,1,nullptr,nullptr,nullptr,31);
  assert(gateway.start()==gateway_sim::AsyncGatewayStartStatusV1::Ready);
  assert(gateway.bind_response_owner());
  std::atomic<bool> pause_before_pop{true};
  ems::AsyncOutboxWorkerHooksV1 hooks;
  hooks.pause_before_pop=&pause_before_pop;
  ems::AsyncGrc1OutboxWorkerV1 outbox(root/"route.gro2",grc_path,
      claims,1,1,{evidence},hooks);
  assert(outbox.start()==ems::AsyncOutboxStartStatusV1::Ready);
  assert(outbox.bind_owner());
  assert(outbox.submit_fresh(70,*applied.cut,0,31)==
         ems::AsyncOutboxSubmitStatusV1::Accepted);
  assert(outbox.submit_fresh(71,*applied.cut)==
         ems::AsyncOutboxSubmitStatusV1::Backpressure);
  assert(!gateway.try_poll());
  pause_before_pop.store(false,std::memory_order_release);
  const auto completion=wait_for<ems::AsyncOutboxCompletionV1>(
      [&] { return outbox.try_poll(); });
  assert(completion && completion->plan_id==70 &&
         completion->ready==ems::Gro2ReadyStatusV1::Appended &&
         completion->claim==ems::Gro2ClaimStatusV1::Claimed);
  const auto response=wait_for<gateway_sim::AsyncGatewayResponseV1>(
      [&] { return gateway.try_poll(); });
  assert(response && response->plan.plan_id==70 &&
         response->plan.expected_venue_session_id==31 &&
         response->status==gateway_sim::AsyncGatewayResponseStatusV1::
             HandoffObserved);
  assert(outbox.submit_fresh(70,*applied.cut,0,31)==
         ems::AsyncOutboxSubmitStatusV1::Accepted);
  const auto repeat=wait_for<ems::AsyncOutboxCompletionV1>(
      [&] { return outbox.try_poll(); });
  assert(repeat && repeat->ready==ems::Gro2ReadyStatusV1::AlreadyUnknown);
  assert(!gateway.try_poll());
  outbox.stop();
  gateway.stop();
  {
    ems::Gro2WalV1 restored(root/"route.gro2",
        ems::Gro2WalOpenModeV1::RecoverExisting);
    const auto ready=restored.ready(70);
    assert(restored.healthy() && restored.unknown(70)==true &&
           ready && ready->version==2 && ready->fields[46]==31);
  }

  const trading_sim::RiskOmsCommandV1 second_command{
      2,12,second_candidate->intent,902,1,802};
  assert(gate->submit(second_command).status==
         trading_sim::CommitGateSubmitStatusV1::TransportAccepted);
  trading_sim::CommitGatePollResultV1 second_applied;
  while ((second_applied=gate->poll()).status==
             trading_sim::CommitGatePollStatusV1::Pending &&
         std::chrono::steady_clock::now()<deadline)
    std::this_thread::yield();
  assert(second_applied.status==
             trading_sim::CommitGatePollStatusV1::BusinessApplied &&
         second_applied.cut);
  ems::GatewayClaimQueueV1 saturated_claims(1);
  std::atomic<bool> pause_saturated_gateway{true};
  gateway_sim::AsyncSimulatedGatewayV1 saturated_gateway(
      saturated_claims,1,&pause_saturated_gateway);
  assert(saturated_gateway.start()==
         gateway_sim::AsyncGatewayStartStatusV1::Ready);
  assert(saturated_gateway.bind_response_owner());
  ems::AsyncGrc1OutboxWorkerV1 saturated_outbox(
      root/"saturated.gro2",grc_path,saturated_claims,2,2,
      {evidence,second_evidence});
  assert(saturated_outbox.start()==ems::AsyncOutboxStartStatusV1::Ready);
  assert(saturated_outbox.bind_owner());
  assert(saturated_outbox.submit_fresh(76,*applied.cut)==
         ems::AsyncOutboxSubmitStatusV1::Accepted);
  const auto first_saturated=wait_for<ems::AsyncOutboxCompletionV1>(
      [&] { return saturated_outbox.try_poll(); });
  assert(first_saturated &&
         first_saturated->claim==ems::Gro2ClaimStatusV1::Claimed &&
         saturated_claims.pending()==1);
  assert(saturated_outbox.submit_fresh(77,*second_applied.cut,1)==
         ems::AsyncOutboxSubmitStatusV1::Accepted);
  const auto second_saturated=wait_for<ems::AsyncOutboxCompletionV1>(
      [&] { return saturated_outbox.try_poll(); });
  assert(second_saturated &&
         second_saturated->ready==ems::Gro2ReadyStatusV1::Appended &&
         second_saturated->claim==ems::Gro2ClaimStatusV1::Backpressure);
  saturated_outbox.stop();
  {
    ems::Gro2WalV1 saturated_wal(root/"saturated.gro2",
        ems::Gro2WalOpenModeV1::RecoverExisting);
    assert(saturated_wal.healthy() && saturated_wal.unknown(76)==true &&
           saturated_wal.unknown(77)==false);
  }
  pause_saturated_gateway.store(false,std::memory_order_release);
  const auto saturated_response=wait_for<gateway_sim::AsyncGatewayResponseV1>(
      [&] { return saturated_gateway.try_poll(); });
  assert(saturated_response && saturated_response->plan.plan_id==76);
  saturated_gateway.stop();

  ems::GatewayClaimQueueV1 ready_queue(1);
  ems::AsyncGrc1OutboxWorkerV1 ready_worker(root/"ready.gro2",grc_path,
      ready_queue,1,1,{evidence});
  assert(ready_worker.start()==ems::AsyncOutboxStartStatusV1::Ready);
  assert(ready_worker.bind_owner());
  assert(ready_worker.submit_fresh(72,*applied.cut)==
         ems::AsyncOutboxSubmitStatusV1::Accepted);
  const auto ready_only=wait_for<ems::AsyncOutboxCompletionV1>(
      [&] { return ready_worker.try_poll(); });
  assert(ready_only && ready_only->ready==ems::Gro2ReadyStatusV1::Appended &&
         ready_only->claim==ems::Gro2ClaimStatusV1::Unavailable);
  ready_worker.stop();
  ems::GatewayClaimQueueV1 failed_claims(1);
  gateway_sim::AsyncSimulatedGatewayV1 failed_gateway(failed_claims,1);
  assert(failed_gateway.start()==
         gateway_sim::AsyncGatewayStartStatusV1::Ready);
  assert(failed_gateway.bind_response_owner());
  int failed_sync_count{};
  ems::AsyncOutboxWorkerHooksV1 failure_hooks;
  failure_hooks.sync=[&](int fd) {
    if (++failed_sync_count==2) { errno=EIO; return -1; }
    return ::fsync(fd);
  };
  ems::AsyncGrc1OutboxWorkerV1 failed_outbox(root/"failed.gro2",grc_path,
      failed_claims,1,1,{evidence},failure_hooks);
  assert(failed_outbox.start()==ems::AsyncOutboxStartStatusV1::Ready);
  assert(failed_outbox.bind_owner());
  assert(failed_outbox.submit_fresh(73,*applied.cut)==
         ems::AsyncOutboxSubmitStatusV1::Accepted);
  const auto failed=wait_for<ems::AsyncOutboxCompletionV1>(
      [&] { return failed_outbox.try_poll(); });
  assert(failed && failed->ready==ems::Gro2ReadyStatusV1::Appended &&
         failed->claim==ems::Gro2ClaimStatusV1::IoError &&
         failed_outbox.faulted() && !failed_gateway.try_poll());
  failed_outbox.stop();
  failed_gateway.stop();

  std::atomic<int> stop_sync_count{};
  std::atomic<bool> stop_sync_entered{},allow_stop_sync{};
  ems::AsyncOutboxWorkerHooksV1 stop_hooks;
  stop_hooks.sync=[&](int fd) {
    if (stop_sync_count.fetch_add(1,std::memory_order_acq_rel)==1) {
      stop_sync_entered.store(true,std::memory_order_release);
      while (!allow_stop_sync.load(std::memory_order_acquire))
        std::this_thread::yield();
    }
    return ::fsync(fd);
  };
  ems::GatewayClaimQueueV1 stop_claims(1);
  gateway_sim::AsyncSimulatedGatewayV1 stop_gateway(stop_claims,1);
  assert(stop_gateway.start()==
         gateway_sim::AsyncGatewayStartStatusV1::Ready);
  assert(stop_gateway.bind_response_owner());
  ems::AsyncGrc1OutboxWorkerV1 stop_outbox(root/"stop.gro2",grc_path,
      stop_claims,1,1,{evidence},stop_hooks);
  assert(stop_outbox.start()==ems::AsyncOutboxStartStatusV1::Ready);
  assert(stop_outbox.bind_owner());
  assert(stop_outbox.submit_fresh(75,*applied.cut)==
         ems::AsyncOutboxSubmitStatusV1::Accepted);
  const auto stop_deadline=std::chrono::steady_clock::now()+
      std::chrono::seconds(5);
  while (!stop_sync_entered.load(std::memory_order_acquire) &&
         std::chrono::steady_clock::now()<stop_deadline)
    std::this_thread::yield();
  assert(stop_sync_entered.load(std::memory_order_acquire));
  std::thread gateway_stop([&] { stop_gateway.stop(); });
  while (!stop_claims.admission_closed() &&
         std::chrono::steady_clock::now()<stop_deadline)
    std::this_thread::yield();
  assert(stop_claims.admission_closed() && !stop_gateway.try_poll());
  allow_stop_sync.store(true,std::memory_order_release);
  const auto stop_completion=wait_for<ems::AsyncOutboxCompletionV1>(
      [&] { return stop_outbox.try_poll(); });
  assert(stop_completion &&
         stop_completion->claim==ems::Gro2ClaimStatusV1::Claimed);
  gateway_stop.join();
  const auto stopped_response=stop_gateway.try_poll();
  assert(stopped_response && stopped_response->plan.plan_id==75);
  stop_outbox.stop();

  std::atomic<bool> pause_race_pop{true},pause_race_publish{true},
      race_publish_entered{};
  ems::AsyncOutboxWorkerHooksV1 race_hooks;
  race_hooks.pause_before_pop=&pause_race_pop;
  race_hooks.pause_before_publish=&pause_race_publish;
  race_hooks.entered_before_publish=&race_publish_entered;
  ems::GatewayClaimQueueV1 race_claims(1);
  ems::AsyncGrc1OutboxWorkerV1 race_outbox(root/"race.gro2",grc_path,
      race_claims,1,1,{evidence},race_hooks);
  assert(race_outbox.start()==ems::AsyncOutboxStartStatusV1::Ready);
  std::atomic<ems::AsyncOutboxSubmitStatusV1> race_submit{
      ems::AsyncOutboxSubmitStatusV1::NotReady};
  std::thread race_owner([&] {
    assert(race_outbox.bind_owner());
    race_submit.store(race_outbox.submit_fresh(74,*applied.cut),
        std::memory_order_release);
  });
  const auto race_deadline=std::chrono::steady_clock::now()+
      std::chrono::seconds(5);
  while (!race_publish_entered.load(std::memory_order_acquire) &&
         std::chrono::steady_clock::now()<race_deadline)
    std::this_thread::yield();
  assert(race_publish_entered.load(std::memory_order_acquire));
  std::thread race_stop([&] { race_outbox.stop(); });
  while (!race_outbox.stopping() &&
         std::chrono::steady_clock::now()<race_deadline)
    std::this_thread::yield();
  assert(race_outbox.stopping());
  pause_race_publish.store(false,std::memory_order_release);
  race_owner.join();
  race_stop.join();
  const auto unresolved=race_outbox.unresolved_plan_ids();
  assert(race_submit.load(std::memory_order_acquire)==
         ems::AsyncOutboxSubmitStatusV1::Accepted &&
         unresolved.size()==1 && unresolved[0]==74);
  assert(gate->quiescent());
  std::atomic<bool> pause_gateway_publish{true},gateway_publish_entered{};
  ems::AsyncOutboxWorkerHooksV1 lease_hooks;
  lease_hooks.pause_before_gateway_publish=&pause_gateway_publish;
  lease_hooks.entered_before_gateway_publish=&gateway_publish_entered;
  ems::GatewayClaimQueueV1 lease_claims(1);
  gateway_sim::AsyncSimulatedGatewayV1 lease_gateway(lease_claims,1);
  assert(lease_gateway.start()==gateway_sim::AsyncGatewayStartStatusV1::Ready);
  assert(lease_gateway.bind_response_owner());
  ems::AsyncGrc1OutboxWorkerV1 lease_outbox(
      root/"lease.gro2",grc_path,lease_claims,1,1,{evidence},lease_hooks);
  assert(lease_outbox.start()==ems::AsyncOutboxStartStatusV1::Ready);
  assert(lease_outbox.bind_owner());
  assert(lease_outbox.submit_fresh(90,*applied.cut)==
         ems::AsyncOutboxSubmitStatusV1::Accepted);
  const auto lease_deadline=std::chrono::steady_clock::now()+
      std::chrono::seconds(5);
  while (!gateway_publish_entered.load(std::memory_order_acquire) &&
         std::chrono::steady_clock::now()<lease_deadline)
    std::this_thread::yield();
  assert(gateway_publish_entered.load(std::memory_order_acquire));
  trading_sim::BoundTradeV1 lease_trade{};
  lease_trade.report.envelope={41,1,7,70,1,90,0,1};
  lease_trade.report.execution_id=101;
  lease_trade.report.order_id=901;
  lease_trade.report.order_revision=1;
  lease_trade.report.account_id=10;
  lease_trade.report.venue_session_id=31;
  lease_trade.report.venue_id=7;
  lease_trade.report.instrument_id=99;
  lease_trade.report.side=contracts::Side::Buy;
  lease_trade.report.quantity_lots=2;
  lease_trade.report.price_ticks=100;
  lease_trade.route_plan_id=90;
  lease_trade.expected_venue_session_id=31;
  lease_trade.risk_token=applied.cut->admission().token;
  lease_trade.reservation_id=801;
  const auto lease_prepared=state->prepare_trade(lease_trade);
  assert(lease_prepared.status()==trading_sim::TradeApplyStatusV1::Ready);
  assert(state->apply_trade(lease_prepared)==
         trading_sim::TradeApplyStatusV1::ClaimInFlight);
  assert(state->reserved_lots({1,10,99})==8);
  pause_gateway_publish.store(false,std::memory_order_release);
  const auto lease_completion=wait_for<ems::AsyncOutboxCompletionV1>(
      [&] { return lease_outbox.try_poll(); });
  assert(lease_completion &&
         lease_completion->claim==ems::Gro2ClaimStatusV1::Claimed);
  const auto lease_response=wait_for<gateway_sim::AsyncGatewayResponseV1>(
      [&] { return lease_gateway.try_poll(); });
  assert(lease_response && lease_response->plan.plan_id==90);
  assert(state->apply_trade(lease_prepared)==
         trading_sim::TradeApplyStatusV1::Applied);
  assert(!gate->operational_for(*applied.cut));
  assert(lease_outbox.submit_fresh(91,*applied.cut)==
         ems::AsyncOutboxSubmitStatusV1::Accepted);
  const auto frozen_completion=wait_for<ems::AsyncOutboxCompletionV1>(
      [&] { return lease_outbox.try_poll(); });
  assert(frozen_completion &&
         frozen_completion->claim==ems::Gro2ClaimStatusV1::Unavailable &&
         !lease_gateway.try_poll());
  lease_outbox.stop();
  lease_gateway.stop();
  journal->stop();

  auto replay_journal=std::make_shared<
      trading_sim::AsyncRiskOmsJournalWorkerV1>(grc_path,
      trading_sim::Grc1IdentityV1{7,11,*fingerprint},2,2,4);
  assert(replay_journal->start()==
         trading_sim::Grc1WorkerStartStatusV1::Ready);
  assert(replay_journal->bind_owner());
  auto replay_state=std::make_shared<trading_sim::PreallocatedRiskOmsV1>(
      1,2,2,2,4,1,2,1);
  assert(replay_state->preload_limit({1,10,99},10));
  assert(replay_state->preload_order(
      {1,901,1,10,7,99,8,contracts::Side::Buy}));
  assert(replay_state->preload_order(
      {1,902,1,10,7,99,8,contracts::Side::Buy}));
  assert(replay_state->seal());
  auto replay_gate=std::make_shared<trading_sim::CommitGateV1>(
      replay_state,replay_journal,7,11);
  assert(replay_gate->initialize()==
         trading_sim::CommitGateInitStatusV1::Ready);
  const auto receipt=replay_gate->replayed_receipt(1);
  assert(receipt);
  auto replay_evidence=std::make_shared<ems::AsyncOutboxEvidenceV1>(
      frozen,replay_gate);
  ems::GatewayClaimQueueV1 replay_claims(1);
  gateway_sim::AsyncSimulatedGatewayV1 replay_gateway(replay_claims,1);
  assert(replay_gateway.start()==
         gateway_sim::AsyncGatewayStartStatusV1::Ready);
  assert(replay_gateway.bind_response_owner());
  ems::AsyncGrc1OutboxWorkerV1 replay_outbox(root/"ready.gro2",grc_path,
      replay_claims,1,1,{replay_evidence});
  assert(replay_outbox.start()==ems::AsyncOutboxStartStatusV1::Ready);
  assert(replay_outbox.bind_owner());
  assert(replay_outbox.submit_recovered(72,*receipt)==
         ems::AsyncOutboxSubmitStatusV1::Accepted);
  const auto recovered=wait_for<ems::AsyncOutboxCompletionV1>(
      [&] { return replay_outbox.try_poll(); });
  assert(recovered && recovered->plan_id==72 &&
         recovered->claim==ems::Gro2ClaimStatusV1::Claimed);
  const auto replay_response=wait_for<gateway_sim::AsyncGatewayResponseV1>(
      [&] { return replay_gateway.try_poll(); });
  assert(replay_response && replay_response->plan.plan_id==72);
  replay_outbox.stop();
  replay_gateway.stop();
  replay_journal->stop();
  std::filesystem::remove_all(root);
}
