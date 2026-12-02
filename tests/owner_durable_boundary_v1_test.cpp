#include <gtrader/execution_projection/owner_durable_simulation_loop_v1.hpp>
#include <gtrader/ems/async_grc1_outbox_worker_v1.hpp>
#include <gtrader/gateway_sim/async_simulated_gateway_v1.hpp>
#include <gtrader/gateway_sim/simulated_gateway_v1.hpp>
#include <gtrader/execution_projection/ingress_projection_bridge_v1.hpp>
#include <gtrader/execution_projection/owned_ingress_bridge_v1.hpp>
#include <gtrader/execution/async_ingress_worker_v1.hpp>
#include <gtrader/runtime/bounded_spsc_queue_v1.hpp>

#include <atomic>
#include <cassert>
#include <chrono>
#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <fcntl.h>
#include <memory>
#include <optional>
#include <cstring>
#include <thread>
#include <unistd.h>

using namespace gtrader;

namespace {
bool tracing() { return std::getenv("GTRADER_TRACE_OWNER_BOUNDARY")!=nullptr; }

void trace_marker(const char* marker) {
  if (tracing())
    assert(::write(STDERR_FILENO,marker,std::strlen(marker))==
           static_cast<ssize_t>(std::strlen(marker)));
}

void inject_owner_io(const char* owner) {
  const char* selected=std::getenv("GTRADER_TRACE_INJECT_OWNER");
  if (selected && std::strcmp(selected,owner)==0) {
    const int fd=::open("/dev/null",O_RDONLY);
    if (fd>=0) ::close(fd);
  }
}

template<class T,class Poll>
std::optional<T> wait_for(Poll&& poll) {
  const auto deadline=std::chrono::steady_clock::now()+
      std::chrono::seconds(5);
  std::optional<T> value;
  while (!(value=poll()) && std::chrono::steady_clock::now()<deadline)
    std::this_thread::yield();
  return value;
}

bool causal_path_reaches_projection() {
  char directory[]="/tmp/gtrader-owner-durable-XXXXXX";
  assert(::mkdtemp(directory));
  const std::filesystem::path root(directory);
  const auto ingress_path=root/"fills.gtw";
  const auto grc_path=root/"commands.grc1";
  const auto outbox_path=root/"route.gro2";
  const auto registry_path=root/"sources.gts";
  const auto manifest_path=root/"sources.gtm";
  const execution::IngressStreamV1 stream{1,90,7,42};
  execution::IngressFileIdentityV1 ingress_file{};
  {
    execution::ExecutionIngressJournal ingress(ingress_path,stream);
    execution_flow::DurableIngressSourceRegistry registry(registry_path);
    assert(ingress.healthy());
    ingress_file=*ingress.file_identity();
    assert(registry.register_source(ingress));
    assert(execution_flow::DurableSourceManifestV1::publish(
        manifest_path,1,registry,{stream}));
  }
  auto registry=std::make_unique<
      execution_flow::DurableIngressSourceRegistry>(
          registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
  auto manifest=execution_flow::DurableSourceManifestV1::recover(manifest_path);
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
  const auto reference_value=reference.current();
  assert(reference_value);
  auto reference_cut=std::make_shared<
      market_reference::TrustedMarketReferenceCutV1>(*reference_value);
  const strategy_sim::StrategyIntentConfigV1 config{
      quote_source,10,300,7,99,contracts::Side::Buy,100,4,99,10,10};
  auto decisions=std::make_unique<strategy_sim::DurableQuoteDecisionV1>(
      root/"decision.gqd",config,root/"reference.grf",
      strategy_sim::DecisionJournalOpenModeV1::CreateNew,reference_value);
  const strategy_sim::NormalizedTopOfBookV1 quote{
      quote_source,1,7,99,100,101,{2,1,20241128},98,99,2,4};
  assert(decisions->evaluate(quote,105).intent);
  const auto candidate=decisions->candidate_receipt(0);
  assert(candidate);

  auto state=std::make_shared<trading_sim::PreallocatedRiskOmsV1>(
      1,1,2,2,4,1,2,1);
  assert(state->preload_limit({1,10,99},10));
  assert(state->preload_order({1,901,1,10,7,99,8,contracts::Side::Buy}));
  assert(state->seal());
  const auto fingerprint=state->preload_fingerprint(7,11);
  assert(fingerprint);
  std::atomic<bool> pause_grc1{true};
  trading_sim::Grc1WorkerHooksV1 grc_hooks{};
  grc_hooks.pause_before_pop=&pause_grc1;
  grc_hooks.before_io=[](void*,trading_sim::Grc1IoPointV1 point) noexcept {
    if (point==trading_sim::Grc1IoPointV1::DataSync)
      trace_marker("GTRADER_HOT_WORKER:grc1_sync\n");
  };
  auto journal=std::make_shared<trading_sim::AsyncRiskOmsJournalWorkerV1>(
      grc_path,trading_sim::Grc1IdentityV1{7,11,*fingerprint},2,2,4,
      grc_hooks);
  assert(journal->start()==trading_sim::Grc1WorkerStartStatusV1::Ready);
  assert(journal->bind_owner());
  auto gate=std::make_shared<trading_sim::CommitGateV1>(
      state,journal,7,11);
  assert(gate->initialize()==trading_sim::CommitGateInitStatusV1::Ready);

  auto frozen=std::make_shared<ems::FrozenAsyncOutboxJournalsV1>(
      *reference_cut,*candidate,std::move(*manifest),
      std::move(decisions),std::move(registry),std::move(sources));
  auto evidence=std::make_shared<ems::AsyncOutboxEvidenceV1>(frozen,gate);
  assert(frozen->valid() && evidence->valid());
  ems::GatewayClaimQueueV1 claims(1);
  gateway_sim::AsyncSimulatedGatewayV1 gateway(
      claims,1,nullptr,nullptr,nullptr,31);
  assert(gateway.start()==gateway_sim::AsyncGatewayStartStatusV1::Ready);
  assert(gateway.bind_response_owner());
  std::atomic<bool> pause_outbox{true};
  ems::AsyncOutboxWorkerHooksV1 outbox_hooks{};
  outbox_hooks.pause_before_pop=&pause_outbox;
  outbox_hooks.sync=[](int fd) {
    trace_marker("GTRADER_HOT_WORKER:gro2_sync\n");
    return ::fsync(fd);
  };
  auto outbox=std::make_unique<ems::AsyncGrc1OutboxWorkerV1>(
      outbox_path,grc_path,claims,1,2,
      std::vector<std::shared_ptr<const ems::AsyncOutboxEvidenceV1>>{
          evidence},outbox_hooks);
  assert(outbox->start()==ems::AsyncOutboxStartStatusV1::Ready);
  assert(outbox->bind_owner());

  execution_projection::OwnedIngressBridgeV1 bridge(2);
  runtime::BoundedSpscQueueV1<execution::TradeReportV1> report_handoff(1);
  assert(report_handoff.bind_producer()==runtime::QueueStatusV1::Ok);
  execution_projection::AppliedIngressProjectionV1 projection(*state,stream,ingress_file);
  const trading_sim::RiskOmsCommandV1 command{1,11,candidate->intent,901,1,801};
  const runtime::EventEnvelopeV1 command_event{101,1,7,5,1,70,0,1};
  const execution_projection::SimulationCommandDescriptorV1 descriptor{
      command_event,command,70,0,31,stream,1,701,601,2,100};
  runtime::InMemoryPartitionExecutorV1 executor(1,7,5,1,2);
  assert(executor.bind_producer());
  execution_projection::OwnerDurableSimulationLoopV1 simulation(
      executor,*gate,*outbox,gateway,bridge,projection,report_handoff,
      std::span(&descriptor,1));
  assert(simulation.bind_owner());
  trace_marker("GTRADER_HOT_BEGIN:business_route\n");
  inject_owner_io("business");
  assert(simulation.try_submit(command_event)==runtime::PartitionSubmitStatusV1::Accepted);
  assert(simulation.tick().command==runtime::PartitionDrainStatusV1::Drained);
  assert(!simulation.last_verified_cut() && claims.pending()==0);
  pause_grc1.store(false,std::memory_order_release);
  const auto admitted=wait_for<trading_sim::VerifiedRiskOmsCutV1>([&]
      () -> std::optional<trading_sim::VerifiedRiskOmsCutV1> {
    (void)simulation.tick();
    return simulation.last_verified_cut();
  });
  assert(admitted && state->reserved_lots({1,10,99})==4 &&
         claims.pending()==0);
  pause_outbox.store(false,std::memory_order_release);
  const auto routed=wait_for<ems::AsyncOutboxCompletionV1>([&]
      () -> std::optional<ems::AsyncOutboxCompletionV1> {
    (void)simulation.tick();
    return simulation.last_outbox_completion();
  });
  assert(routed && routed->plan_id==70 &&
         routed->ready==ems::Gro2ReadyStatusV1::Appended &&
         routed->claim==ems::Gro2ClaimStatusV1::Claimed);
  const auto fill=wait_for<execution::TradeReportV1>([&]
      () -> std::optional<execution::TradeReportV1> {
    (void)simulation.tick();
    return simulation.last_fill();
  });
  assert(fill && fill->envelope.correlation_id==70 &&
         fill->order_id==901 && fill->venue_session_id==31);
  trace_marker("GTRADER_HOT_END:business_route\n");
  assert(simulation.retire_route_ports());
  outbox->stop();
  assert(outbox->submit_fresh(72,*admitted,0,31)==
         ems::AsyncOutboxSubmitStatusV1::NotReady);
  gateway.stop();
  outbox.reset();
  {
  ems::GatewayClaimQueueV1 failed_claims(1);
  gateway_sim::AsyncSimulatedGatewayV1 failed_gateway(failed_claims,1);
  assert(failed_gateway.start()==gateway_sim::AsyncGatewayStartStatusV1::Ready);
  assert(failed_gateway.bind_response_owner());
  int sync_count=0;
  ems::AsyncOutboxWorkerHooksV1 failed_hooks{};
  failed_hooks.sync=[&](int fd) {
    if (++sync_count==2) { errno=EIO; return -1; }
    return ::fsync(fd);
  };
  ems::AsyncGrc1OutboxWorkerV1 failed_outbox(
      root/"failed.gro2",grc_path,failed_claims,1,1,{evidence},failed_hooks);
  assert(failed_outbox.start()==ems::AsyncOutboxStartStatusV1::Ready);
  assert(failed_outbox.bind_owner());
  assert(failed_outbox.submit_fresh(73,*admitted,0,31)==
         ems::AsyncOutboxSubmitStatusV1::Accepted);
  const auto failed=wait_for<ems::AsyncOutboxCompletionV1>(
      [&] { return failed_outbox.try_poll(); });
  assert(failed && failed->ready==ems::Gro2ReadyStatusV1::Appended &&
         failed->claim==ems::Gro2ClaimStatusV1::IoError &&
         failed_outbox.faulted() && failed_claims.pending()==0 &&
         !failed_gateway.try_poll());
  failed_outbox.stop();
  failed_gateway.stop();
  }
  {
    ems::Gro2WalV1 recovered_failed(root/"failed.gro2",
        ems::Gro2WalOpenModeV1::RecoverExisting);
    assert(recovered_failed.healthy() && recovered_failed.ready(73) &&
           recovered_failed.unknown(73).has_value());
  }
  {
    ems::GatewayClaimQueueV1 restart_claims(1);
    ems::AsyncGrc1OutboxWorkerV1 restarted_failed_outbox(
        root/"failed.gro2",grc_path,restart_claims,1,1,{evidence});
    assert(restarted_failed_outbox.start()==
           ems::AsyncOutboxStartStatusV1::Ready);
    assert(restarted_failed_outbox.bind_owner());
    assert(restart_claims.pending()==0 && !restarted_failed_outbox.try_poll());
    restarted_failed_outbox.stop();
  }
  evidence.reset();
  frozen.reset();

  assert(bridge.healthy());
  std::atomic<bool> allow_report_take{false};
  std::atomic<bool> replay_seen{false};
  std::thread ingress_owner([&] {
    assert(report_handoff.bind_consumer()==runtime::QueueStatusV1::Ok);
    const auto deadline=std::chrono::steady_clock::now()+
        std::chrono::seconds(5);
    while (!allow_report_take.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now()<deadline)
      std::this_thread::yield();
    assert(allow_report_take.load(std::memory_order_acquire));
    auto received=report_handoff.try_take();
    assert(received.status==runtime::QueueStatusV1::Ok && received.value);
    const auto& report=*received.value;
    assert(bridge.bind_producer()==
           execution_projection::BridgeBindStatusV1::Bound);
    execution_flow::DurableIngressSourceRegistry ingress_registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto ingress_manifest=
        execution_flow::DurableSourceManifestV1::recover(manifest_path);
    assert(ingress_manifest && ingress_registry.healthy());
    ems::DurableGrc1RouteOutboxV1 recovered_outbox(
        outbox_path,grc_path,ems::Gro2WalOpenModeV1::RecoverExisting);
    assert(recovered_outbox.healthy());
    execution_projection::BackgroundIngressResolverV1 resolver(
        recovered_outbox,*ingress_manifest,ingress_registry);
    execution::AsyncIngressWorkerHooksV1 ingress_hooks{};
    ingress_hooks.before_sync=[](int fd) {
      trace_marker("GTRADER_HOT_WORKER:ingress_sync\n");
      return ::fsync(fd);
    };
    execution::AsyncIngressWorkerV1 ingress(
        ingress_path,stream,ingress_file,2,2,2,ingress_hooks);
    assert(ingress.start()==execution::AsyncIngressStartStatusV1::Ready);
    assert(ingress.bind_owner());
    trace_marker("GTRADER_HOT_BEGIN:ingress_owner\n");
    inject_owner_io("ingress");
    assert(ingress.try_submit_trade(report)==
           execution::AsyncIngressSubmitStatusV1::TransportAccepted);
    const auto ingress_completion=wait_for<
        execution::AsyncIngressCompletionV1>([&] { return ingress.try_poll(); });
    assert(ingress_completion && ingress_completion->status==
           execution::AsyncIngressCompletionStatusV1::BusinessApplied);
    trace_marker("GTRADER_HOT_END:ingress_owner\n");
    const auto resolved=resolver.resolve(*ingress_completion);
    assert(resolved.status==execution_projection::ResolveStatusV1::Resolved);
    assert(bridge.try_publish(resolved)==
           execution_projection::BridgePublishStatusV1::Accepted);
    ingress.stop();
    {
    execution::AsyncIngressWorkerV1 restarted(
        ingress_path,stream,ingress_file,2,2,2);
    assert(restarted.start()==execution::AsyncIngressStartStatusV1::Ready);
    const auto recovered=restarted.recovered();
    assert(recovered.size()==1 && recovered[0].economic &&
           recovered[0].report.execution_id==fill->execution_id);
    assert(restarted.bind_owner());
    assert(restarted.try_submit_trade(report)==
           execution::AsyncIngressSubmitStatusV1::TransportAccepted);
    const auto replay=wait_for<execution::AsyncIngressCompletionV1>(
        [&] { return restarted.try_poll(); });
    assert(replay && replay->status==
           execution::AsyncIngressCompletionStatusV1::Replay && !replay->cut);
    auto wrong_session=report;
    wrong_session.venue_session_id=32;
    assert(restarted.try_submit_trade(wrong_session)==
           execution::AsyncIngressSubmitStatusV1::TransportAccepted);
    const auto wrong_completion=wait_for<execution::AsyncIngressCompletionV1>(
        [&] { return restarted.try_poll(); });
    assert(wrong_completion && wrong_completion->status==
           execution::AsyncIngressCompletionStatusV1::Rejected &&
           !wrong_completion->cut);
    assert(resolver.resolve(*wrong_completion).status==
           execution_projection::ResolveStatusV1::Rejected);
    assert(bridge.pending()==1);
    replay_seen.store(true,std::memory_order_release);
    restarted.stop();
    }
    execution::AsyncIngressWorkerV1 final_recovery(
        ingress_path,stream,ingress_file,2,2,2);
    assert(final_recovery.start()==execution::AsyncIngressStartStatusV1::Ready);
    const auto final_events=final_recovery.recovered();
    assert(final_events.size()==1 && final_events[0].economic &&
           final_events[0].report.execution_id==report.execution_id);
    assert(final_recovery.bind_owner());
    auto reordered=report;
    reordered.envelope.event_id=703;
    reordered.envelope.producer_sequence=3;
    reordered.execution_id=603;
    assert(final_recovery.try_submit_trade(reordered)==
           execution::AsyncIngressSubmitStatusV1::TransportAccepted);
    const auto gap=wait_for<execution::AsyncIngressCompletionV1>(
        [&] { return final_recovery.try_poll(); });
    assert(gap && gap->result.status==
           execution::IngressAppendStatus::SequenceGap && !gap->cut);
    final_recovery.stop();
  });
  assert(report_handoff.pending()==1);
  allow_report_take.store(true,std::memory_order_release);
  ingress_owner.join();
  trace_marker("GTRADER_HOT_BEGIN:business_projection\n");
  const auto applied=wait_for<execution_projection::ApplyIngressResultV1>([&]
      () -> std::optional<execution_projection::ApplyIngressResultV1> {
    (void)simulation.tick();
    return simulation.last_projection_result();
  });
  trace_marker("GTRADER_HOT_END:business_projection\n");
  const bool success=applied && applied->status==
          execution_projection::ApplyIngressStatusV1::Applied &&
      state->reserved_lots({1,10,99})==2 &&
      state->order_view(1,901)->executed==2 &&
      state->position_lots(1,10,99)==2 && replay_seen.load();
  (void)simulation.tick();
  assert(bridge.pending()==0 && state->position_lots(1,10,99)==2);
  journal->stop();
  std::filesystem::remove_all(root);
  return success;
}
}

int main() {
  assert(causal_path_reaches_projection());
}
