#include <gtrader/execution/trade_report_message_v1.hpp>
#include <gtrader/execution_projection/causal_recovery_v1.hpp>
#include <gtrader/execution_projection/owned_ingress_bridge_v1.hpp>
#include <gtrader/ems/durable_grc1_route_outbox_v1.hpp>
#include <gtrader/gateway_sim/async_simulated_gateway_v1.hpp>
#include <gtrader/gateway_sim/simulated_gateway_v1.hpp>
#include <gtrader/market_reference/durable_market_reference_v1.hpp>
#include <gtrader/runtime/in_process_message_bus_v1.hpp>
#include <gtrader/runtime/stream_message_port_v1.hpp>
#include <gtrader/strategy_sim/quote_message_v1.hpp>
#include <gtrader/strategy_sim/strategy_quote_event_loop_v1.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <algorithm>
#include <arpa/inet.h>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdint>
#include <filesystem>
#include <latch>
#include <netinet/in.h>
#include <optional>
#include <poll.h>
#include <string_view>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

using namespace gtrader;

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
bool preload(trading_sim::PreallocatedRiskOmsV1& state) {
  return state.preload_limit({1,10,99},4) &&
      state.preload_order({1,901,1,10,7,99,8,contracts::Side::Buy}) &&
      state.preload_order({1,902,1,10,7,99,8,contracts::Side::Buy}) &&
      state.seal();
}

std::optional<strategy_sim::StrategyQuoteCompletionV1> wait_for_quote(
    strategy_sim::StrategyQuoteEventLoopV1& strategy) {
  return wait_for<strategy_sim::StrategyQuoteCompletionV1>([&] {
    (void)strategy.tick();
    return strategy.try_take();
  });
}

template<class RunReceiver>
strategy_sim::StrategyQuoteCompletionV1 deliver_quote_and_retries(
    strategy_sim::StrategyQuoteEventLoopV1& strategy,
    const runtime::RuntimeMessageViewV1& sample,RunReceiver run_receiver) {
  using Submit=runtime::PartitionSubmitStatusV1;
  using Durability=strategy_sim::StrategyQuoteDurabilityV1;
  assert(strategy.start()==strategy_sim::StrategyQuoteStartStatusV1::Ready);
  assert(strategy.bind_owner());
  std::latch full(1),space_available(1);
  std::thread receiver([&] {
    assert(strategy.bind_producer());
    auto foreign=sample;
    foreign.envelope.producer_id+=1;
    assert(strategy.try_submit_message(foreign)==Submit::WrongProducer);
    auto malformed=sample;
    malformed.payload=malformed.payload.first(malformed.payload.size()-1);
    assert(strategy.try_submit_message(malformed)==Submit::InvalidEnvelope);
    run_receiver([&](auto receive,auto release) {
      for (int i=0;i<2;++i) {
        const auto next=receive();
        assert(next.envelope.event_id==sample.envelope.event_id &&
               strategy.try_submit_message(next)==Submit::Accepted);
        release();
      }
      const auto duplicate=receive();
      assert(duplicate.envelope.event_id==sample.envelope.event_id &&
             strategy.try_submit_message(duplicate)==Submit::Backpressure);
      full.count_down();
      space_available.wait();
      assert(strategy.try_submit_message(duplicate)==Submit::Accepted);
      release();
    });
  });

  full.wait();
  const auto recorded=wait_for_quote(strategy);
  assert(recorded && recorded->durability==Durability::Recorded);
  const auto first_replay=wait_for_quote(strategy);
  assert(first_replay && first_replay->submission_id==2 &&
         first_replay->durability==Durability::Replay);
  space_available.count_down();
  receiver.join();
  const auto replay=wait_for_quote(strategy);
  assert(replay && replay->submission_id==3 &&
         replay->quote_sequence==recorded->quote_sequence &&
         replay->evaluation_time_ns==recorded->evaluation_time_ns &&
         replay->durability==Durability::Replay &&
         replay->decision.status==strategy_sim::QuoteDecisionStatusV1::ReplayCandidate);
  return *recorded;
}

