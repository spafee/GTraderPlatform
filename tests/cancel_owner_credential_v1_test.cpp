#include <gtrader/execution_projection/owned_ingress_bridge_v1.hpp>
#include <gtrader/execution_flow/source_manifest.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fcntl.h>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unistd.h>

int main() {
  using namespace gtrader;
  std::string directory="/tmp/gtrader-cancel-owner-credential-XXXXXX";
  assert(::mkdtemp(directory.data()));
  const auto root=std::filesystem::path(directory);
  const auto wal=root/"ingress.gtw";
  const auto registry_path=root/"sources.gts";
  const auto manifest_path=root/"sources.gtm";
  const execution::IngressStreamV1 stream{1,94,11,46};
  const contracts::ExternalCancelConfirmedV1 cancel{
      {901,1,11,94,1,301,1001,1},7,5001,8001,41,
      10,1001,1,1101,99,contracts::Side::Buy,4};
  execution::IngressFileIdentityV1 file{};
  execution::AsyncIngressCompletionV1 cancel_completion{};
  execution::AsyncIngressCompletionV1 next_completion{};
  {
    execution::ExecutionIngressJournal journal(wal,stream);
    execution_flow::DurableIngressSourceRegistry registry(registry_path);
    assert(journal.healthy() && registry.healthy());
    file=*journal.file_identity();
    assert(registry.register_source(journal));
    assert(execution_flow::DurableSourceManifestV1::publish(
        manifest_path,1,registry,{stream}));
  }
  execution_flow::DurableIngressSourceRegistry registry(
      registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
  const auto manifest=execution_flow::DurableSourceManifestV1::recover(
      manifest_path);
  assert(registry.healthy() && manifest && manifest->matches(registry));

  execution::AsyncIngressWorkerHooksV1 worker_hooks;
  worker_hooks.verify_cancel_convergence=[](
      const contracts::ExternalCancelConfirmedV1& fact,
      const execution::AsyncIngressSourceCutV1& source) {
    return fact.valid() && source.prefix.sequence==
        fact.envelope.producer_sequence;
  };
  execution::AsyncIngressWorkerV1 ingress_worker(
      wal,stream,file,2,2,4,worker_hooks);
  assert(ingress_worker.start()==execution::AsyncIngressStartStatusV1::Ready);
  assert(ingress_worker.bind_owner());
  const auto poll_completion=[&] {
    const auto deadline=std::chrono::steady_clock::now()+
        std::chrono::seconds(5);
    std::optional<execution::AsyncIngressCompletionV1> result;
    while (!(result=ingress_worker.try_poll()) &&
           std::chrono::steady_clock::now()<deadline)
      std::this_thread::yield();
    assert(result);
    return *result;
  };
  assert(ingress_worker.try_submit_cancel(cancel)==
         execution::AsyncIngressSubmitStatusV1::TransportAccepted);
  cancel_completion=poll_completion();
  assert(cancel_completion.status==
             execution::AsyncIngressCompletionStatusV1::CancelConverged &&
         cancel_completion.cancel && *cancel_completion.cancel==cancel &&
         cancel_completion.cut && cancel_completion.cut->prefix.sequence==1);
  const runtime::EventEnvelopeV1 info{902,1,11,94,2,0,0,1};
  assert(ingress_worker.try_submit_non_economic(info)==
         execution::AsyncIngressSubmitStatusV1::TransportAccepted);
  next_completion=poll_completion();
  assert(next_completion.status==
             execution::AsyncIngressCompletionStatusV1::ClassifiedNoEconomic &&
         next_completion.cut && next_completion.cut->prefix.sequence==2);
  ingress_worker.stop();

  {
    execution::AsyncIngressWorkerV1 fail_closed(
        wal,stream,file,2,2,4,{});
    assert(fail_closed.start()==
           execution::AsyncIngressStartStatusV1::UnsupportedSource);
  }
  {
    execution::AsyncIngressWorkerHooksV1 recovered_hooks;
    recovered_hooks.verify_recovered_cancel=[&](
        const contracts::ExternalCancelConfirmedV1& fact,
        const execution::AsyncIngressSourceCutV1& source) {
      return fact==cancel && source.prefix.sequence==1 &&
          source.file.device!=0 && source.file.inode!=0;
    };
    execution::AsyncIngressWorkerV1 recovered(
        wal,stream,file,2,2,4,recovered_hooks);
    assert(recovered.start()==execution::AsyncIngressStartStatusV1::Ready);
    const auto events=recovered.recovered();
    assert(events.size()==2 && events[0].cancel &&
           *events[0].cancel==cancel && !events[1].cancel &&
           events[1].report.envelope.producer_sequence==2);
    const auto cut=recovered.recovered_cut();
    assert(cut && cut->prefix.sequence==2);
    recovered.stop();
  }

  trading_sim::PreallocatedRiskOmsV1 state(1,1,1,1,2,1,1,1);
  assert(state.preload_limit({1,10,99},4));
  assert(state.preload_order(
      {1,1001,1,10,7,99,4,contracts::Side::Buy}));
  assert(state.seal());
  const trading_sim::RiskOmsCommandV1 command{
      1,11,{100,1,10,3,7,99,contracts::Side::Buy,100,4,0},
      1001,1,1101};
  assert(state.apply(state.prepare(command)).status==
         trading_sim::RiskOmsStatusV1::Applied);
  auto stale_cancel=cancel;
  stale_cancel.cancelled_lots=3;
  assert(state.apply_external_cancel_credential(stale_cancel)==
         trading_sim::CancelApplyStatusV1::StaleResidual);
  const auto unchanged_hold=state.hold_view(1,1101);
  const auto unchanged_order=state.order_view(1,1001);
  assert(unchanged_hold && !unchanged_hold->cancel_pending &&
         !unchanged_hold->cancel_confirmed && unchanged_order &&
         unchanged_order->external==4 && unchanged_order->cancelled==0);
  execution_projection::AppliedIngressProjectionV1 projection(
      state,stream,file);
  execution_projection::OwnedIngressBridgeV1 bridge(2);
  assert(bridge.healthy());
  assert(bridge.bind_authority(projection)==
         execution_projection::BridgeBindStatusV1::Bound);
  std::optional<execution_projection::ResolvedIngressEventV1> resolved_cancel;
  std::optional<execution_projection::ResolvedIngressEventV1> resolved_next;
  std::atomic<bool> queue_full_seen{},allow_retry{};
  std::thread producer([&] {
    assert(bridge.bind_producer()==
           execution_projection::BridgeBindStatusV1::Bound);
    execution_projection::BackgroundIngressResolverV1 no_cancel_authority(
        *manifest,registry);
    assert(no_cancel_authority.resolve(cancel_completion).status==
           execution_projection::ResolveStatusV1::Unavailable);

    execution_projection::BackgroundIngressResolverV1 resolver(
        *manifest,registry,
        [&](const contracts::ExternalCancelConfirmedV1& fact,
            const execution::AsyncIngressSourceCutV1& source) {
          return fact==cancel && source.stream.epoch==stream.epoch &&
              source.file.device==file.device &&
              source.file.inode==file.inode &&
              source.prefix.sequence==1;
        });
    auto cancel_result=resolver.resolve(cancel_completion);
    assert(cancel_result.status==
           execution_projection::ResolveStatusV1::Resolved &&
           cancel_result.event);
    resolved_cancel=*cancel_result.event;
    assert(bridge.try_publish(cancel_result)==
           execution_projection::BridgePublishStatusV1::Accepted);

    auto next_result=resolver.resolve(next_completion);
    assert(next_result.status==execution_projection::ResolveStatusV1::Resolved &&
           next_result.event);
    resolved_next=*next_result.event;
    assert(bridge.try_publish(next_result)==
           execution_projection::BridgePublishStatusV1::Accepted);
    assert(bridge.try_publish(next_result)==
           execution_projection::BridgePublishStatusV1::Full);
    queue_full_seen.store(true,std::memory_order_release);
    while (!allow_retry.load(std::memory_order_acquire))
      std::this_thread::yield();
    assert(bridge.try_publish(next_result)==
           execution_projection::BridgePublishStatusV1::Accepted);
    assert(bridge.finish_producing());
  });
  const auto queue_deadline=std::chrono::steady_clock::now()+
      std::chrono::seconds(5);
  while (!queue_full_seen.load(std::memory_order_acquire) &&
         std::chrono::steady_clock::now()<queue_deadline)
    std::this_thread::yield();
  assert(queue_full_seen.load(std::memory_order_acquire));

  const auto before=state.reserved_lots({1,10,99});
  assert(before && *before==4);
  const auto* trace_window=std::getenv("GTRADER_SPSC_TRACE_WINDOW");
  const bool trace_cancel=trace_window &&
      std::string_view(trace_window)=="cancel_owner_apply";
  if (trace_cancel) {
    constexpr char begin[]="GTRADER_SPSC_BEGIN:cancel_owner_apply\n";
    assert(::write(STDERR_FILENO,begin,sizeof begin-1)==
           static_cast<ssize_t>(sizeof begin-1));
  }
  {
    runtime::HotPathIoScopeV1 guard;
    const auto taken=bridge.try_take();
    assert(taken.status==execution_projection::BridgeTakeStatusV1::Taken &&
           taken.event);
    if (trace_cancel && std::getenv("GTRADER_SPSC_TRACE_INJECT_IO")) {
      const int descriptor=::open("/dev/null",O_RDONLY);
      if (descriptor>=0) ::close(descriptor);
    }
    const auto applied=projection.apply(*taken.event,taken.authority_generation);
    assert(applied.status==execution_projection::ApplyIngressStatusV1::Applied &&
           applied.cut && applied.cut->source.prefix.sequence==1);
  }
  allow_retry.store(true,std::memory_order_release);
  producer.join();
  if (trace_cancel) {
    constexpr char end[]="GTRADER_SPSC_END:cancel_owner_apply\n";
    assert(::write(STDERR_FILENO,end,sizeof end-1)==
           static_cast<ssize_t>(sizeof end-1));
  }
  const auto after_cancel=state.reserved_lots({1,10,99});
  assert(after_cancel && *after_cancel==4);
  const auto hold=state.hold_view(1,1101);
  assert(hold && hold->cancel_confirmed && hold->cancelled_lots==4);
  const auto order=state.order_view(1,1001);
  assert(order && order->external==0 && order->cancelled==4);
  assert(resolved_cancel && projection.apply(*resolved_cancel).status==
         execution_projection::ApplyIngressStatusV1::Replay);

  const auto next=bridge.try_take();
  assert(next.status==execution_projection::BridgeTakeStatusV1::Taken &&
         next.event);
  const auto applied_next=projection.apply(
      *next.event,next.authority_generation);
  assert(applied_next.status==
         execution_projection::ApplyIngressStatusV1::ClassifiedNoEconomic &&
         applied_next.cut && applied_next.cut->source.prefix.sequence==2);
  assert(resolved_next);
  const auto duplicate_next=bridge.try_take();
  assert(duplicate_next.status==
             execution_projection::BridgeTakeStatusV1::Taken &&
         duplicate_next.event);
  assert(projection.apply(*duplicate_next.event,
             duplicate_next.authority_generation).status==
         execution_projection::ApplyIngressStatusV1::Replay);
  assert(bridge.pending()==0 && bridge.drained());

  trading_sim::PreallocatedRiskOmsV1 revoked_state(1,1,1,1,2,1,1,1);
  assert(revoked_state.preload_limit({1,10,99},4));
  assert(revoked_state.preload_order(
      {1,1001,1,10,7,99,4,contracts::Side::Buy}));
  assert(revoked_state.seal());
  assert(revoked_state.apply(revoked_state.prepare(command)).status==
         trading_sim::RiskOmsStatusV1::Applied);
  execution_projection::AppliedIngressProjectionV1 revoked_projection(
      revoked_state,stream,file);
  execution_projection::OwnedIngressBridgeV1 revoked_bridge(2);
  assert(revoked_bridge.healthy() &&
         revoked_bridge.bind_authority(revoked_projection)==
             execution_projection::BridgeBindStatusV1::Bound);
  std::thread revoked_producer([&] {
    assert(revoked_bridge.bind_producer()==
           execution_projection::BridgeBindStatusV1::Bound);
    execution_projection::BackgroundIngressResolverV1 resolver(
        *manifest,registry,
        [&](const contracts::ExternalCancelConfirmedV1& fact,
            const execution::AsyncIngressSourceCutV1& source) {
          return fact==cancel && source.stream.epoch==stream.epoch &&
              source.file.device==file.device &&
              source.file.inode==file.inode && source.prefix.sequence==1;
        });
    const auto result=resolver.resolve(cancel_completion);
    assert(result.status==execution_projection::ResolveStatusV1::Resolved &&
           result.event);
    assert(revoked_bridge.try_publish(result)==
           execution_projection::BridgePublishStatusV1::Accepted);
    assert(revoked_bridge.finish_producing());
  });
  revoked_producer.join();
  const auto stale_credential=revoked_bridge.try_take();
  assert(stale_credential.status==
             execution_projection::BridgeTakeStatusV1::Taken &&
         stale_credential.event &&
         stale_credential.authority_generation==
             revoked_projection.authority_generation());
  assert(revoked_projection.revoke_authority(
      {stream,file,stale_credential.authority_generation}));
  assert(revoked_projection.apply(*stale_credential.event,
             stale_credential.authority_generation).status==
         execution_projection::ApplyIngressStatusV1::RevokedCredential);
  const auto revoked_hold=revoked_state.hold_view(1,1101);
  const auto revoked_order=revoked_state.order_view(1,1001);
  assert(revoked_hold && !revoked_hold->cancel_pending &&
         !revoked_hold->cancel_confirmed && revoked_order &&
         revoked_order->external==4 && revoked_order->cancelled==0);
  std::filesystem::remove_all(root);
}
