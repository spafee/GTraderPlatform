#include <gtrader/execution_projection/owner_durable_simulation_loop_v1.hpp>
#include <gtrader/ems/async_grc1_outbox_worker_v1.hpp>
#include <gtrader/gateway_sim/async_simulated_gateway_v1.hpp>
#include <gtrader/gateway_sim/simulated_gateway_v1.hpp>
#include <gtrader/execution_projection/ingress_projection_bridge_v1.hpp>
#include <gtrader/execution_projection/owned_ingress_bridge_v1.hpp>
#include <gtrader/execution/async_ingress_worker_v1.hpp>
#include <gtrader/execution_flow/active_source_prefix_cut_v1.hpp>
#include <gtrader/execution_flow/confirmed_pair.hpp>
#include <gtrader/runtime/bounded_spsc_queue_v1.hpp>
#include <gtrader/runtime/retirement_publication_fence.hpp>

#include <atomic>
#include <cassert>
#include <chrono>
#include <array>
#include <cerrno>
#include <cstdio>
#include <ctime>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <fcntl.h>
#include <memory>
#include <optional>
#include <cstring>
#include <thread>
#include <unistd.h>

using namespace gtrader;

extern thread_local bool count_owner_allocation;
extern thread_local std::size_t owner_allocations;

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