struct QuoteListener {
  int descriptor{-1};
  sockaddr_storage address{};
  socklen_t address_size{sizeof(address)};
};

QuoteListener listen_for_quotes(bool tcp,const std::filesystem::path& path) {
  QuoteListener listener;
  listener.descriptor=::socket(tcp ? AF_INET : AF_UNIX,SOCK_STREAM,0);
  assert(listener.descriptor>=0);
  if (tcp) {
    sockaddr_in address{};
    address.sin_family=AF_INET;
    address.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
    assert(::bind(listener.descriptor,reinterpret_cast<sockaddr*>(&address),
                  sizeof(address))==0);
  } else {
    sockaddr_un address{};
    address.sun_family=AF_UNIX;
    const auto name=path.string();
    assert(name.size()<sizeof(address.sun_path));
    std::copy(name.begin(),name.end(),address.sun_path);
    assert(::bind(listener.descriptor,reinterpret_cast<sockaddr*>(&address),
                  sizeof(address))==0);
  }
  assert(::listen(listener.descriptor,1)==0);
  assert(::getsockname(listener.descriptor,reinterpret_cast<sockaddr*>(&listener.address),
                       &listener.address_size)==0);
  return listener;
}

pid_t fork_quote_publisher(const QuoteListener& listener,
                           const runtime::RuntimeMessageViewV1& message) {
  const auto pid=::fork();
  assert(pid>=0);
  if (pid!=0) return pid;
  using Status=runtime::StreamMessageStatusV1;
  assert(::close(listener.descriptor)==0);
  const int client=::socket(listener.address.ss_family,SOCK_STREAM,0);
  assert(client>=0 && ::connect(client,reinterpret_cast<const sockaddr*>(&listener.address),
                                listener.address_size)==0);
  runtime::StreamMessagePortV1 peer(client);
  for (int i=0;i<3;++i) {
    assert(peer.queue_send(message)==Status::Queued);
    const auto sent=wait_for<Status>([&]() -> std::optional<Status> {
      const auto status=peer.poll_send();
      if (status==Status::Pending || status==Status::WouldBlock) return {};
      return status;
    });
    assert(sent==Status::Sent);
  }
  // Finish the send side while keeping the connected endpoint available
  // until its receiver has consumed the frames and closes its side.
  assert(::shutdown(client,SHUT_WR)==0);
  const auto closed=wait_for<Status>([&]() -> std::optional<Status> {
    const auto status=peer.poll_receive().status;
    if (status==Status::Pending || status==Status::WouldBlock) return {};
    return status;
  });
  assert(closed==Status::Closed);
  ::_exit(0);
}

