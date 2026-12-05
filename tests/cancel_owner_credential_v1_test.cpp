#include <gtrader/execution_projection/owned_ingress_bridge_v1.hpp>
#include <gtrader/execution_projection/durable_cancel_verifier_factory_v1.hpp>
#include <gtrader/execution_flow/source_manifest.hpp>
#include <gtrader/oms/durable_reservation_ledger.hpp>
#include <gtrader/risk/durable_quantity_risk_ledger_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include "durable_risk_trace_window.hpp"

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fcntl.h>
#include <memory>
#include <optional>
#include <vector>
#include <string>
#include <string_view>
#include <thread>
#include <unistd.h>

int main(int argc,char** argv) {
  using namespace gtrader;
  const auto mode=argc==2 ? std::string_view(argv[1]) : std::string_view{};
  const bool resume=mode=="--durable-resume";
  const bool unauthorized=mode=="--unauthorized";
  const bool wrong_order_scope=mode=="--wrong-order-scope";
  const bool durable=mode=="--durable" || resume || unauthorized || wrong_order_scope;
  assert(durable || argc==1);
  const bool trace_durable=mode=="--durable" && std::getenv("GTRADER_TRACE_DURABLE_RISK");
  std::string directory="/tmp/gtrader-cancel-owner-credential-XXXXXX";
  assert(::mkdtemp(directory.data()));
  const auto root=std::filesystem::path(directory);
  const auto wal=root/"ingress.gtw";
  const auto registry_path=root/"sources.gts";
  const auto manifest_path=root/"sources.gtm";
  const auto risk_path=root/"cancel.grk";
  const auto oms_path=root/"cancel.omj";
  const trading_sim::RiskOmsCommandV1 command{
      1,11,{100,1,10,3,7,99,contracts::Side::Buy,100,4,0},
      1001,1,1101};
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

  if (durable) {
    execution::ExecutionIngressJournal journal(wal,stream,{},
        execution::IngressOpenMode::RecoverExisting,file);
    risk::DurableQuantityRiskLedgerV1 risk(
        risk_path,*manifest,registry,risk::RiskJournalOpenModeV1::CreateIfMissing,
        std::vector<const execution::ExecutionIngressJournal*>{&journal});
    oms::DurableReservationLedger oms(oms_path);
    assert(journal.healthy() && risk.healthy() && oms.healthy() &&
           risk.set_limit({1,10,99},4));
    const auto admission=risk.admit(command.risk_command_id,command.intent);
    assert(admission.admission && admission.admission->token==1 &&
           risk.bind_route(1,command.order_id,command.order_revision,command.reservation_id));
    const std::uint64_t oms_instrument=wrong_order_scope ? 98 : 99;
    assert(oms.add({1,command.order_id,1,10,7,oms_instrument,4,contracts::Side::Buy})==
               oms::Status::Ok &&
           oms.reserve_external(command.oms_command_id,1,command.order_id,1,
                                command.reservation_id,4)==oms::Status::Ok &&
           oms.request_cancel_external(cancel.cancel_request_id,1,command.reservation_id)==oms::Status::Ok);
    if (resume) {
      assert(journal.append_cancel_confirmed(cancel).ack==execution::AckLevel::BusinessApplied);
      assert(risk.register_cancel(1,13,cancel,oms,journal));
      assert(oms.confirm_cancel_external_v2(13,cancel)==oms::Status::Ok);
    }
  }

  const auto exact_source=[&](
      const contracts::ExternalCancelConfirmedV1& fact,
      const execution::AsyncIngressSourceCutV1& source) {
    return fact==cancel && source.stream.epoch==stream.epoch &&
        source.file.device==file.device && source.file.inode==file.inode &&
        source.prefix.sequence==1;
  };
  const auto open_cancel_verifier=[&](execution::ExecutionIngressJournal& journal,
      bool reconcile) -> execution::AsyncIngressCancelVerifierV1 {
    auto risk=std::make_shared<risk::DurableQuantityRiskLedgerV1>(
        risk_path,*manifest,registry,risk::RiskJournalOpenModeV1::RecoverExisting,
        std::vector<const execution::ExecutionIngressJournal*>{&journal});
    auto oms=std::make_shared<oms::DurableReservationLedger>(
        oms_path,oms::DurableReservationOpenMode::RecoverExisting);
    if (!risk->healthy() || !oms->healthy()) return {};
    return [risk=std::move(risk),oms=std::move(oms),&journal,&exact_source,reconcile](
        const contracts::ExternalCancelConfirmedV1& fact,
        const execution::AsyncIngressSourceCutV1& cut) {
      if (!exact_source(fact,cut)) return false;
      const auto has_binding=[&] {
        const auto binding=risk->verified_cancel_binding(
            fact,*oms,journal,cut.stream,cut.file,cut.prefix);
        return binding && binding->token==1 && binding->oms_command_id==13;
      };
      if (has_binding()) return true;
      if (!reconcile || !risk->register_cancel(1,13,fact,*oms,journal)) return false;
      const auto confirmed=oms->confirm_cancel_external_v2(13,fact);
      if (confirmed!=oms::Status::Ok && confirmed!=oms::Status::Replay) return false;
      const auto transferred=risk->transfer_cancel(1,fact,journal);
      return (transferred==risk::CancelStatusV1::Applied ||
              transferred==risk::CancelStatusV1::Replay) && has_binding();
    };
  };
  execution::AsyncIngressWorkerHooksV1 worker_hooks;
  if (durable) {
    auto authorized=cancel;
    if (unauthorized) ++authorized.cancel_ack_id;
    worker_hooks.make_cancel_verifier=
        execution_projection::make_durable_cancel_verifier_factory_v1(
            *manifest,registry,risk_path,oms_path,{{authorized,stream.epoch,1,13}});
  } else {
    worker_hooks.verify_cancel_convergence=exact_source;
  }
  execution::AsyncIngressWorkerV1 ingress_worker(
      wal,stream,file,2,2,4,worker_hooks);
  const auto oms_before_start=durable ? std::filesystem::file_size(oms_path) : 0;
  assert(ingress_worker.start()==execution::AsyncIngressStartStatusV1::Ready);
  assert(ingress_worker.bind_owner());
  if (resume) {
    assert(std::filesystem::file_size(oms_path)==oms_before_start);
    assert(ingress_worker.recovered().size()==1 &&
           ingress_worker.recovered().front().cancel==cancel &&
           ingress_worker.recovered_cut()->prefix.sequence==1);
  }
  const auto risk_size=durable ? std::filesystem::file_size(risk_path) : 0;
  const auto oms_size=durable ? std::filesystem::file_size(oms_path) : 0;
  const auto poll_completion=[&](bool yield=true) {
    const auto deadline=std::chrono::steady_clock::now()+
        std::chrono::seconds(5);
    std::optional<execution::AsyncIngressCompletionV1> result;
    while (!(result=ingress_worker.try_poll()) &&
           std::chrono::steady_clock::now()<deadline)
      if (yield) std::this_thread::yield();
    assert(result);
    return *result;
  };
  RiskOwnerLatencySample enqueue;
  cancel_completion=trace_risk_owner(trace_durable,"live_cancel_submit",[&] {
    assert(enqueue.measure([&] { return ingress_worker.try_submit_cancel(cancel); })==
           execution::AsyncIngressSubmitStatusV1::TransportAccepted);
    return poll_completion(!trace_durable && !measure_risk_owner_latency());
  },true);
  enqueue.report("live_cancel_enqueue");
  if (unauthorized || wrong_order_scope) {
    assert(cancel_completion.status==execution::AsyncIngressCompletionStatusV1::Unavailable &&
           ingress_worker.faulted());
    ingress_worker.stop();
    assert(std::filesystem::file_size(risk_path)==risk_size &&
           std::filesystem::file_size(oms_path)==oms_size);
    std::filesystem::remove_all(root);
    return 0;
  }
  if (resume)
    assert(std::filesystem::file_size(risk_path)==risk_size &&
           std::filesystem::file_size(oms_path)==oms_size);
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
  if (durable) {
    execution::ExecutionIngressJournal journal(wal,stream,{},
        execution::IngressOpenMode::RecoverExisting,file);
    risk::DurableQuantityRiskLedgerV1 risk(
        risk_path,*manifest,registry,risk::RiskJournalOpenModeV1::RecoverExisting,
        {&journal});
    oms::DurableReservationLedger oms(
        oms_path,oms::DurableReservationOpenMode::RecoverExisting);
    const auto cut=journal.validated_classified_prefix_cut(1);
    assert(cut && risk.verified_cancel_binding(cancel,oms,journal,stream,file,*cut));
  }

  if (durable) {
    auto different=cancel;
    ++different.cancel_ack_id;
    execution::AsyncIngressWorkerHooksV1 mismatched_hooks;
    mismatched_hooks.make_cancel_verifier=
        execution_projection::make_durable_cancel_verifier_factory_v1(
            *manifest,registry,risk_path,oms_path,{{different,stream.epoch,1,13}});
    execution::AsyncIngressWorkerV1 mismatched(
        wal,stream,file,2,2,4,mismatched_hooks);
    assert(mismatched.start()!=execution::AsyncIngressStartStatusV1::Ready);
  }

  {
    execution::AsyncIngressWorkerV1 fail_closed(
        wal,stream,file,2,2,4,{});
    assert(fail_closed.start()==
           execution::AsyncIngressStartStatusV1::UnsupportedSource);
  }
  {
    execution::AsyncIngressWorkerHooksV1 recovered_hooks;
    if (durable) {
      recovered_hooks.make_cancel_verifier=[&](execution::ExecutionIngressJournal& journal) {
        return open_cancel_verifier(journal,false);
      };
    } else {
      recovered_hooks.verify_recovered_cancel=exact_source;
    }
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
  const auto issuer_verifier=[&](std::optional<execution::ExecutionIngressJournal>& source)
      -> execution::AsyncIngressCancelVerifierV1 {
    if (!durable) return exact_source;
    source.emplace(wal,stream,std::function<int(int)>{},
                   execution::IngressOpenMode::RecoverExisting,file);
    assert(source->healthy());
    return open_cancel_verifier(*source,false);
  };
  std::thread producer([&] {
    assert(bridge.bind_producer()==
           execution_projection::BridgeBindStatusV1::Bound);
    execution_projection::BackgroundIngressResolverV1 no_cancel_authority(
        *manifest,registry);
    assert(no_cancel_authority.resolve(cancel_completion).status==
           execution_projection::ResolveStatusV1::Unavailable);

    std::optional<execution::ExecutionIngressJournal> source;
    auto verifier=issuer_verifier(source);
    assert(verifier);
    execution_projection::BackgroundIngressResolverV1 resolver(
        *manifest,registry,std::move(verifier));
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
  const auto cancel_applied=trace_risk_owner(trace_durable,"live_cancel_apply",[&] {
    runtime::HotPathIoScopeV1 guard;
    const auto taken=bridge.try_take();
    assert(taken.status==execution_projection::BridgeTakeStatusV1::Taken &&
           taken.event);
    if (trace_cancel && std::getenv("GTRADER_SPSC_TRACE_INJECT_IO")) {
      const int descriptor=::open("/dev/null",O_RDONLY);
      if (descriptor>=0) ::close(descriptor);
    }
    return projection.apply(*taken.event,taken.authority_generation);
  });
  assert(cancel_applied.status==execution_projection::ApplyIngressStatusV1::Applied &&
         cancel_applied.cut && cancel_applied.cut->source.prefix.sequence==1);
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
    std::optional<execution::ExecutionIngressJournal> source;
    auto verifier=issuer_verifier(source);
    assert(verifier);
    execution_projection::BackgroundIngressResolverV1 resolver(
        *manifest,registry,std::move(verifier));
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