bool causal_path_reaches_projection(bool gateway_stop_case=false,
                                    bool grc1_stop_case=false,
                                    bool outbox_stop_case=false,
                                    bool grc1_sync_case=false,
                                    bool grc1_write_case=false,
                                    bool grc1_ack_lost_case=false,
                                    bool ready_recover_case=false,
                                    bool quiesce_inflight_case=false,
                                    bool quiesce_pending_case=false,
                                    bool wrong_session_new_sequence_case=false,
                                    bool recoverable_raw_case=false,
                                    bool wrong_price_raw_case=false,
                                    bool invalid_execution_raw_case=false,
                                    bool reconciled_raw_case=false) {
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
  grc_hooks.fail_data_sync=grc1_sync_case;
  grc_hooks.fail_write_after_bytes=grc1_write_case ? 3 : 0;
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
  std::atomic<bool> pause_gateway{gateway_stop_case};
  gateway_sim::AsyncSimulatedGatewayV1 gateway(
      claims,1,gateway_stop_case ? &pause_gateway : nullptr,
      nullptr,nullptr,31);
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
  auto rejected_command=command;
  rejected_command.risk_command_id=2;
  rejected_command.oms_command_id=12;
  rejected_command.reservation_id=802;
  rejected_command.intent.intent_id=1001;
  rejected_command.intent.open_quantity_lots=11;
  auto blocked_command=rejected_command;
  blocked_command.risk_command_id=3;
  blocked_command.oms_command_id=13;
  blocked_command.reservation_id=803;
  blocked_command.intent.intent_id=1002;
  auto queued_command=rejected_command;
  queued_command.risk_command_id=4;
  queued_command.oms_command_id=14;
  queued_command.reservation_id=804;
  queued_command.intent.intent_id=1003;
  const runtime::EventEnvelopeV1 rejection_event{101,1,7,5,1,69,0,1};
  const runtime::EventEnvelopeV1 command_event{102,1,7,5,2,70,0,1};
  const runtime::EventEnvelopeV1 blocked_event{103,1,7,5,3,71,102,1};
  const runtime::EventEnvelopeV1 queued_event{104,1,7,5,4,72,103,1};
  const std::array descriptors{
      execution_projection::SimulationCommandDescriptorV1{
          rejection_event,grc1_sync_case || grc1_write_case ?
              command : rejected_command,69,0,31,stream,1,700,600,2,100},
      execution_projection::SimulationCommandDescriptorV1{
          command_event,command,70,0,31,stream,1,701,601,2,100},
      execution_projection::SimulationCommandDescriptorV1{
          blocked_event,blocked_command,71,0,31,stream,2,702,602,2,100},
      execution_projection::SimulationCommandDescriptorV1{
          queued_event,queued_command,72,0,31,stream,3,703,603,2,100}};
  runtime::InMemoryPartitionExecutorV1 executor(1,7,5,1,2);
  assert(executor.bind_producer());
  std::atomic<bool> pause_submit{},submit_entered{};
  execution_projection::OwnerDurableLoopHooksV1 loop_hooks{};
  if (quiesce_inflight_case) {
    loop_hooks.pause_after_admission=&pause_submit;
    loop_hooks.entered_after_admission=&submit_entered;
  }
  execution_projection::OwnerDurableSimulationLoopV1 simulation(
      executor,*gate,*outbox,gateway,bridge,projection,report_handoff,
      descriptors,loop_hooks);
  assert(simulation.bind_owner());
  const bool measuring=std::getenv("GTRADER_MEASURE_OWNER_BOUNDARY")!=nullptr;
  std::array<std::int64_t,4096> tick_ns{};
  std::size_t tick_count{},tick_calls{};
  const auto wall_start=std::chrono::steady_clock::now();
  const auto cpu_start=std::clock();
  auto timed_tick=[&] {
    const auto start=std::chrono::steady_clock::now();
    count_owner_allocation=measuring;
    const auto result=simulation.tick();
    count_owner_allocation=false;
    ++tick_calls;
    if (measuring && tick_count<tick_ns.size())
      tick_ns[tick_count++]=std::chrono::duration_cast<
          std::chrono::nanoseconds>(std::chrono::steady_clock::now()-start).count();
    return result;
  };
  trace_marker("GTRADER_HOT_BEGIN:business_route\n");
  inject_owner_io("business");
  if (grc1_sync_case || grc1_write_case) {
    assert(simulation.try_submit(rejection_event)==
           runtime::PartitionSubmitStatusV1::Accepted);
    assert(timed_tick().command==runtime::PartitionDrainStatusV1::Drained);
    assert(simulation.request_stop());
    pause_grc1.store(false,std::memory_order_release);
    const auto faulted=wait_for<runtime::EventLoopTickResultV1>([&]
        () -> std::optional<runtime::EventLoopTickResultV1> {
      const auto result=timed_tick();
      return result.status==runtime::EventLoopTickStatusV1::Faulted ?
          std::optional(result) : std::nullopt;
    });
    assert(faulted && simulation.faulted() && journal->faulted() &&
           simulation.report_production()==
               execution_projection::ReportProductionStateV1::Faulted &&
           !simulation.last_verified_cut() &&
           state->reserved_lots({1,10,99})==0 && claims.pending()==0 &&
           !gateway.try_poll());
    assert(!simulation.request_stop() && !simulation.retire_route_ports());
    trace_marker("GTRADER_HOT_END:business_route\n");
    outbox->stop();
    gateway.stop();
    journal->stop();
    auto replay_state=std::make_shared<trading_sim::PreallocatedRiskOmsV1>(
        1,1,2,2,4,1,2,1);
    assert(replay_state->preload_limit({1,10,99},10));
    assert(replay_state->preload_order(
        {1,901,1,10,7,99,8,contracts::Side::Buy}));
    assert(replay_state->seal());
    auto replay_journal=std::make_shared<
        trading_sim::AsyncRiskOmsJournalWorkerV1>(
            grc_path,trading_sim::Grc1IdentityV1{7,11,*fingerprint},2,2,4);
    assert(replay_journal->start()==
           trading_sim::Grc1WorkerStartStatusV1::Ready);
    assert(replay_journal->bind_owner());
    trading_sim::CommitGateV1 replay_gate(
        replay_state,replay_journal,7,11);
    assert(replay_gate.initialize()==trading_sim::CommitGateInitStatusV1::Ready);
    assert(static_cast<bool>(replay_gate.replayed_receipt(1))==grc1_sync_case &&
           replay_state->reserved_lots({1,10,99})==
               (grc1_sync_case ? 4U : 0U) && claims.pending()==0);
    replay_journal->stop();
    std::filesystem::remove_all(root);
    return true;
  }
  auto wrong_correlation=command_event;
  wrong_correlation.correlation_id=71;
  assert(simulation.try_submit(wrong_correlation)==
         runtime::PartitionSubmitStatusV1::InvalidEnvelope);
  auto wrong_tenant=command_event;
  wrong_tenant.tenant_id=2;
  assert(simulation.try_submit(wrong_tenant)==
         runtime::PartitionSubmitStatusV1::InvalidEnvelope);
  auto wrong_partition=command_event;
  wrong_partition.partition_key=8;
  assert(simulation.try_submit(wrong_partition)==
         runtime::PartitionSubmitStatusV1::InvalidEnvelope);
  auto wrong_producer=command_event;
  wrong_producer.producer_id=6;
  assert(simulation.try_submit(wrong_producer)==
         runtime::PartitionSubmitStatusV1::InvalidEnvelope);
  assert(simulation.try_submit(rejection_event)==
         runtime::PartitionSubmitStatusV1::Accepted);
  assert(timed_tick().command==runtime::PartitionDrainStatusV1::Drained);
  pause_grc1.store(false,std::memory_order_release);
  const auto refused=wait_for<trading_sim::RiskOmsResultV1>([&]
      () -> std::optional<trading_sim::RiskOmsResultV1> {
    (void)timed_tick();
    return simulation.last_business_result();
  });
  assert(refused && refused->status==trading_sim::RiskOmsStatusV1::LimitExceeded &&
         !simulation.last_verified_cut() && claims.pending()==0);
  pause_grc1.store(true,std::memory_order_release);
  assert(simulation.try_submit(command_event)==runtime::PartitionSubmitStatusV1::Accepted);
  assert(simulation.try_submit(command_event)==runtime::PartitionSubmitStatusV1::Duplicate);
  assert(timed_tick().command==runtime::PartitionDrainStatusV1::Drained);
  assert(simulation.try_submit(blocked_event)==
         runtime::PartitionSubmitStatusV1::Accepted);
  assert(simulation.try_submit(queued_event)==
         runtime::PartitionSubmitStatusV1::Accepted);
  assert(timed_tick().command==runtime::PartitionDrainStatusV1::Backpressure &&
         executor.pending()==2 && simulation.completed_commands()==1);
  assert(!simulation.last_verified_cut() && claims.pending()==0);
  if (quiesce_pending_case) {
    assert(!simulation.retire_route_ports());
    assert(simulation.request_stop());
    assert(simulation.report_production()==
           execution_projection::ReportProductionStateV1::Open);
    assert(simulation.try_submit(command_event)==
           runtime::PartitionSubmitStatusV1::InvalidConfig);
  }
  if (grc1_stop_case) {
    journal->stop();
    assert(timed_tick().status==runtime::EventLoopTickStatusV1::Faulted &&
           simulation.faulted() && !simulation.last_verified_cut() &&
           state->reserved_lots({1,10,99})==0 && claims.pending()==0);
    trace_marker("GTRADER_HOT_END:business_route\n");
    outbox->stop();
    gateway.stop();
    std::filesystem::remove_all(root);
    return true;
  }
  const auto ack_start=std::chrono::steady_clock::now();
  pause_grc1.store(false,std::memory_order_release);
  const auto ack_deadline=std::chrono::steady_clock::now()+
      std::chrono::seconds(5);
  while (!journal->has_pending_ack() &&
         std::chrono::steady_clock::now()<ack_deadline)
    std::this_thread::yield();
  assert(journal->has_pending_ack());
  if (grc1_ack_lost_case) {
    journal->stop();
    assert(timed_tick().status==runtime::EventLoopTickStatusV1::Faulted &&
           simulation.faulted() && !simulation.last_verified_cut() &&
           state->reserved_lots({1,10,99})==0 && claims.pending()==0);
    trace_marker("GTRADER_HOT_END:business_route\n");
    outbox->stop();
    gateway.stop();
    auto replay_state=std::make_shared<trading_sim::PreallocatedRiskOmsV1>(
        1,1,2,2,4,1,2,1);
    assert(replay_state->preload_limit({1,10,99},10));
    assert(replay_state->preload_order(
        {1,901,1,10,7,99,8,contracts::Side::Buy}));
    assert(replay_state->seal());
    auto replay_journal=std::make_shared<
        trading_sim::AsyncRiskOmsJournalWorkerV1>(
            grc_path,trading_sim::Grc1IdentityV1{7,11,*fingerprint},2,2,4);
    assert(replay_journal->start()==
           trading_sim::Grc1WorkerStartStatusV1::Ready);
    assert(replay_journal->bind_owner());
    trading_sim::CommitGateV1 replay_gate(
        replay_state,replay_journal,7,11);
    assert(replay_gate.initialize()==trading_sim::CommitGateInitStatusV1::Ready);
    assert(replay_gate.replayed_receipt(2) &&
           replay_state->reserved_lots({1,10,99})==4 && claims.pending()==0);
    replay_journal->stop();
    std::filesystem::remove_all(root);
    return true;
  }
  const auto before_ack_tick=tick_calls;
  (void)timed_tick();
  const auto admitted=simulation.last_verified_cut();
  const auto ack_ns=std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now()-ack_start).count();
  assert(admitted && state->reserved_lots({1,10,99})==4 &&
         claims.pending()==0 && executor.pending()==2 &&
         tick_calls==before_ack_tick+1 &&
         simulation.completed_commands()==2 &&
         simulation.last_completed_event_id()==command_event.event_id);
  if (outbox_stop_case) {
    (void)timed_tick();
    outbox->stop();
    const auto unresolved=outbox->unresolved_plan_ids();
    assert(unresolved.size()==1 && unresolved[0]==70);
    assert(timed_tick().status==runtime::EventLoopTickStatusV1::Faulted &&
           simulation.faulted() && !simulation.last_outbox_completion() &&
           !simulation.last_fill() && claims.pending()==0 &&
           state->reserved_lots({1,10,99})==4);
    trace_marker("GTRADER_HOT_END:business_route\n");
    gateway.stop();
    {
      ems::Gro2WalV1 inspect(outbox_path,
          ems::Gro2WalOpenModeV1::RecoverExisting);
      assert(inspect.healthy() && !inspect.ready(70) &&
             !inspect.unknown(70));
    }
    ems::GatewayClaimQueueV1 restart_claims(1);
    ems::AsyncGrc1OutboxWorkerV1 restarted_outbox(
        outbox_path,grc_path,restart_claims,1,1,{evidence});
    assert(restarted_outbox.start()==ems::AsyncOutboxStartStatusV1::Ready);
    assert(restarted_outbox.bind_owner());
    assert(restart_claims.pending()==0 && !restarted_outbox.try_poll());
    restarted_outbox.stop();
    journal->stop();
    std::filesystem::remove_all(root);
    return true;
  }
  const auto outbox_start=std::chrono::steady_clock::now();
  if (ready_recover_case) gateway.stop();
  pause_outbox.store(false,std::memory_order_release);
  if (ready_recover_case) {
    const auto failed=wait_for<ems::AsyncOutboxCompletionV1>([&]
        () -> std::optional<ems::AsyncOutboxCompletionV1> {
      (void)timed_tick();
      return simulation.last_outbox_completion();
    });
    assert(failed && failed->plan_id==70 &&
           failed->ready==ems::Gro2ReadyStatusV1::Appended &&
           failed->claim==ems::Gro2ClaimStatusV1::Unavailable &&
           simulation.faulted() && !simulation.last_fill() &&
           claims.pending()==0);
    trace_marker("GTRADER_HOT_END:business_route\n");
    outbox->stop();
    journal->stop();
    {
      ems::Gro2WalV1 inspect(outbox_path,
          ems::Gro2WalOpenModeV1::RecoverExisting);
      assert(inspect.healthy() && inspect.ready(70) &&
             inspect.unknown(70)==false);
    }
    auto replay_state=std::make_shared<trading_sim::PreallocatedRiskOmsV1>(
        1,1,2,2,4,1,2,1);
    assert(replay_state->preload_limit({1,10,99},10));
    assert(replay_state->preload_order(
        {1,901,1,10,7,99,8,contracts::Side::Buy}));
    assert(replay_state->seal());
    auto replay_journal=std::make_shared<
        trading_sim::AsyncRiskOmsJournalWorkerV1>(
            grc_path,trading_sim::Grc1IdentityV1{7,11,*fingerprint},2,2,4);
    assert(replay_journal->start()==
           trading_sim::Grc1WorkerStartStatusV1::Ready);
    assert(replay_journal->bind_owner());
    auto replay_gate=std::make_shared<trading_sim::CommitGateV1>(
        replay_state,replay_journal,7,11);
    assert(replay_gate->initialize()==trading_sim::CommitGateInitStatusV1::Ready);
    const auto receipt=replay_gate->replayed_receipt(2);
    assert(receipt && replay_state->reserved_lots({1,10,99})==4);
    auto replay_evidence=std::make_shared<ems::AsyncOutboxEvidenceV1>(
        frozen,replay_gate);
    ems::GatewayClaimQueueV1 replay_claims(1);
    gateway_sim::AsyncSimulatedGatewayV1 replay_gateway(
        replay_claims,1,nullptr,nullptr,nullptr,31);
    assert(replay_gateway.start()==gateway_sim::AsyncGatewayStartStatusV1::Ready);
    assert(replay_gateway.bind_response_owner());
    ems::AsyncGrc1OutboxWorkerV1 replay_outbox(
        outbox_path,grc_path,replay_claims,1,1,{replay_evidence});
    assert(replay_outbox.start()==ems::AsyncOutboxStartStatusV1::Ready);
    assert(replay_outbox.bind_owner());
    assert(replay_claims.pending()==0 && !replay_gateway.try_poll());
    assert(replay_outbox.submit_recovered(70,*receipt,0,31)==
           ems::AsyncOutboxSubmitStatusV1::Accepted);
    const auto recovered=wait_for<ems::AsyncOutboxCompletionV1>(
        [&] { return replay_outbox.try_poll(); });
    assert(recovered && recovered->plan_id==70 &&
           recovered->claim==ems::Gro2ClaimStatusV1::Claimed);
    const auto response=wait_for<gateway_sim::AsyncGatewayResponseV1>(
        [&] { return replay_gateway.try_poll(); });
    assert(response && response->plan.plan_id==70 &&
           response->status==gateway_sim::AsyncGatewayResponseStatusV1::
               HandoffObserved);
    assert(replay_outbox.submit_recovered(70,*receipt,0,31)==
           ems::AsyncOutboxSubmitStatusV1::Accepted);
    const auto duplicate=wait_for<ems::AsyncOutboxCompletionV1>(
        [&] { return replay_outbox.try_poll(); });
    assert(duplicate && duplicate->plan_id==70 &&
           duplicate->claim==ems::Gro2ClaimStatusV1::AlreadyUnknown &&
           !replay_gateway.try_poll());
    replay_outbox.stop();
    replay_gateway.stop();
    {
      ems::Gro2WalV1 inspect(outbox_path,
          ems::Gro2WalOpenModeV1::RecoverExisting);
      assert(inspect.healthy() && inspect.unknown(70)==true);
    }
    replay_journal->stop();
    std::filesystem::remove_all(root);
    return true;
  }
  const auto routed=wait_for<ems::AsyncOutboxCompletionV1>([&]
      () -> std::optional<ems::AsyncOutboxCompletionV1> {
    (void)timed_tick();
    return simulation.last_outbox_completion();
  });
  assert(routed && routed->plan_id==70 &&
         routed->ready==ems::Gro2ReadyStatusV1::Appended &&
         routed->claim==ems::Gro2ClaimStatusV1::Claimed);
  if (gateway_stop_case) {
    assert(report_handoff.try_emplace(execution::TradeReportV1{})==
           runtime::QueueStatusV1::Ok);
    gateway.stop();
    assert(timed_tick().status==runtime::EventLoopTickStatusV1::Faulted &&
           simulation.faulted() && report_handoff.pending()==1);
    trace_marker("GTRADER_HOT_END:business_route\n");
    outbox->stop();
    journal->stop();
    std::filesystem::remove_all(root);
    return true;
  }
  const auto gateway_start=std::chrono::steady_clock::now();
  const auto fill=wait_for<execution::TradeReportV1>([&]
      () -> std::optional<execution::TradeReportV1> {
    (void)timed_tick();
    return simulation.last_fill();
  });
  const auto gateway_ns=std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now()-gateway_start).count();
  const auto outbox_to_fill_ns=std::chrono::duration_cast<
      std::chrono::nanoseconds>(std::chrono::steady_clock::now()-outbox_start).count();
  assert(fill && fill->envelope.correlation_id==70 &&
         fill->order_id==901 && fill->venue_session_id==31);
  const auto queued_done=wait_for<trading_sim::RiskOmsResultV1>([&]
      () -> std::optional<trading_sim::RiskOmsResultV1> {
    (void)timed_tick();
    return simulation.completed_commands()==4 ?
        simulation.last_business_result() : std::nullopt;
  });
  assert(queued_done && queued_done->status==
         trading_sim::RiskOmsStatusV1::LimitExceeded &&
         simulation.completed_event_id(2)==blocked_event.event_id &&
         simulation.completed_event_id(3)==queued_event.event_id &&
         claims.pending()==0 && state->reserved_lots({1,10,99})==4);
  trace_marker("GTRADER_HOT_END:business_route\n");
  if (quiesce_inflight_case) {
    submit_entered.store(false,std::memory_order_release);
    pause_submit.store(true,std::memory_order_release);
    std::atomic<runtime::PartitionSubmitStatusV1> in_flight_status{};
    std::thread producer([&] {
      assert(!simulation.request_stop());
      in_flight_status.store(simulation.try_submit(command_event),
          std::memory_order_release);
    });
    const auto deadline=std::chrono::steady_clock::now()+
        std::chrono::seconds(5);
    while (!submit_entered.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now()<deadline)
      std::this_thread::yield();
    assert(submit_entered.load(std::memory_order_acquire));
    assert(!simulation.retire_route_ports());
    assert(simulation.request_stop());
    const auto during_quiesce=timed_tick();
    assert(during_quiesce.status==runtime::EventLoopTickStatusV1::Idle ||
           during_quiesce.status==runtime::EventLoopTickStatusV1::Progress);
    assert(simulation.try_submit(command_event)==
           runtime::PartitionSubmitStatusV1::InvalidConfig);
    pause_submit.store(false,std::memory_order_release);
    producer.join();
    assert(in_flight_status.load(std::memory_order_acquire)==
           runtime::PartitionSubmitStatusV1::WrongThread);
  }
  if (quiesce_pending_case) {
    assert(simulation.report_production()==
           execution_projection::ReportProductionStateV1::Finished);
    assert(timed_tick().status==runtime::EventLoopTickStatusV1::Idle);
  }
  assert(simulation.retire_route_ports());
  assert(simulation.report_production()==
         execution_projection::ReportProductionStateV1::Finished);
  assert(simulation.try_submit(command_event)==
         runtime::PartitionSubmitStatusV1::InvalidConfig);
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
  const auto fault_deadline=std::chrono::steady_clock::now()+
      std::chrono::seconds(5);
  while (!failed_outbox.faulted() &&
         std::chrono::steady_clock::now()<fault_deadline)
    std::this_thread::yield();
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
  std::atomic<bool> report_taken{false};
  std::atomic<bool> allow_projection_publish{false};
  std::atomic<bool> replay_seen{false};
  std::thread ingress_owner([&] {
    assert(report_handoff.bind_consumer()==runtime::QueueStatusV1::Ok);
    const auto deadline=std::chrono::steady_clock::now()+
        std::chrono::seconds(5);
    while (!allow_report_take.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now()<deadline)
      std::this_thread::yield();
    assert(allow_report_take.load(std::memory_order_acquire));
    assert(simulation.report_production()==
           execution_projection::ReportProductionStateV1::Finished);
    auto received=report_handoff.try_take();
    assert(received.status==runtime::QueueStatusV1::Ok && received.value);
    const auto& report=*received.value;
    assert(bridge.bind_producer()==
           execution_projection::BridgeBindStatusV1::Bound);
    report_taken.store(true,std::memory_order_release);
    const auto publish_deadline=std::chrono::steady_clock::now()+
        std::chrono::seconds(5);
    while (!allow_projection_publish.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now()<publish_deadline)
      std::this_thread::yield();
    assert(allow_projection_publish.load(std::memory_order_acquire));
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
    const auto admit_report=[&](const execution::TradeReportV1& candidate) {
      if (!ingress_manifest->healthy() || !ingress_registry.healthy() ||
          !ingress_registry.path_identity_matches() ||
          !ingress_manifest->matches(ingress_registry) ||
          ingress_manifest->required().size()!=1 ||
          ingress_registry.sources().size()!=1)
        return execution::EconomicAdmissionStatusV1::Unavailable;
      const auto& registered=ingress_registry.sources().front();
      const auto& required=ingress_manifest->required().front();
      const auto same_stream=[&](const execution::IngressStreamV1& value) {
        return value.tenant_id==stream.tenant_id &&
            value.producer_id==stream.producer_id &&
            value.partition_key==stream.partition_key &&
            value.epoch==stream.epoch;
      };
      if (!same_stream(registered.stream) || !same_stream(required) ||
          registered.device!=ingress_file.device ||
          registered.inode!=ingress_file.inode)
        return execution::EconomicAdmissionStatusV1::Unavailable;
      const auto plan=recovered_outbox.session_bound_unknown_plan(
          candidate.envelope.correlation_id);
      if (!plan) return execution::EconomicAdmissionStatusV1::Unavailable;
      const bool matches=plan->plan_id && plan->risk_token &&
          plan->reservation_id && plan->lots &&
          candidate.envelope.tenant_id==plan->tenant_id &&
          candidate.account_id==plan->account_id &&
          candidate.order_id==plan->order_id &&
          candidate.order_revision==plan->order_revision &&
          candidate.venue_id==plan->venue_id &&
          candidate.venue_session_id==plan->expected_venue_session_id &&
          candidate.instrument_id==plan->instrument_id &&
          candidate.side==plan->side && candidate.quantity_lots &&
          candidate.quantity_lots<=plan->lots && candidate.price_ticks>0;
      return matches ? execution::EconomicAdmissionStatusV1::Authorized :
                       execution::EconomicAdmissionStatusV1::Rejected;
    };
    execution::AsyncIngressWorkerHooksV1 ingress_hooks{};
    ingress_hooks.before_sync=[](int fd) {
      trace_marker("GTRADER_HOT_WORKER:ingress_sync\n");
      return ::fsync(fd);
    };
    ingress_hooks.strict_economic_admission=true;
    ingress_hooks.admit_economic=admit_report;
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
    if (!ingress_completion || ingress_completion->status!=
        execution::AsyncIngressCompletionStatusV1::BusinessApplied)
      std::fprintf(stderr,"ingress_debug available=%d status=%d result=%d\n",
                   static_cast<bool>(ingress_completion),
                   ingress_completion ? static_cast<int>(ingress_completion->status) : -1,
                   ingress_completion ? static_cast<int>(ingress_completion->result.status) : -1);
    assert(ingress_completion && ingress_completion->status==
           execution::AsyncIngressCompletionStatusV1::BusinessApplied);
    trace_marker("GTRADER_HOT_END:ingress_owner\n");
    const auto authority_generation=bridge.capture_authority_generation();
    const auto resolved=resolver.resolve(*ingress_completion);
    assert(resolved.status==execution_projection::ResolveStatusV1::Resolved);
    assert(bridge.try_publish(resolved,authority_generation)==
           execution_projection::BridgePublishStatusV1::Accepted);
    ingress.stop();
    auto restart_hooks=ingress_hooks;
    restart_hooks.before_sync={};
    if (recoverable_raw_case || reconciled_raw_case || wrong_price_raw_case ||
        invalid_execution_raw_case) {
      restart_hooks.admit_economic=[&](
          const execution::TradeReportV1& candidate) {
        return candidate.envelope.producer_sequence==3 ?
            execution::EconomicAdmissionStatusV1::Unavailable :
            admit_report(candidate);
      };
    }
    {
    execution::AsyncIngressWorkerV1 restarted(
        ingress_path,stream,ingress_file,2,2,2,restart_hooks);
    assert(restarted.start()==execution::AsyncIngressStartStatusV1::Ready);
    const auto recovered=restarted.recovered();
    assert(recovered.size()==1 && recovered[0].economic &&
           recovered[0].report.execution_id==fill->execution_id);
    assert(restarted.bind_owner());
    const auto replay_once=[&] {
      assert(restarted.try_submit_trade(report)==
             execution::AsyncIngressSubmitStatusV1::TransportAccepted);
      const auto replay=wait_for<execution::AsyncIngressCompletionV1>(
          [&] { return restarted.try_poll(); });
      if (!replay || replay->status!=execution::AsyncIngressCompletionStatusV1::Replay ||
          replay->cut)
        std::fprintf(stderr,"restart replay available=%d status=%d faulted=%d\n",
                     static_cast<bool>(replay),
                     replay ? static_cast<int>(replay->status) : -1,restarted.faulted());
      assert(replay && replay->status==
             execution::AsyncIngressCompletionStatusV1::Replay && !replay->cut);
    };
    if (std::getenv("GTRADER_TEST_REPLAY_DURING_RETIREMENT")) {
      const auto wal_size=std::filesystem::file_size(ingress_path);
      {
        runtime::RetirementPublicationFenceV1 held_by_retirement;
        replay_once();
      }
      assert(std::filesystem::file_size(ingress_path)==wal_size);
    } else {
      replay_once();
    }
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
    const runtime::EventEnvelopeV1 information{702,1,7,90,2,70,701,1};
    assert(restarted.try_submit_non_economic(information)==
           execution::AsyncIngressSubmitStatusV1::TransportAccepted);
    const auto classified=wait_for<execution::AsyncIngressCompletionV1>(
        [&] { return restarted.try_poll(); });
    assert(classified && classified->status==
           execution::AsyncIngressCompletionStatusV1::ClassifiedNoEconomic);
    const auto classified_generation=bridge.capture_authority_generation();
    const auto classified_resolved=resolver.resolve(*classified);
    assert(classified_resolved.status==
           execution_projection::ResolveStatusV1::Resolved);
    assert(bridge.try_publish(classified_resolved,classified_generation)==
           execution_projection::BridgePublishStatusV1::Accepted);
    assert(bridge.pending()==2);
    if (wrong_session_new_sequence_case || recoverable_raw_case ||
        reconciled_raw_case ||
        wrong_price_raw_case || invalid_execution_raw_case) {
      auto novel_wrong_session=report;
      novel_wrong_session.envelope.event_id=703;
      novel_wrong_session.envelope.producer_sequence=3;
      novel_wrong_session.execution_id=603;
      if (invalid_execution_raw_case)
        novel_wrong_session.execution_id=0;
      novel_wrong_session.venue_session_id=
          wrong_session_new_sequence_case ? 32 : 31;
      if (wrong_price_raw_case) {
        const auto plan=recovered_outbox.session_bound_unknown_plan(
            report.envelope.correlation_id);
        assert(plan && plan->side==contracts::Side::Buy);
        novel_wrong_session.price_ticks=plan->limit_price_ticks+1;
      }
      assert(restarted.try_submit_trade(novel_wrong_session)==
             execution::AsyncIngressSubmitStatusV1::TransportAccepted);
      const auto wrong_new=wait_for<execution::AsyncIngressCompletionV1>(
          [&] { return restarted.try_poll(); });
      assert(wrong_new && resolver.resolve(*wrong_new).status!=
             execution_projection::ResolveStatusV1::Resolved);
      assert(wrong_new->status==
             execution::AsyncIngressCompletionStatusV1::RawDurableUnclassified &&
             !wrong_new->cut);
      restarted.stop();
      execution::ExecutionIngressJournal inspect(
          ingress_path,stream,{},execution::IngressOpenMode::RecoverExisting,
          ingress_file,[&](const execution::TradeReportV1& candidate) {
            return admit_report(candidate)==
                execution::EconomicAdmissionStatusV1::Authorized;
          });
      assert(!inspect.healthy() &&
             inspect.recovery_status()==
                 execution::JournalRecoveryStatus::UnclassifiedRaw &&
             inspect.unclassified_raw_report() &&
             inspect.unclassified_raw_report()->execution_id==
                 (invalid_execution_raw_case ? 0U : 603U) &&
             inspect.ledger().snapshot().empty() &&
             !inspect.validated_complete_prefix_cut());
      assert(!execution_flow::capture_active_source_prefix_v1(
          ingress_registry,inspect));
      if (wrong_session_new_sequence_case) {
        assert(bridge.fail_producing());
        assert(!bridge.finish_producing());
      }
      const auto raw_plan=recovered_outbox.session_bound_unknown_plan_for_raw(
          inspect,*ingress_manifest,ingress_registry);
      assert(raw_plan.has_value()==
             (recoverable_raw_case || reconciled_raw_case));
      if (raw_plan)
        assert(raw_plan->plan_id==report.envelope.correlation_id &&
               raw_plan->expected_venue_session_id==31);
      if (recoverable_raw_case || reconciled_raw_case) {
        const auto witness=recovered_outbox.reconciliation_witness_for_raw(
            inspect,*ingress_manifest,ingress_registry);
        assert(witness && !witness->authority_bytes.empty() &&
               recovered_outbox.verifies_reconciliation_witness(
                   *inspect.unclassified_raw_report(),*witness,ingress_path,
                   *ingress_manifest,ingress_registry));
        auto changed_report=*inspect.unclassified_raw_report();
        changed_report.execution_id++;
        assert(!recovered_outbox.verifies_reconciliation_witness(
            changed_report,*witness,ingress_path,*ingress_manifest,
            ingress_registry));
        if (reconciled_raw_case) {
          const auto reject_changed_authority=[&](
              const std::filesystem::path& authority_path) {
            const auto size=std::filesystem::file_size(authority_path);
            const int fd=::open(authority_path.c_str(),O_WRONLY|O_APPEND);
            assert(fd>=0);
            const char changed=0x5a;
            assert(::write(fd,&changed,1)==1);
            ::close(fd);
            assert(!recovered_outbox.verifies_reconciliation_witness(
                *inspect.unclassified_raw_report(),*witness,ingress_path,
                *ingress_manifest,ingress_registry));
            std::filesystem::resize_file(authority_path,size);
            assert(recovered_outbox.verifies_reconciliation_witness(
                *inspect.unclassified_raw_report(),*witness,ingress_path,
                *ingress_manifest,ingress_registry));
          };
          reject_changed_authority(outbox_path);
          reject_changed_authority(manifest_path);
          reject_changed_authority(registry_path);
          const auto verifier=[&](const execution::TradeReportV1& candidate,
                                  const execution::IngressReconciliationWitnessV1&
                                      evidence) {
            return recovered_outbox.verify_reconciliation_authority(
                candidate,evidence,ingress_path,*ingress_manifest,
                ingress_registry);
          };
          execution::ExecutionIngressJournal pending(
              ingress_path,stream,{},execution::IngressOpenMode::RecoverExisting,
              ingress_file,[&](const execution::TradeReportV1& candidate) {
                return admit_report(candidate)==
                    execution::EconomicAdmissionStatusV1::Authorized;
              },verifier);
          assert(!pending.healthy() && pending.recovery_status()==
              execution::JournalRecoveryStatus::UnclassifiedRaw);
          assert(pending.reconcile_unclassified_raw(*witness).status==
              execution::IngressAppendStatus::ReconciliationCommitted &&
              pending.ledger().snapshot().empty());
          const auto reject_changed_recovery=[&](
              const std::filesystem::path& authority_path) {
            const auto size=std::filesystem::file_size(authority_path);
            const int fd=::open(authority_path.c_str(),O_WRONLY|O_APPEND);
            assert(fd>=0);
            const char changed=0x5a;
            assert(::write(fd,&changed,1)==1);
            ::close(fd);
            execution::ExecutionIngressJournal denied(
                ingress_path,stream,{},execution::IngressOpenMode::RecoverExisting,
                ingress_file,[&](const execution::TradeReportV1& candidate) {
                  return admit_report(candidate)==
                      execution::EconomicAdmissionStatusV1::Authorized;
                },verifier);
            assert(!denied.healthy() &&
                   denied.recovery_status()==
                       execution::JournalRecoveryStatus::SourceMismatch &&
                   denied.ledger().snapshot().empty());
            std::filesystem::resize_file(authority_path,size);
          };
          reject_changed_recovery(outbox_path);
          reject_changed_recovery(manifest_path);
          reject_changed_recovery(registry_path);
          ems::DurableGrc1RouteOutboxV1 missing_outbox(
              root/"missing-reconcile.gro2",grc_path,
              ems::Gro2WalOpenModeV1::RecoverExisting);
          execution::ExecutionIngressJournal denied(
              ingress_path,stream,{},execution::IngressOpenMode::RecoverExisting,
              ingress_file,[&](const execution::TradeReportV1& candidate) {
                return admit_report(candidate)==
                    execution::EconomicAdmissionStatusV1::Authorized;
              },[&](const execution::TradeReportV1& candidate,
                     const execution::IngressReconciliationWitnessV1& evidence) {
                return missing_outbox.verifies_reconciliation_witness(
                    candidate,evidence,ingress_path,*ingress_manifest,
                    ingress_registry);
              });
          assert(!denied.healthy() && denied.recovery_status()==
              execution::JournalRecoveryStatus::SourceMismatch &&
              denied.ledger().snapshot().empty());
          const auto outbox_size=std::filesystem::file_size(outbox_path);
          {
            execution::ExecutionIngressJournal recovered(
                ingress_path,stream,{},execution::IngressOpenMode::RecoverExisting,
                ingress_file,[&](const execution::TradeReportV1& candidate) {
                  return admit_report(candidate)==
                      execution::EconomicAdmissionStatusV1::Authorized;
                },verifier);
            const auto facts=recovered.ledger().snapshot();
            assert(recovered.healthy() && facts.size()==2 &&
                   facts.front().execution_id==report.execution_id &&
                   facts.back().execution_id==603 &&
                   recovered.validated_complete_prefix_cut() &&
                   execution_flow::capture_active_source_prefix_v1(
                       ingress_registry,recovered));
            {
              assert(raw_plan);
              const auto& fill=facts.back();
              const auto tenant=fill.envelope.tenant_id;
              const auto expected=raw_plan->reservation_id;
              const auto wrong=expected+1;
              const auto lots=fill.quantity_lots;
              const auto oms_path=root/"reservation-proof.oms";
              oms::DurableReservationLedger oms(oms_path);
              assert(oms.add({tenant,fill.order_id,fill.order_revision,
                  fill.account_id,fill.venue_id,fill.instrument_id,lots*2,
                  fill.side})==oms::Status::Ok);
              assert(oms.reserve_external(100,tenant,fill.order_id,
                  fill.order_revision,expected,lots)==oms::Status::Ok);
              assert(oms.reserve_external(101,tenant,fill.order_id,
                  fill.order_revision,wrong,lots)==oms::Status::Ok);
              const auto read_oms=[&] {
                std::ifstream input(oms_path,std::ios::binary);
                assert(input);
                return std::string(std::istreambuf_iterator<char>(input),{});
              };
              const auto unchanged=read_oms();
              const auto event=runtime::identity_of(fill.envelope);
              assert(execution_flow::apply_confirmed_external(
                  oms,recovered,{tenant,fill.order_id,fill.order_revision,wrong},
                  event,102)==execution_flow::FlowStatus::Mismatch);
              assert(read_oms()==unchanged);
              assert(oms.snapshot_hold(tenant,expected)->lots==lots &&
                     oms.snapshot_hold(tenant,wrong)->lots==lots);

              const execution_flow::AdmittedExternalV1 admitted{
                  tenant,fill.order_id,fill.order_revision,expected};
              assert(recovered.reconciled_external_reservation(fill)==expected);
              assert(execution_flow::apply_confirmed_external(
                  oms,recovered,admitted,event,102)==execution_flow::FlowStatus::Applied);
              assert(execution_flow::apply_confirmed_external(
                  oms,recovered,admitted,event,102)==execution_flow::FlowStatus::Replay);
              const auto applied=read_oms();
              assert(applied!=unchanged &&
                     oms.snapshot_hold(tenant,expected)->lots==0 &&
                     oms.snapshot_hold(tenant,wrong)->lots==lots);
              assert(execution_flow::apply_confirmed_external(
                  oms,recovered,{tenant,fill.order_id,fill.order_revision,wrong},
                  event,102)==execution_flow::FlowStatus::Mismatch);
              assert(read_oms()==applied);
            }
            std::filesystem::resize_file(outbox_path,outbox_size+1);
            assert(!recovered.validated_complete_prefix_cut() &&
                   !recovered.validated_classified_prefix_cuts() &&
                   !recovered.durable_report_matches(facts.back()) &&
                   !recovered.reconciled_external_reservation(facts.back()) &&
                   !execution_flow::capture_active_source_prefix_v1(
                       ingress_registry,recovered));
            std::filesystem::resize_file(outbox_path,outbox_size);
            assert(recovered.validated_complete_prefix_cut());
          }
          auto reconciled_hooks=restart_hooks;
          reconciled_hooks.verify_reconciliation=verifier;
          execution::AsyncIngressWorkerV1 worker(
              ingress_path,stream,ingress_file,2,2,4,reconciled_hooks);
          assert(worker.start()==execution::AsyncIngressStartStatusV1::Ready &&
                 worker.bind_owner());
          const auto events=worker.recovered();
          const auto cut=worker.recovered_cut();
          assert(events.size()==3 && events.back().economic &&
                 events.back().report.execution_id==603 && cut &&
                 cut->prefix.sequence==3);
          const auto retry=events.back().report;
          assert(worker.try_submit_trade(retry)==
                 execution::AsyncIngressSubmitStatusV1::TransportAccepted);
          const auto replayed=wait_for<execution::AsyncIngressCompletionV1>(
              [&] { return worker.try_poll(); });
          assert(replayed && replayed->status==
                 execution::AsyncIngressCompletionStatusV1::Replay &&
                 !replayed->cut);
          std::filesystem::resize_file(outbox_path,outbox_size+1);
          assert(worker.try_submit_trade(retry)==
                 execution::AsyncIngressSubmitStatusV1::TransportAccepted);
          const auto stopped=wait_for<execution::AsyncIngressCompletionV1>(
              [&] { return worker.try_poll(); });
          assert(stopped && stopped->status==
                 execution::AsyncIngressCompletionStatusV1::Unavailable &&
                 !stopped->cut && worker.faulted() &&
                 !worker.recovered_cut());
          worker.stop();
          std::filesystem::resize_file(outbox_path,outbox_size);
          return;
        }
        ems::DurableGrc1RouteOutboxV1 absent_outbox(
            root/"absent-route.gro2",grc_path,
            ems::Gro2WalOpenModeV1::RecoverExisting);
        assert(!absent_outbox.session_bound_unknown_plan_for_raw(
            inspect,*ingress_manifest,ingress_registry));
        execution_flow::DurableIngressSourceRegistry absent_registry(
            root/"absent-sources.gts",
            execution_flow::SourceRegistryOpenMode::RecoverExisting);
        assert(!recovered_outbox.session_bound_unknown_plan_for_raw(
            inspect,*ingress_manifest,absent_registry));
        const auto replacement=root/"replacement.gtw";
        std::filesystem::copy_file(ingress_path,replacement);
        std::filesystem::rename(replacement,ingress_path);
        assert(!recovered_outbox.session_bound_unknown_plan_for_raw(
            inspect,*ingress_manifest,ingress_registry));
        assert(!recovered_outbox.verifies_reconciliation_witness(
            *inspect.unclassified_raw_report(),*witness,ingress_path,
            *ingress_manifest,ingress_registry));
      }
      return;
    }
    replay_seen.store(true,std::memory_order_release);
    restarted.stop();
    }
    execution::AsyncIngressWorkerV1 final_recovery(
        ingress_path,stream,ingress_file,2,2,2,restart_hooks);
    assert(final_recovery.start()==execution::AsyncIngressStartStatusV1::Ready);
    const auto final_events=final_recovery.recovered();
    assert(final_events.size()==2 && final_events[0].economic &&
           final_events[0].report.execution_id==report.execution_id &&
           !final_events[1].economic);
    assert(final_recovery.bind_owner());
    auto reordered=report;
    reordered.envelope.event_id=703;
    reordered.envelope.producer_sequence=4;
    reordered.execution_id=603;
    assert(final_recovery.try_submit_trade(reordered)==
           execution::AsyncIngressSubmitStatusV1::TransportAccepted);
    const auto gap=wait_for<execution::AsyncIngressCompletionV1>(
        [&] { return final_recovery.try_poll(); });
    assert(gap && gap->result.status==
           execution::IngressAppendStatus::SequenceGap && !gap->cut);
    final_recovery.stop();
    assert(bridge.finish_producing());
    assert(bridge.finish_producing());
    assert(bridge.try_publish({})==
           execution_projection::BridgePublishStatusV1::Closed);
  });
  assert(report_handoff.pending()==1);
  assert(simulation.request_stop());
  assert(timed_tick().status==runtime::EventLoopTickStatusV1::Idle);
  allow_report_take.store(true,std::memory_order_release);
  const auto taken_deadline=std::chrono::steady_clock::now()+
      std::chrono::seconds(5);
  while (!report_taken.load(std::memory_order_acquire) &&
         std::chrono::steady_clock::now()<taken_deadline)
    std::this_thread::yield();
  assert(report_taken.load(std::memory_order_acquire));
  assert(report_handoff.pending()==0 && bridge.pending()==0);
  assert(!bridge.finish_producing());
  assert(timed_tick().status==runtime::EventLoopTickStatusV1::Idle);
  allow_projection_publish.store(true,std::memory_order_release);
  ingress_owner.join();
  if (wrong_session_new_sequence_case) {
    assert(timed_tick().status==runtime::EventLoopTickStatusV1::Progress);
    assert(timed_tick().status==runtime::EventLoopTickStatusV1::Progress);
    assert(timed_tick().status==runtime::EventLoopTickStatusV1::Faulted);
    assert(simulation.faulted() && bridge.pending()==0 &&
           state->position_lots(1,10,99)==2);
  }
  if (wrong_session_new_sequence_case || recoverable_raw_case ||
      reconciled_raw_case ||
      wrong_price_raw_case || invalid_execution_raw_case) {
    journal->stop();
    std::filesystem::remove_all(root);
    return true;
  }
  trace_marker("GTRADER_HOT_BEGIN:business_projection\n");
  const auto applied=wait_for<execution_projection::ApplyIngressResultV1>([&]
      () -> std::optional<execution_projection::ApplyIngressResultV1> {
    (void)timed_tick();
    return simulation.last_projection_result();
  });
  trace_marker("GTRADER_HOT_END:business_projection\n");
  const bool success=applied && applied->status==
          execution_projection::ApplyIngressStatusV1::Applied &&
      state->reserved_lots({1,10,99})==2 &&
      state->order_view(1,901)->executed==2 &&
      state->position_lots(1,10,99)==2 && replay_seen.load();
  (void)timed_tick();
  assert(simulation.last_projection_result() &&
         simulation.last_projection_result()->status==
             execution_projection::ApplyIngressStatusV1::ClassifiedNoEconomic &&
         bridge.pending()==0 && state->position_lots(1,10,99)==2);
  assert(timed_tick().status==runtime::EventLoopTickStatusV1::Stopped);
  assert(simulation.request_stop());
  assert(timed_tick().status==runtime::EventLoopTickStatusV1::Stopped);
  if (measuring) {
    const auto wall_total_ns=std::chrono::duration_cast<
        std::chrono::nanoseconds>(std::chrono::steady_clock::now()-wall_start).count();
    const auto cpu_ns=static_cast<std::int64_t>(
        (std::clock()-cpu_start)*1000000000.0/CLOCKS_PER_SEC);
    std::fprintf(stderr,"GTRADER_MEASURE,wall_ack_ns,%lld\n",
                 static_cast<long long>(ack_ns));
    std::fprintf(stderr,"GTRADER_MEASURE,wall_gateway_ns,%lld\n",
                 static_cast<long long>(gateway_ns));
    std::fprintf(stderr,"GTRADER_MEASURE,wall_outbox_to_fill_ns,%lld\n",
                 static_cast<long long>(outbox_to_fill_ns));
    std::fprintf(stderr,"GTRADER_MEASURE,wall_total_ns,%lld\n",
                 static_cast<long long>(wall_total_ns));
    std::fprintf(stderr,"GTRADER_MEASURE,tick_calls,%zu\n",tick_calls);
    std::fprintf(stderr,"GTRADER_MEASURE,cpu_process_ns,%lld\n",
                 static_cast<long long>(cpu_ns));
    std::fprintf(stderr,"GTRADER_MEASURE,owner_allocations,%zu\n",
                 owner_allocations);
    for (std::size_t i=0;i<tick_count;++i)
      std::fprintf(stderr,"GTRADER_MEASURE,owner_tick_ns,%lld\n",
                   static_cast<long long>(tick_ns[i]));
  }
  journal->stop();
  std::filesystem::remove_all(root);
  return success;
}
}