strategy_sim::StrategyQuoteCompletionV1 submit_transported_quote(
    strategy_sim::StrategyQuoteEventLoopV1& strategy,
    const strategy_sim::NormalizedTopOfBookV1& quote,std::string_view delivery,
    const std::filesystem::path& socket_path) {
  using Queue=runtime::QueueStatusV1;
  std::array<std::uint8_t,strategy_sim::kQuoteMessagePayloadSizeV1> payload{};
  const auto publishable=strategy_sim::encode_quote_message_v1(333,quote,105,payload);
  assert(publishable);
  if (delivery=="bus") {
    const std::array subscriptions{runtime::MessageBusSubscriptionV1{
        quote.source.tenant,strategy_sim::kQuoteMessageKindV1,3}};
    runtime::InProcessMessageBusV1 bus(subscriptions);
    assert(bus.bind_producer()==Queue::Ok);
    assert(bus.try_publish(*publishable)==runtime::MessageBusPublishStatusV1::Published);
    assert(bus.try_publish(*publishable)==runtime::MessageBusPublishStatusV1::Published);
    assert(bus.try_publish(*publishable)==runtime::MessageBusPublishStatusV1::Published);
    return deliver_quote_and_retries(strategy,*publishable,[&](auto pump) {
      assert(bus.bind_consumer(0)==Queue::Ok);
      pump([&] {
        const auto next=bus.front(0);
        assert(next.status==Queue::Ok);
        return next.message;
      },[&] { assert(bus.discard_front(0)==Queue::Ok); });
    });
  }

  using Stream=runtime::StreamMessageStatusV1;
  const auto listener=listen_for_quotes(delivery=="tcp",socket_path);
  const auto producer=fork_quote_publisher(listener,*publishable);
  pollfd pending{listener.descriptor,POLLIN,0};
  assert(::poll(&pending,1,5000)==1 && (pending.revents&POLLIN));
  const int accepted=::accept(listener.descriptor,nullptr,nullptr);
  assert(accepted>=0 && ::close(listener.descriptor)==0);
  const auto completion=deliver_quote_and_retries(strategy,*publishable,[&](auto pump) {
    runtime::StreamMessagePortV1 incoming(accepted);
    pump([&] {
      const auto observed=wait_for<runtime::RuntimeMessageViewV1>(
          [&]() -> std::optional<runtime::RuntimeMessageViewV1> {
        const auto next=incoming.poll_receive();
        if (next.status==Stream::Pending || next.status==Stream::WouldBlock) return {};
        if (next.status!=Stream::Message)
          std::fprintf(stderr,"quote stream stopped with status %d\n",
                       static_cast<int>(next.status));
        assert(next.status==Stream::Message);
        return next.message;
      });
      assert(observed);
      return *observed;
    },[&] { assert(incoming.release_received()); });
    const auto closed=wait_for<Stream>([&]() -> std::optional<Stream> {
      const auto status=incoming.poll_receive().status;
      if (status==Stream::Pending || status==Stream::WouldBlock) return {};
      return status;
    });
    assert(closed==Stream::Closed);
  });
  int status{};
  assert(::waitpid(producer,&status,0)==producer &&
         WIFEXITED(status) && WEXITSTATUS(status)==0);
  return completion;
}
}