int main() {
  assert(causal_path_reaches_projection(
      std::getenv("GTRADER_TEST_GATEWAY_STOP")!=nullptr,
      std::getenv("GTRADER_TEST_GRC1_STOP")!=nullptr,
      std::getenv("GTRADER_TEST_OUTBOX_STOP")!=nullptr,
      std::getenv("GTRADER_TEST_GRC1_SYNC")!=nullptr,
      std::getenv("GTRADER_TEST_GRC1_WRITE")!=nullptr,
      std::getenv("GTRADER_TEST_GRC1_ACK_LOST")!=nullptr,
      std::getenv("GTRADER_TEST_READY_RECOVER")!=nullptr,
      std::getenv("GTRADER_TEST_QUIESCE_INFLIGHT")!=nullptr,
      std::getenv("GTRADER_TEST_QUIESCE_PENDING")!=nullptr,
      std::getenv("GTRADER_TEST_WRONG_SESSION_NEW_SEQUENCE")!=nullptr,
      std::getenv("GTRADER_TEST_RECOVERABLE_RAW")!=nullptr,
      std::getenv("GTRADER_TEST_WRONG_PRICE_RAW")!=nullptr,
      std::getenv("GTRADER_TEST_INVALID_EXECUTION_RAW")!=nullptr,
      std::getenv("GTRADER_TEST_RECONCILED_RAW")!=nullptr));
}