int main(int argc,char** argv) {
  assert(argc<=2);
  const std::string_view delivery=argc==2 ? argv[1] : "";
  assert(delivery.empty() || delivery=="bus" || delivery=="unix" || delivery=="tcp");
  char name[]="/tmp/gtrader-causal-flow-XXXXXX";
  assert(::mkdtemp(name));
  const std::filesystem::path dir(name);
  const auto ingress_path=dir/"fills.gtw";
  const auto grc1_path=dir/"commands.grc1";
  const auto outbox_path=dir/"routes.gro2";
  const auto registry_path=dir/"sources.gts";
  const auto manifest_path=dir/"sources.gtm";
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
  std::optional<execution_flow::DurableIngressSourceRegistry> registry;
  registry.emplace(
      registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
  const auto manifest=execution_flow::DurableSourceManifestV1::recover(
      manifest_path);
  auto registered=execution_flow::open_registered_sources(*registry);
  assert(manifest && registered && registered->size()==1 &&
         manifest->matches(*registry));
  const strategy_sim::QuoteSourceV1 quote_source{1,20,3,7};
  const contracts::MarketReferenceV1 market{
      {1,1,"USD",2},{2,1,"America/New_York"},
      {1,10,300,1},{7,99,1,1,2,{1,2},{1,0},{100,0}}};
  market_reference::DurableMarketReferenceV1 reference(dir/"reference.grf");
  assert(reference.publish(1,market)==
         market_reference::ReferencePublishStatusV1::Published);
  const auto reference_cut=reference.current();
  assert(reference_cut);
  const strategy_sim::StrategyIntentConfigV1 decision_config{
      quote_source,10,300,7,99,contracts::Side::Buy,100,4,99,10,10};
  const strategy_sim::NormalizedTopOfBookV1 quote{
      quote_source,1,7,99,100,101,{2,1,20241128},98,99,2,4};
  {
    strategy_sim::StrategyQuoteEventLoopV1 strategy(
        dir/"decision.gqd",decision_config,dir/"reference.grf",
        strategy_sim::DecisionJournalOpenModeV1::CreateNew,reference_cut,2);
    std::optional<strategy_sim::StrategyQuoteCompletionV1> result;
    if (delivery.empty()) {
      assert(strategy.start()==strategy_sim::StrategyQuoteStartStatusV1::Ready);
      assert(strategy.bind_producer() && strategy.bind_owner());
      assert(strategy.try_submit(quote,105)==
             runtime::PartitionSubmitStatusV1::Accepted);
      result=wait_for_quote(strategy);
    } else {
      result=submit_transported_quote(strategy,quote,delivery,dir/"quotes.sock");
    }
    assert(result &&
           result->submission_id==1 && result->quote_sequence==quote.sequence &&
           result->evaluation_time_ns==105 &&
           result->durability==strategy_sim::StrategyQuoteDurabilityV1::Recorded &&
           result->decision.intent && !strategy.stop());
  }
  strategy_sim::DurableQuoteDecisionV1 decisions(
      dir/"decision.gqd",decision_config,dir/"reference.grf",
      strategy_sim::DecisionJournalOpenModeV1::RecoverExisting);
  const auto recovered_quote=decisions.record(0);
  assert(decisions.size()==1 && recovered_quote && recovered_quote->quote==quote &&
         recovered_quote->evaluation_time_ns==105);
  const auto candidate=decisions.candidate_receipt(0);
  assert(candidate && decisions.verifies_candidate(*candidate) &&
         candidate->intent.open_quantity_lots==4);

  trading_sim::PreallocatedRiskOmsV1 state(1,2,3,3,5,1,2,1);
  assert(preload(state));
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
      1,11,candidate->intent,901,1,801};
  assert(old_gate.submit(admit_a).status==
         trading_sim::CommitGateSubmitStatusV1::TransportAccepted);
  const auto old_done=wait_for<trading_sim::CommitGatePollResultV1>([&]
      () -> std::optional<trading_sim::CommitGatePollResultV1> {
    const auto result=old_gate.poll();
    return result.status==trading_sim::CommitGatePollStatusV1::Pending ?
        std::nullopt : std::optional(result);
  });
  assert(old_done && old_done->status==
         trading_sim::CommitGatePollStatusV1::BusinessApplied &&
         old_done->cut && state.reserved_lots({1,10,99})==4);

  std::chrono::microseconds claim_time{},gateway_time{},ingress_time{},
                            causal_time{},recovery_time{};
  std::optional<execution::TradeReportV1> fill;
  {
    ems::GatewayClaimQueueV1 claims(1);
    gateway_sim::AsyncSimulatedGatewayV1 gateway(
        claims,1,nullptr,nullptr,nullptr,31);
    assert(gateway.start()==gateway_sim::AsyncGatewayStartStatusV1::Ready);
    assert(gateway.bind_response_owner() && claims.bind_producer());
    ems::DurableGrc1RouteOutboxV1 outbox(outbox_path,grc1_path);
    assert(outbox.enqueue_ready(85,*old_done->cut,*reference_cut,
        decisions,*candidate,*manifest,*registry,*registered,31)==
        ems::Gro2ReadyStatusV1::Appended);
    const auto claim_start=std::chrono::steady_clock::now();
    assert(outbox.claim_fresh(85,*old_done->cut,*reference_cut,
        decisions,*candidate,*manifest,*registry,*registered,old_gate,
        claims,31)==ems::Gro2ClaimStatusV1::Claimed);
    const auto claim_end=std::chrono::steady_clock::now();
    claim_time=std::chrono::duration_cast<std::chrono::microseconds>(
        claim_end-claim_start);
    const auto response=wait_for<gateway_sim::AsyncGatewayResponseV1>(
        [&] { return gateway.try_poll(); });
    gateway_time=std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now()-claim_end);
    assert(response && response->status==
           gateway_sim::AsyncGatewayResponseStatusV1::HandoffObserved &&
           response->plan.plan_id==85 &&
           response->plan.risk_token==old_done->cut->admission().token);
    fill=gateway_sim::SimulatedGatewayV1::fill(
        response->plan,stream,1,701,601,31,2,100);
    assert(fill && fill->quantity_lots==2 &&
           fill->envelope.correlation_id==response->plan.plan_id);
    gateway.stop();
  }
  registered.reset();
  const auto predecessor=old_gate.freeze_for_causal();
  assert(predecessor && predecessor->sequence==1);
  grc1.stop();
  const auto registry_cut=registry->capture_cut();
  assert(registry_cut);
  const std::array fill_subscriptions{runtime::MessageBusSubscriptionV1{
      stream.tenant_id,execution::kTradeReportMessageKindV1,1}};
  std::optional<runtime::InProcessMessageBusV1> fill_bus;
  if (!delivery.empty()) {
    fill_bus.emplace(fill_subscriptions);
    assert(fill_bus->bind_producer()==runtime::QueueStatusV1::Ok &&
           fill_bus->bind_consumer(0)==runtime::QueueStatusV1::Ok);
  }
  const auto submit_fill=[&](execution_projection::AsyncPartitionStorageOwnerV1& owner,
                             const execution::TradeReportV1& trade) {
    if (!fill_bus) return owner.try_submit_trade(trade);
    std::array<std::uint8_t,execution::kTradeReportMessagePayloadSizeV1> bytes{};
    const auto message=execution::encode_trade_report_message_v1(trade,stream.epoch,bytes);
    assert(message);
    assert(fill_bus->try_publish(*message)==runtime::MessageBusPublishStatusV1::Published);
    const auto incoming=fill_bus->front(0);
    assert(incoming.status==runtime::QueueStatusV1::Ok);
    const auto status=owner.try_submit_trade_message(incoming.message);
    assert(status==execution_projection::PartitionStorageSubmitStatusV1::Accepted);
    assert(fill_bus->discard_front(0)==runtime::QueueStatusV1::Ok);
    return status;
  };
  const auto manifest_file=manifest->file_identity();
  const trading_sim::Grc2SourceAuthorityV1 authority{
      manifest->generation(),manifest_file.first,manifest_file.second,
      manifest->checksum(),registry_cut->device,registry_cut->inode,
      registry_cut->byte_size,registry_cut->prefix_crc32,
      trading_sim::grc2_path_hash_v1(manifest_path),
      trading_sim::grc2_path_hash_v1(registry_path)};
  const trading_sim::Grc2JournalBindingV1 binding{
      {7,11,*fingerprint},*predecessor,
      {stream,ingress_file,0,0,0},authority};
  execution_projection::PartitionStorageConfigV1 storage_config{
      ingress_path,grc1_path,dir/"commands.grc2",dir/"anchor.gra2",
      binding,2,2,4,execution_projection::PartitionStorageOpenModeV1::CreateNew};
  execution_projection::AsyncPartitionStorageOwnerV1 storage(
      storage_config,*registry,*manifest);
  assert(storage.start()==execution_projection::PartitionStorageStartStatusV1::Ready);
  assert(storage.bind_owner());
  execution_projection::AppliedIngressProjectionV1 projection(
      state,stream,ingress_file);
  execution_projection::Grc2CommitGateV1 gate(
      state,projection,storage,binding,*predecessor);
  assert(gate.initialize()==execution_projection::Grc2GateInitStatusV1::Ready);
  const auto ingress_start=std::chrono::steady_clock::now();
  assert(submit_fill(storage,*fill)==
         execution_projection::PartitionStorageSubmitStatusV1::Accepted);
  const auto ingress_done=wait_for<
      execution_projection::PartitionStorageCompletionV1>(
          [&] { return storage.try_poll(); });
  assert(ingress_done && ingress_done->status==
         execution_projection::PartitionStorageCompletionStatusV1::IngressApplied &&
         ingress_done->ingress);
  const auto first_ingress_bytes=ingress_done->ingress->cut->prefix.byte_size;
  ingress_time=std::chrono::duration_cast<std::chrono::microseconds>(
      std::chrono::steady_clock::now()-ingress_start);
  execution_projection::OwnedIngressBridgeV1 resolved_bridge(2);
  assert(resolved_bridge.healthy());
  std::thread resolver_thread([&] {
    assert(resolved_bridge.bind_producer()==
           execution_projection::BridgeBindStatusV1::Bound);
    ems::DurableGrc1RouteOutboxV1 outbox(
        outbox_path,grc1_path,ems::Gro2WalOpenModeV1::RecoverExisting);
    assert(outbox.healthy());
    execution_projection::BackgroundIngressResolverV1 resolver(
        outbox,*manifest,*registry);
    const auto result=resolver.resolve(*ingress_done->ingress);
    assert(result.status==execution_projection::ResolveStatusV1::Resolved);
    assert(resolved_bridge.try_publish(result)==
           execution_projection::BridgePublishStatusV1::Accepted);
  });
  resolver_thread.join();
  const auto resolved=resolved_bridge.try_take();
  assert(resolved.status==execution_projection::BridgeTakeStatusV1::Taken &&
         resolved.event && resolved_bridge.pending()==0 &&
         projection.apply(*resolved.event).status==
         execution_projection::ApplyIngressStatusV1::Applied &&
         state.reserved_lots({1,10,99})==2 &&
         state.position_lots(1,10,99)==2 &&
         state.order_view(1,901)->executed==2);
  auto admit_b=admit_a;
  admit_b.risk_command_id=2;
  admit_b.oms_command_id=12;
  admit_b.intent.intent_id+=1;
  admit_b.intent.open_quantity_lots=2;
  admit_b.order_id=902;
  admit_b.reservation_id=802;
  const auto applied_cut=projection.applied_cut();
  const auto causal_start=std::chrono::steady_clock::now();
  assert(applied_cut && gate.submit(admit_b,*applied_cut).status==
         execution_projection::Grc2GateSubmitStatusV1::TransportAccepted);
  const auto causal_done=wait_for<
      execution_projection::PartitionStorageCompletionV1>(
          [&] { return storage.try_poll(); });
  assert(causal_done && causal_done->status==
         execution_projection::PartitionStorageCompletionStatusV1::CausalDurable);
  causal_time=std::chrono::duration_cast<std::chrono::microseconds>(
      std::chrono::steady_clock::now()-causal_start);
  const auto applied=gate.on_completion(*causal_done);
  assert(applied.status==
         execution_projection::Grc2GateCompletionStatusV1::BusinessApplied &&
         applied.business && applied.business->status==
             trading_sim::RiskOmsStatusV1::Applied &&
         state.reserved_lots({1,10,99})==4 &&
         state.position_lots(1,10,99)==2);
  auto later_fill=*fill;
  later_fill.envelope.event_id=702;
  later_fill.envelope.producer_sequence=2;
  later_fill.execution_id=602;
  assert(submit_fill(storage,later_fill)==
         execution_projection::PartitionStorageSubmitStatusV1::Accepted);
  const auto later_done=wait_for<
      execution_projection::PartitionStorageCompletionV1>(
          [&] { return storage.try_poll(); });
  assert(later_done && later_done->status==
         execution_projection::PartitionStorageCompletionStatusV1::IngressApplied &&
         later_done->ingress);
  execution_projection::OwnedIngressBridgeV1 later_bridge(2);
  assert(later_bridge.healthy());
  std::thread later_resolver_thread([&] {
    assert(later_bridge.bind_producer()==
           execution_projection::BridgeBindStatusV1::Bound);
    ems::DurableGrc1RouteOutboxV1 outbox(
        outbox_path,grc1_path,ems::Gro2WalOpenModeV1::RecoverExisting);
    assert(outbox.healthy());
    execution_projection::BackgroundIngressResolverV1 resolver(
        outbox,*manifest,*registry);
    const auto result=resolver.resolve(*later_done->ingress);
    assert(result.status==execution_projection::ResolveStatusV1::Resolved);
    assert(later_bridge.try_publish(result)==
           execution_projection::BridgePublishStatusV1::Accepted);
  });
  later_resolver_thread.join();
  const auto later_resolved=later_bridge.try_take();
  assert(later_resolved.status==
             execution_projection::BridgeTakeStatusV1::Taken &&
         later_resolved.event && later_bridge.pending()==0 &&
         projection.apply(*later_resolved.event).status==
         execution_projection::ApplyIngressStatusV1::Applied &&
         state.reserved_lots({1,10,99})==2 &&
         state.position_lots(1,10,99)==4 &&
         state.order_view(1,901)->executed==4);
  storage.stop();
  {
    trading_sim::AsyncRiskOmsJournalWorkerV1 legacy(
        grc1_path,{7,11,*fingerprint},2,2,4);
    assert(legacy.start()==trading_sim::Grc1WorkerStartStatusV1::Retired);
  }

  // A separate process durably classifies source sequence 3, then dies
  // before its business owner can apply that completion. The parent must
  // reconstruct the cut and quantities from disk rather than shared memory.
  storage_config.mode=
      execution_projection::PartitionStorageOpenModeV1::RecoverExisting;
  registry.reset();
  int classified_pipe[2]{};
  assert(::pipe(classified_pipe)==0);
  const auto child=::fork();
  assert(child>=0);
  if (child==0) {
    assert(::close(classified_pipe[0])==0);
    execution_flow::DurableIngressSourceRegistry child_registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto child_manifest=execution_flow::DurableSourceManifestV1::recover(
        manifest_path);
    assert(child_manifest && child_manifest->matches(child_registry));
    trading_sim::PreallocatedRiskOmsV1 child_state(1,2,3,3,5,1,2,1);
    assert(preload(child_state));
    trading_sim::AsyncRiskOmsJournalWorkerV1 child_grc1(
        grc1_path,{7,11,*fingerprint},2,2,4);
    trading_sim::CommitGateV1 child_old_gate(
        child_state,trading_sim::make_grc1_worker_port(child_grc1),7,11);
    execution_projection::AsyncPartitionStorageOwnerV1 child_storage(
        storage_config,child_registry,*child_manifest);
    execution_projection::AppliedIngressProjectionV1 child_projection(
        child_state,stream,ingress_file);
    execution_projection::Grc2CommitGateV1 child_gate(
        child_state,child_projection,child_storage,binding,*predecessor);
    execution_projection::CausalRecoveryV1 child_recovery(
        child_state,child_old_gate,child_grc1,child_storage,
        child_projection,child_gate,binding,outbox_path,child_registry,
        *child_manifest);
    assert(child_recovery.recover()==
           execution_projection::CausalRecoveryStatusV1::Ready);
    const runtime::EventEnvelopeV1 information{703,1,7,90,3,85,0,1};
    assert(child_storage.try_submit_non_economic(information)==
           execution_projection::PartitionStorageSubmitStatusV1::Accepted);
    const auto classified=wait_for<
        execution_projection::PartitionStorageCompletionV1>(
            [&] { return child_storage.try_poll(); });
    assert(classified && classified->status==
           execution_projection::PartitionStorageCompletionStatusV1::IngressNoEconomic);
    const std::uint8_t ready=0x5a;
    assert(::write(classified_pipe[1],&ready,1)==1);
    assert(::close(classified_pipe[1])==0);
    ::raise(SIGKILL);
    ::_exit(2);
  }
  assert(::close(classified_pipe[1])==0);
  struct pollfd classified_ready{classified_pipe[0],POLLIN,0};
  const auto classified_deadline=std::chrono::steady_clock::now()+
      std::chrono::seconds(10);
  int observed{};
  for (;;) {
    const auto remaining=std::chrono::duration_cast<
        std::chrono::milliseconds>(classified_deadline-
                                   std::chrono::steady_clock::now()).count();
    if (remaining<=0) break;
    observed=::poll(&classified_ready,1,static_cast<int>(remaining));
    if (observed>=0 || errno!=EINTR) break;
  }
  if (observed!=1 || !(classified_ready.revents&POLLIN)) {
    ::kill(child,SIGKILL);
    int ignored{};
    while (::waitpid(child,&ignored,0)<0 && errno==EINTR) {}
    assert(false && "child did not reach the durable classification point");
  }
  std::uint8_t ready{};
  assert(::read(classified_pipe[0],&ready,1)==1 && ready==0x5a);
  assert(::close(classified_pipe[0])==0);
  int child_status{};
  pid_t reaped{};
  do { reaped=::waitpid(child,&child_status,0); }
  while (reaped<0 && errno==EINTR);
  assert(reaped==child &&
         WIFSIGNALED(child_status) && WTERMSIG(child_status)==SIGKILL);
  registry.emplace(
      registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
  assert(registry->healthy() && manifest->matches(*registry));

  trading_sim::PreallocatedRiskOmsV1 replay_state(1,2,3,3,5,1,2,1);
  assert(preload(replay_state));
  trading_sim::AsyncRiskOmsJournalWorkerV1 replay_grc1(
      grc1_path,{7,11,*fingerprint},2,2,4);
  trading_sim::CommitGateV1 replay_old_gate(
      replay_state,trading_sim::make_grc1_worker_port(replay_grc1),7,11);
  execution_projection::AsyncPartitionStorageOwnerV1 replay_storage(
      storage_config,*registry,*manifest);
  execution_projection::AppliedIngressProjectionV1 replay_projection(
      replay_state,stream,ingress_file);
  execution_projection::Grc2CommitGateV1 replay_gate(
      replay_state,replay_projection,replay_storage,binding,*predecessor);
  execution_projection::CausalRecoveryV1 recovery(
      replay_state,replay_old_gate,replay_grc1,replay_storage,
      replay_projection,replay_gate,binding,outbox_path,*registry,*manifest);
  const auto recovery_start=std::chrono::steady_clock::now();
  assert(recovery.recover()==execution_projection::CausalRecoveryStatusV1::Ready &&
         replay_state.reserved_lots({1,10,99})==2 &&
         replay_state.position_lots(1,10,99)==4 &&
         replay_state.order_view(1,901)->executed==4 &&
         replay_state.hold_view(1,802)->lots==2 &&
         replay_projection.applied_cut() &&
         replay_projection.applied_cut()->source.prefix.sequence==3);
  recovery_time=std::chrono::duration_cast<std::chrono::microseconds>(
      std::chrono::steady_clock::now()-recovery_start);
  assert(replay_gate.submit(admit_b,*replay_projection.applied_cut()).status==
         execution_projection::Grc2GateSubmitStatusV1::Replay);
  assert(submit_fill(replay_storage,*fill)==
         execution_projection::PartitionStorageSubmitStatusV1::Accepted);
  const auto duplicate=wait_for<
      execution_projection::PartitionStorageCompletionV1>(
          [&] { return replay_storage.try_poll(); });
  assert(duplicate && duplicate->status==
         execution_projection::PartitionStorageCompletionStatusV1::IngressReplay &&
         replay_state.position_lots(1,10,99)==4);
  std::printf("claim_us=%lld gateway_after_claim_us=%lld "
              "ingress_receipt_us=%lld causal_receipt_us=%lld "
              "recovery_us=%lld\n",
      static_cast<long long>(claim_time.count()),
      static_cast<long long>(gateway_time.count()),
      static_cast<long long>(ingress_time.count()),
      static_cast<long long>(causal_time.count()),
      static_cast<long long>(recovery_time.count()));
  replay_storage.stop();
  std::filesystem::resize_file(ingress_path,first_ingress_bytes);
  trading_sim::PreallocatedRiskOmsV1 truncated_state(1,2,3,3,5,1,2,1);
  assert(preload(truncated_state));
  trading_sim::AsyncRiskOmsJournalWorkerV1 truncated_grc1(
      grc1_path,{7,11,*fingerprint},2,2,4);
  trading_sim::CommitGateV1 truncated_old_gate(
      truncated_state,trading_sim::make_grc1_worker_port(truncated_grc1),7,11);
  execution_projection::AsyncPartitionStorageOwnerV1 truncated_storage(
      storage_config,*registry,*manifest);
  execution_projection::AppliedIngressProjectionV1 truncated_projection(
      truncated_state,stream,ingress_file);
  execution_projection::Grc2CommitGateV1 truncated_gate(
      truncated_state,truncated_projection,truncated_storage,binding,
      *predecessor);
  execution_projection::CausalRecoveryV1 truncated_recovery(
      truncated_state,truncated_old_gate,truncated_grc1,truncated_storage,
      truncated_projection,truncated_gate,binding,outbox_path,*registry,*manifest);
  assert(truncated_recovery.recover()!=
         execution_projection::CausalRecoveryStatusV1::Ready);
  assert(!truncated_state.healthy() && !truncated_storage.owner_ready() &&
         !truncated_projection.applied_cut());
  std::filesystem::remove_all(dir);
}
