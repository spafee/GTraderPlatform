#include <gtrader/execution_projection/grc2_commit_gate_v1.hpp>
#include <gtrader/execution_projection/causal_recovery_v1.hpp>
#include <gtrader/trading_sim/commit_gate_v1.hpp>
#include <gtrader/ems/gro2_wal_v1.hpp>
#include "durable_risk_trace_marker.hpp"

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fcntl.h>
#include <thread>
#include <type_traits>
#include <unistd.h>

using namespace gtrader;

static_assert(!std::is_default_constructible_v<
    execution_projection::Grc2RoutePermitV1>);
static_assert(!std::is_constructible_v<
    execution_projection::Grc2RoutePermitV1,
    trading_sim::Grc2JournalAckV1,risk::AdmissionV1,
    oms::ReservationView>);

namespace {
std::uint32_t crc32(const trading_sim::Grc2FrameV1& bytes) {
  std::uint32_t value=0xffffffffU;
  for (const auto byte:bytes) {
    value^=byte;
    for (int bit=0;bit<8;++bit)
      value=(value>>1U)^((value&1U)?0xedb88320U:0U);
  }
  return ~value;
}
std::optional<execution_projection::PartitionStorageCompletionV1>
wait_completion(execution_projection::AsyncPartitionStorageOwnerV1& storage) {
  const auto deadline=std::chrono::steady_clock::now()+
      std::chrono::seconds(5);
  std::optional<execution_projection::PartitionStorageCompletionV1> result;
  while (!result && std::chrono::steady_clock::now()<deadline) {
    result=storage.try_poll();
    if (!result) std::this_thread::yield();
  }
  return result;
}
}

int main() {
  char name[]="/tmp/gtrader-grc2-gate-XXXXXX";
  assert(::mkdtemp(name));
  const std::filesystem::path dir(name);
  trading_sim::PreallocatedRiskOmsV1 state(1,1,3,3,5,601,2,1);
  assert(state.preload_limit({1,10,40},2));
  assert(state.preload_order(
      {1,401,1,10,30,40,4,contracts::Side::Buy}));
  assert(state.seal());
  const auto fingerprint=state.preload_fingerprint(7,11);
  assert(fingerprint);
  const auto grc1_path=dir/"old.grc1";
  trading_sim::AsyncRiskOmsJournalWorkerV1 grc1(
      grc1_path,{7,11,*fingerprint},2,2,4);
  assert(grc1.start()==trading_sim::Grc1WorkerStartStatusV1::Ready);
  assert(grc1.bind_owner());
  trading_sim::CommitGateV1 old_gate(
      state,trading_sim::make_grc1_worker_port(grc1),7,11);
  assert(old_gate.initialize()==trading_sim::CommitGateInitStatusV1::Ready);
  const auto predecessor=old_gate.freeze_for_causal();
  assert(predecessor && !predecessor->sequence);
  grc1.stop();

  const execution::IngressStreamV1 stream{1,90,70,42};
  const auto ingress_path=dir/"fills.gtw";
  const auto registry_path=dir/"sources.gts";
  const auto manifest_path=dir/"sources.gtm";
  execution::IngressFileIdentityV1 ingress_file{};
  {
    execution::ExecutionIngressJournal journal(ingress_path,stream);
    execution_flow::DurableIngressSourceRegistry registry(registry_path);
    assert(journal.healthy());
    ingress_file=*journal.file_identity();
    assert(registry.register_source(journal));
    assert(execution_flow::DurableSourceManifestV1::publish(
        manifest_path,1,registry,{stream}));
  }
  execution_flow::DurableIngressSourceRegistry registry(
      registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
  const auto manifest=execution_flow::DurableSourceManifestV1::recover(
      manifest_path);
  assert(manifest && manifest->matches(registry));
  const auto manifest_file=manifest->file_identity();
  const auto registry_cut=registry.capture_cut();
  assert(registry_cut);
  const trading_sim::Grc2SourceAuthorityV1 authority{
      manifest->generation(),manifest_file.first,manifest_file.second,
      manifest->checksum(),registry_cut->device,registry_cut->inode,
      registry_cut->byte_size,registry_cut->prefix_crc32,
      trading_sim::grc2_path_hash_v1(manifest_path),
      trading_sim::grc2_path_hash_v1(registry_path)};
  const trading_sim::Grc2JournalBindingV1 binding{
      {7,11,*fingerprint},*predecessor,
      {stream,ingress_file,0,0,0},authority};
  std::atomic<bool> paused{false};
  std::atomic<bool> pause_observed{false};
  execution_projection::PartitionStorageConfigV1 config{
      ingress_path,grc1_path,dir/"new.grc2",dir/"anchor.gra2",binding,
      1,2,4,execution_projection::PartitionStorageOpenModeV1::CreateNew};
  config.hooks.pause_before_pop=&paused;
  config.hooks.pause_observed=&pause_observed;
  execution_projection::AsyncPartitionStorageOwnerV1 storage(
      config,registry,*manifest);
  assert(storage.start()==
         execution_projection::PartitionStorageStartStatusV1::Ready);
  assert(storage.bind_owner());
  execution_projection::AppliedIngressProjectionV1 projection(
      state,stream,ingress_file);
  execution_projection::Grc2CommitGateV1 gate(
      state,projection,storage,binding,*predecessor);
  assert(gate.initialize()==
         execution_projection::Grc2GateInitStatusV1::Ready);
  const trading_sim::RiskOmsCommandV1 command{
      101,201,{301,1,10,20,30,40,contracts::Side::Buy,100,2,0},
      401,1,501};
  std::atomic<execution_projection::Grc2GateSubmitStatusV1> wrong_thread{};
  std::thread outsider([&] {
    wrong_thread.store(gate.submit(command,std::nullopt).status);
  });
  outsider.join();
  assert(wrong_thread.load()==
         execution_projection::Grc2GateSubmitStatusV1::WrongThread);
  std::atomic<execution_projection::Grc2PositionQueryStatusV1>
      wrong_query_thread{};
  std::thread query_outsider([&] {
    wrong_query_thread.store(gate.query_position({1,10,40}).status);
  });
  query_outsider.join();
  assert(wrong_query_thread.load()==
         execution_projection::Grc2PositionQueryStatusV1::WrongThread);
  execution_projection::AppliedIngressCutV1 forged{};
  assert(gate.submit(command,forged).status==
         execution_projection::Grc2GateSubmitStatusV1::StaleCut);
  assert(gate.submit(command,std::nullopt).status==
         execution_projection::Grc2GateSubmitStatusV1::TransportAccepted);
  assert(state.reserved_lots({1,10,40})==0);
  assert(gate.submit(command,std::nullopt).status==
         execution_projection::Grc2GateSubmitStatusV1::Busy);
  execution_projection::PartitionStorageCompletionV1 invented{};
  invented.kind=
      execution_projection::PartitionStorageRequestKindV1::CausalCommand;
  invented.request_id=command.risk_command_id;
  invented.status=
      execution_projection::PartitionStorageCompletionStatusV1::CausalStaleCut;
  const auto unpolled=gate.on_completion(invented);
  assert(unpolled.status==
         execution_projection::Grc2GateCompletionStatusV1::Ignored &&
         !unpolled.route_permit && gate.pending());
  const trading_sim::Grc2RecordV1 forged_record{
      binding.identity,1,binding.predecessor,binding.ingress_genesis,
      binding.source_authority,command,trading_sim::RiskOmsStatusV1::Ready,
      601};
  const auto forged_frame=trading_sim::encode_grc2(forged_record);
  assert(forged_frame);
  std::uint32_t frame_crc{};
  for (std::size_t at=372;at<376;++at)
    frame_crc=(frame_crc<<8U)|(*forged_frame)[at];
  invented.status=
      execution_projection::PartitionStorageCompletionStatusV1::CausalDurable;
  invented.causal_ack=trading_sim::Grc2JournalAckV1{
      forged_record,forged_frame->size(),1,1,frame_crc,crc32(*forged_frame)};
  const auto forged_completion=gate.on_completion(invented);
  assert(forged_completion.status==
         execution_projection::Grc2GateCompletionStatusV1::Ignored &&
         !forged_completion.route_permit && gate.pending() &&
         state.reserved_lots({1,10,40})==0);
  std::optional<execution_projection::PartitionStorageCompletionV1> done;
  const auto deadline=std::chrono::steady_clock::now()+
      std::chrono::seconds(5);
  while (!done && std::chrono::steady_clock::now()<deadline) {
    done=storage.try_poll();
    if (!done) std::this_thread::yield();
  }
  assert(done);
  std::atomic<execution_projection::Grc2GateCompletionStatusV1>
      wrong_completion_thread{};
  std::thread wrong_completion([&] {
    wrong_completion_thread.store(gate.on_completion(*done).status);
  });
  wrong_completion.join();
  assert(wrong_completion_thread.load()==
         execution_projection::Grc2GateCompletionStatusV1::WrongThread &&
         gate.pending());
  auto altered_completion=*done;
  assert(altered_completion.causal_ack);
  altered_completion.causal_ack->frame_crc^=1;
  const auto altered_result=gate.on_completion(altered_completion);
  assert(altered_result.status==
         execution_projection::Grc2GateCompletionStatusV1::Ignored &&
         !altered_result.route_permit && gate.pending());
  const auto applied=gate.on_completion(*done);
  assert(applied.status==
         execution_projection::Grc2GateCompletionStatusV1::BusinessApplied);
  assert(applied.business &&
         applied.business->status==trading_sim::RiskOmsStatusV1::Applied &&
         applied.business->admission &&
         applied.business->admission->token==601 &&
         state.reserved_lots({1,10,40})==2);
  assert(applied.ack && applied.route_permit);
  assert(applied.route_permit->ack().byte_cut==applied.ack->byte_cut);
  assert(applied.route_permit->ack().record.sequence==1);
  assert(applied.route_permit->ack().prefix_crc==applied.ack->prefix_crc);
  assert(applied.route_permit->ack().device==applied.ack->device);
  assert(applied.route_permit->ack().inode==applied.ack->inode);
  assert(applied.route_permit->admission().token==601);
  assert(applied.route_permit->admission().command_id==
         command.risk_command_id);
  assert(applied.route_permit->admission().intent.intent_id==
         command.intent.intent_id);
  assert(applied.route_permit->hold().order==401);
  assert(applied.route_permit->hold().revision==command.order_revision);
  assert(applied.route_permit->hold().lots==
         command.intent.open_quantity_lots);
  const auto replay=gate.submit(command,std::nullopt);
  assert(replay.status==execution_projection::Grc2GateSubmitStatusV1::Replay &&
         replay.business &&
         replay.business->status==trading_sim::RiskOmsStatusV1::Applied &&
         replay.business->admission &&
         replay.business->admission->token==601 && !replay.replay_reservation);
  auto changed=command;
  changed.intent.open_quantity_lots=1;
  assert(gate.submit(changed,std::nullopt).status==
         execution_projection::Grc2GateSubmitStatusV1::Unrecordable);
  auto next=command;
  next.risk_command_id=102;
  next.oms_command_id=202;
  next.intent.intent_id=302;
  next.intent.open_quantity_lots=1;
  next.reservation_id=502;
  {
    ems::Gro2WalV1 wal(dir/"routes.gro2");
    assert(wal.healthy());
    ems::Gro2RecordV1 ready{};
    ready.version=2;
    for (auto& field:ready.fields) field=1;
    ready.fields[0]=85; ready.fields[1]=301;
    ready.fields[2]=1; ready.fields[3]=10;
    ready.fields[4]=401; ready.fields[5]=1;
    ready.fields[6]=501; ready.fields[7]=30;
    ready.fields[8]=40; ready.fields[9]=2;
    ready.fields[10]=601; ready.fields[11]=1;
    ready.fields[12]=100;
    ready.fields[34]=manifest->generation();
    ready.fields[35]=manifest_file.first;
    ready.fields[36]=manifest_file.second;
    ready.fields[37]=registry_cut->device;
    ready.fields[38]=registry_cut->inode;
    ready.fields[39]=registry_cut->byte_size;
    ready.fields[40]=registry_cut->prefix_crc32;
    ready.fields[44]=trading_sim::grc2_path_hash_v1(manifest_path);
    ready.fields[45]=trading_sim::grc2_path_hash_v1(registry_path);
    ready.fields[46]=31;
    ready.fields[47]=0;
    assert(wal.append_ready(ready)==ems::Gro2ReadyStatusV1::Appended);
    assert(wal.append_unknown(85)==ems::Gro2UnknownStatusV1::Appended);
  }
  execution::TradeReportV1 fill{};
  fill.envelope={701,1,70,90,1,85,0,1};
  fill.execution_id=601;
  fill.order_id=401;
  fill.order_revision=1;
  fill.account_id=10;
  fill.venue_session_id=31;
  fill.venue_id=30;
  fill.instrument_id=40;
  fill.side=contracts::Side::Buy;
  fill.quantity_lots=2;
  fill.price_ticks=100;
  paused.store(true,std::memory_order_release);
  const auto pause_deadline=std::chrono::steady_clock::now()+
      std::chrono::seconds(5);
  while (!pause_observed.load(std::memory_order_acquire) &&
         std::chrono::steady_clock::now()<pause_deadline)
    std::this_thread::yield();
  assert(pause_observed.load(std::memory_order_acquire));
  assert(storage.try_submit_trade(fill)==
         execution_projection::PartitionStorageSubmitStatusV1::Accepted);
  assert(gate.submit(next,std::nullopt).status==
         execution_projection::Grc2GateSubmitStatusV1::Backpressure);
  assert(!gate.pending() && state.reserved_lots({1,10,40})==2);
  paused.store(false,std::memory_order_release);
  done.reset();
  while (!done && std::chrono::steady_clock::now()<deadline) {
    done=storage.try_poll();
    if (!done) std::this_thread::yield();
  }
  assert(done && done->status==
         execution_projection::PartitionStorageCompletionStatusV1::IngressApplied &&
         done->ingress);
  const auto ignored=gate.on_completion(*done);
  assert(ignored.status==
         execution_projection::Grc2GateCompletionStatusV1::Ignored &&
         !ignored.route_permit);
  // The source is now ahead of the business owner. Its old genesis cut
  // cannot admit a new command, even though the command is recordable.
  assert(gate.submit(next,std::nullopt).status==
         execution_projection::Grc2GateSubmitStatusV1::TransportAccepted);
  std::optional<execution_projection::PartitionStorageCompletionV1> stale;
  const auto stale_deadline=std::chrono::steady_clock::now()+
      std::chrono::seconds(5);
  while (!stale && std::chrono::steady_clock::now()<stale_deadline) {
    stale=storage.try_poll();
    if (!stale) std::this_thread::yield();
  }
  assert(stale && stale->status==
         execution_projection::PartitionStorageCompletionStatusV1::CausalStaleCut);
  const auto retry=gate.on_completion(*stale);
  assert(retry.status==
         execution_projection::Grc2GateCompletionStatusV1::RetryCut &&
         !retry.route_permit);
  assert(state.reserved_lots({1,10,40})==2);
  std::optional<execution_projection::ResolvedIngressEventV1> resolved;
  std::thread resolver_thread([&] {
    ems::DurableGrc1RouteOutboxV1 outbox(
        dir/"routes.gro2",grc1_path,
        ems::Gro2WalOpenModeV1::RecoverExisting);
    assert(outbox.healthy());
    execution_projection::BackgroundIngressResolverV1 resolver(
        outbox,*manifest,registry);
    const auto result=resolver.resolve(*done->ingress);
    assert(result.status==execution_projection::ResolveStatusV1::Resolved);
    resolved=result.event;
  });
  resolver_thread.join();
  assert(resolved);
  const auto applied_source=projection.apply(*resolved);
  assert(applied_source.status==
         execution_projection::ApplyIngressStatusV1::Applied &&
         applied_source.cut);
  assert(state.reserved_lots({1,10,40})==0 &&
         state.position_lots(1,10,40)==2);
  trace_durable_risk_owner_window("correction_query",true);
  const auto live_position=gate.query_position({1,10,40},applied_source.cut);
  if (std::getenv("GTRADER_TRACE_INJECT_RISK_IO")) {
    const int injected=::open("/dev/null",O_RDONLY|O_CLOEXEC);
    assert(injected>=0 && ::close(injected)==0);
  }
  trace_durable_risk_owner_window("correction_query",false);
  assert(live_position.status==
             execution_projection::Grc2PositionQueryStatusV1::Available &&
         live_position.snapshot &&
         live_position.snapshot->position_lots==2 &&
         live_position.snapshot->scope==
             execution_projection::Grc2PositionSnapshotScopeV1::
                 SingleIngressGrc2Prefix &&
         live_position.snapshot->applied_ingress_cut.source.prefix.sequence==1 &&
         live_position.snapshot->grc2_sequence==1);
  const auto unknown_position=gate.query_position(
      {1,10,999},applied_source.cut);
  assert(unknown_position.status==
             execution_projection::Grc2PositionQueryStatusV1::UnknownPosition &&
         !unknown_position.snapshot);
  assert(gate.submit(next,std::nullopt).status==
         execution_projection::Grc2GateSubmitStatusV1::StaleCut);
  assert(gate.submit(next,*applied_source.cut).status==
         execution_projection::Grc2GateSubmitStatusV1::TransportAccepted);
  assert(gate.query_position({1,10,40},applied_source.cut).status==
         execution_projection::Grc2PositionQueryStatusV1::Pending);
  done.reset();
  const auto final_deadline=std::chrono::steady_clock::now()+
      std::chrono::seconds(5);
  while (!done && std::chrono::steady_clock::now()<final_deadline) {
    done=storage.try_poll();
    if (!done) std::this_thread::yield();
  }
  assert(done && done->causal_ack &&
         done->causal_ack->record.ingress.sequence==1);
  const auto rejected=gate.on_completion(*done);
  assert(rejected.status==
         execution_projection::Grc2GateCompletionStatusV1::BusinessApplied &&
         rejected.business &&
         rejected.business->status==trading_sim::RiskOmsStatusV1::Applied &&
         rejected.business->admission &&
         rejected.business->admission->token==602 &&
         state.reserved_lots({1,10,40})==1);
  assert(rejected.route_permit &&
         rejected.route_permit->ack().record.ingress.sequence==1);
  const auto rejected_replay=gate.submit(next,*applied_source.cut);
  assert(rejected_replay.status==
         execution_projection::Grc2GateSubmitStatusV1::Replay &&
         rejected_replay.business &&
         rejected_replay.business->status==
             trading_sim::RiskOmsStatusV1::Applied);
  const runtime::EventEnvelopeV1 information{702,1,70,90,2,85,0,1};
  assert(storage.try_submit_non_economic(information)==
         execution_projection::PartitionStorageSubmitStatusV1::Accepted);
  done.reset();
  const auto info_deadline=std::chrono::steady_clock::now()+
      std::chrono::seconds(5);
  while (!done && std::chrono::steady_clock::now()<info_deadline) {
    done=storage.try_poll();
    if (!done) std::this_thread::yield();
  }
  assert(done && done->status==
         execution_projection::PartitionStorageCompletionStatusV1::IngressNoEconomic &&
         done->ingress);
  std::optional<execution_projection::ResolvedIngressEventV1> info_resolved;
  std::thread info_thread([&] {
    execution_projection::BackgroundIngressResolverV1 resolver(
        *manifest,registry);
    const auto result=resolver.resolve(*done->ingress);
    assert(result.status==execution_projection::ResolveStatusV1::Resolved);
    info_resolved=result.event;
  });
  info_thread.join();
  assert(info_resolved);
  const auto latest_source=projection.apply(*info_resolved);
  assert(latest_source.status==
         execution_projection::ApplyIngressStatusV1::ClassifiedNoEconomic &&
         latest_source.cut && latest_source.cut->source.prefix.sequence==2 &&
         state.reserved_lots({1,10,40})==1);
  assert(storage.try_submit_trade(fill)==
         execution_projection::PartitionStorageSubmitStatusV1::Accepted);
  const auto duplicate=wait_completion(storage);
  assert(duplicate && duplicate->status==
         execution_projection::PartitionStorageCompletionStatusV1::IngressReplay &&
         duplicate->ingress &&
         duplicate->ingress->result.status==
             execution::IngressAppendStatus::Replay &&
         state.position_lots(1,10,40)==2 &&
         state.reserved_lots({1,10,40})==1);
  // Lose the next owner ACK after its GRC2 frame reaches storage. The
  // volatile state must remain at the last observed ACK, and restart must
  // require interleaved recovery before accepting any fresh command.
  auto lost=next;
  lost.risk_command_id=103;
  lost.oms_command_id=203;
  lost.intent.intent_id=303;
  lost.reservation_id=503;
  assert(gate.submit(lost,*latest_source.cut).status==
         execution_projection::Grc2GateSubmitStatusV1::TransportAccepted);
  const auto lost_deadline=std::chrono::steady_clock::now()+
      std::chrono::seconds(5);
  while (std::filesystem::file_size(config.grc2_path)<
             3*trading_sim::Grc2FrameV1{}.size() &&
         std::chrono::steady_clock::now()<lost_deadline)
    std::this_thread::yield();
  assert(std::filesystem::file_size(config.grc2_path)==
         3*trading_sim::Grc2FrameV1{}.size());
  storage.stop();
  assert(gate.pending() && state.reserved_lots({1,10,40})==1);
  bool lost_unresolved=false;
  for (const auto& entry:storage.unresolved())
    if (entry.kind==
            execution_projection::PartitionStorageRequestKindV1::CausalCommand &&
        entry.request_id==lost.risk_command_id)
      lost_unresolved=true;
  assert(lost_unresolved);
  config.mode=execution_projection::PartitionStorageOpenModeV1::RecoverExisting;
  execution_projection::AsyncPartitionStorageOwnerV1 recovery(
      config,registry,*manifest);
  assert(recovery.start()==
         execution_projection::PartitionStorageStartStatusV1::RecoveryRequired);
  assert(recovery.recovered_grc2().size()==3 &&
         recovery.recovered_ingress().size()==2 && !recovery.bind_owner());
  recovery.stop();
  for (int restart=0;restart<2;++restart) {
    trading_sim::PreallocatedRiskOmsV1 replay_state(1,1,3,3,5,601,2,1);
    assert(replay_state.preload_limit({1,10,40},2));
    assert(replay_state.preload_order(
        {1,401,1,10,30,40,4,contracts::Side::Buy}));
    assert(replay_state.seal());
    trading_sim::AsyncRiskOmsJournalWorkerV1 replay_grc1(
        grc1_path,{7,11,*fingerprint},2,2,4);
    trading_sim::CommitGateV1 replay_old_gate(
        replay_state,trading_sim::make_grc1_worker_port(replay_grc1),7,11);
    execution_projection::AsyncPartitionStorageOwnerV1 recovered_storage(
        config,registry,*manifest);
    execution_projection::AppliedIngressProjectionV1 replay_projection(
        replay_state,stream,ingress_file);
    execution_projection::Grc2CommitGateV1 replay_gate(
        replay_state,replay_projection,recovered_storage,binding,*predecessor);
    execution_projection::CausalRecoveryV1 recovery_runner(
        replay_state,replay_old_gate,replay_grc1,recovered_storage,
        replay_projection,replay_gate,binding,dir/"routes.gro2",
        registry,*manifest);
    assert(recovery_runner.recover()==
           execution_projection::CausalRecoveryStatusV1::Ready);
    assert(recovered_storage.owner_ready() &&
           replay_state.reserved_lots({1,10,40})==2 &&
           replay_state.position_lots(1,10,40)==2 &&
           replay_projection.applied_cut() &&
           replay_projection.applied_cut()->source.prefix.sequence==2);
    const auto observed=*replay_projection.applied_cut();
    const auto observed_replay=replay_gate.submit(lost,observed);
    assert(observed_replay.status==
               execution_projection::Grc2GateSubmitStatusV1::Replay &&
           observed_replay.replay_reservation &&
           observed_replay.replay_reservation->reservation_id==lost.reservation_id &&
           observed_replay.replay_reservation->hold.lots==lost.intent.open_quantity_lots);
    const auto position_snapshot=replay_gate.query_position(
        {1,10,40},replay_projection.applied_cut());
    assert(position_snapshot.status==
               execution_projection::Grc2PositionQueryStatusV1::Available &&
           position_snapshot.snapshot &&
           position_snapshot.snapshot->position_lots==2 &&
           position_snapshot.snapshot->applied_ingress_cut.source.prefix.sequence==2 &&
           position_snapshot.snapshot->grc2_sequence==(restart==0 ? 3 : 4) &&
           position_snapshot.snapshot->predecessor==*predecessor);
    auto stale_source_cut=replay_projection.applied_cut();
    assert(stale_source_cut);
    ++stale_source_cut->source.prefix.sequence;
    assert(replay_gate.query_position({1,10,40},stale_source_cut).status==
           execution_projection::Grc2PositionQueryStatusV1::StaleCut);
    assert(replay_gate.query_position({1,10,999},stale_source_cut).status==
           execution_projection::Grc2PositionQueryStatusV1::StaleCut);
    if (restart==0) {
      auto fresh=lost;
      fresh.risk_command_id=104;
      fresh.oms_command_id=204;
      fresh.intent.intent_id=304;
      fresh.reservation_id=504;
      assert(replay_gate.submit(fresh,*replay_projection.applied_cut()).status==
             execution_projection::Grc2GateSubmitStatusV1::TransportAccepted);
      const auto completion=wait_completion(recovered_storage);
      assert(completion && completion->status==
             execution_projection::PartitionStorageCompletionStatusV1::CausalDurable);
      const auto result=replay_gate.on_completion(*completion);
      assert(result.status==
             execution_projection::Grc2GateCompletionStatusV1::BusinessApplied &&
             result.business &&
             result.business->status==
                 trading_sim::RiskOmsStatusV1::LimitExceeded &&
             !result.route_permit &&
             replay_state.reserved_lots({1,10,40})==2);
    }
    execution::ExecutionCorrectionV2 owner_only_reverse{};
    owner_only_reverse.source_event_id=703;
    owner_only_reverse.tenant_id=1;
    owner_only_reverse.venue_id=30;
    owner_only_reverse.producer_id=91;
    owner_only_reverse.source_epoch=42;
    owner_only_reverse.producer_sequence=1;
    owner_only_reverse.correction_id=902;
    owner_only_reverse.target_source_event_id=701;
    owner_only_reverse.target={1,30,31,601};
    owner_only_reverse.predecessor_revision=0;
    owner_only_reverse.revision=1;
    owner_only_reverse.kind=execution::CorrectionKindV2::Reverse;
    owner_only_reverse.source_key={1,91,71,42,703};
    owner_only_reverse.target_source_key={1,90,70,42,701};
    assert(replay_state.apply_correction(
        replay_state.prepare_correction(owner_only_reverse))==
        trading_sim::CorrectionApplyStatusV1::Applied);
    if (restart==0)
      trace_durable_risk_owner_window("correction_query_unbound",true);
    const auto unbound_correction_position=replay_gate.query_position(
        {1,10,40},replay_projection.applied_cut());
    if (restart==0 && std::getenv("GTRADER_TRACE_INJECT_RISK_IO")) {
      const int injected=::open("/dev/null",O_RDONLY|O_CLOEXEC);
      assert(injected>=0 && ::close(injected)==0);
    }
    if (restart==0)
      trace_durable_risk_owner_window("correction_query_unbound",false);
    assert(unbound_correction_position.status==
               execution_projection::Grc2PositionQueryStatusV1::SourceUnavailable &&
           !unbound_correction_position.snapshot);
    const auto correction_replay=replay_gate.submit(lost,observed);
    assert(correction_replay.status==
               execution_projection::Grc2GateSubmitStatusV1::Replay &&
           correction_replay.business && correction_replay.business->hold &&
           correction_replay.business->hold->lots==lost.intent.open_quantity_lots &&
           !correction_replay.replay_reservation);
    recovered_storage.stop();
  }
  auto wrong_binding=binding;
  wrong_binding.predecessor.sequence=1;
  wrong_binding.predecessor.byte_size=
      trading_sim::Grc1FrameV1{}.size();
  wrong_binding.predecessor.prefix_crc32=1;
  trading_sim::PreallocatedRiskOmsV1 wrong_state(1,1,3,3,5,601,2,1);
  assert(wrong_state.preload_limit({1,10,40},2));
  assert(wrong_state.preload_order(
      {1,401,1,10,30,40,4,contracts::Side::Buy}));
  assert(wrong_state.seal());
  trading_sim::AsyncRiskOmsJournalWorkerV1 wrong_grc1(
      grc1_path,{7,11,*fingerprint},2,2,4);
  trading_sim::CommitGateV1 wrong_old_gate(
      wrong_state,trading_sim::make_grc1_worker_port(wrong_grc1),7,11);
  auto wrong_config=config;
  wrong_config.binding=wrong_binding;
  execution_projection::AsyncPartitionStorageOwnerV1 wrong_storage(
      wrong_config,registry,*manifest);
  execution_projection::AppliedIngressProjectionV1 wrong_projection(
      wrong_state,stream,ingress_file);
  execution_projection::Grc2CommitGateV1 wrong_gate(
      wrong_state,wrong_projection,wrong_storage,wrong_binding,
      wrong_binding.predecessor);
  execution_projection::CausalRecoveryV1 wrong_recovery(
      wrong_state,wrong_old_gate,wrong_grc1,wrong_storage,
      wrong_projection,wrong_gate,wrong_binding,dir/"routes.gro2",
      registry,*manifest);
  assert(wrong_recovery.recover()==
         execution_projection::CausalRecoveryStatusV1::PredecessorMismatch);
  assert(!wrong_storage.owner_ready() && !wrong_projection.applied_cut() &&
         !wrong_state.healthy());
  const auto attempt_current_source=[&] {
    trading_sim::PreallocatedRiskOmsV1 fresh(1,1,3,3,5,601,2,1);
    assert(fresh.preload_limit({1,10,40},2));
    assert(fresh.preload_order(
        {1,401,1,10,30,40,4,contracts::Side::Buy}));
    assert(fresh.seal());
    trading_sim::AsyncRiskOmsJournalWorkerV1 old(
        grc1_path,{7,11,*fingerprint},2,2,4);
    trading_sim::CommitGateV1 old_gate(
        fresh,trading_sim::make_grc1_worker_port(old),7,11);
    execution_projection::AsyncPartitionStorageOwnerV1 current(
        config,registry,*manifest);
    execution_projection::AppliedIngressProjectionV1 projected(
        fresh,stream,ingress_file);
    execution_projection::Grc2CommitGateV1 current_gate(
        fresh,projected,current,binding,*predecessor);
    execution_projection::CausalRecoveryV1 runner(
        fresh,old_gate,old,current,projected,current_gate,binding,
        dir/"routes.gro2",registry,*manifest);
    const auto status=runner.recover();
    if (status==execution_projection::CausalRecoveryStatusV1::Ready)
      assert(current.owner_ready() && projected.applied_cut());
    else assert(!current.owner_ready() && !projected.applied_cut() &&
                !fresh.healthy());
    current.stop();
    return status;
  };
  const auto original_ingress_size=std::filesystem::file_size(ingress_path);
  assert(original_ingress_size>1);
  {
    execution::ExecutionIngressJournal ingress(
        ingress_path,stream,{},execution::IngressOpenMode::RecoverExisting,
        ingress_file);
    assert(ingress.healthy());
    execution::ExecutionCorrectionV2 correction{
        703,1,30,90,42,3,900,701,{1,30,31,601},0,1,
        execution::CorrectionKindV2::Reverse};
    correction.source_key={1,90,70,42,703};
    correction.target_source_key={1,90,70,42,701};
    const auto committed=ingress.commit_raw_correction(correction);
    assert(committed.status==
           execution::IngressAppendStatus::DurableCommitted &&
           committed.ack==execution::AckLevel::DurableCommitted &&
           ingress.last_durable_sequence()==3 &&
           ingress.last_classified_sequence()==2);
  }
  assert(attempt_current_source()==
         execution_projection::CausalRecoveryStatusV1::SourceUnavailable);
  std::filesystem::resize_file(ingress_path,original_ingress_size);
  assert(attempt_current_source()==
         execution_projection::CausalRecoveryStatusV1::Ready);
  std::filesystem::resize_file(ingress_path,original_ingress_size-1);
  trading_sim::PreallocatedRiskOmsV1 torn_state(1,1,3,3,5,601,2,1);
  assert(torn_state.preload_limit({1,10,40},2));
  assert(torn_state.preload_order(
      {1,401,1,10,30,40,4,contracts::Side::Buy}));
  assert(torn_state.seal());
  trading_sim::AsyncRiskOmsJournalWorkerV1 torn_grc1(
      grc1_path,{7,11,*fingerprint},2,2,4);
  trading_sim::CommitGateV1 torn_old_gate(
      torn_state,trading_sim::make_grc1_worker_port(torn_grc1),7,11);
  execution_projection::AsyncPartitionStorageOwnerV1 torn_storage(
      config,registry,*manifest);
  execution_projection::AppliedIngressProjectionV1 torn_projection(
      torn_state,stream,ingress_file);
  execution_projection::Grc2CommitGateV1 torn_gate(
      torn_state,torn_projection,torn_storage,binding,*predecessor);
  execution_projection::CausalRecoveryV1 torn_recovery(
      torn_state,torn_old_gate,torn_grc1,torn_storage,
      torn_projection,torn_gate,binding,dir/"routes.gro2",
      registry,*manifest);
  const auto torn_status=torn_recovery.recover();
  assert(torn_status==
         execution_projection::CausalRecoveryStatusV1::SourceUnavailable);
  assert(!torn_storage.owner_ready() && !torn_projection.applied_cut() &&
         !torn_state.healthy());
  std::filesystem::rename(ingress_path,dir/"torn-fills.gtw");
  {
    execution::ExecutionIngressJournal replacement(ingress_path,stream);
    assert(replacement.healthy());
  }
  trading_sim::PreallocatedRiskOmsV1 swapped_state(1,1,3,3,5,601,2,1);
  assert(swapped_state.preload_limit({1,10,40},2));
  assert(swapped_state.preload_order(
      {1,401,1,10,30,40,4,contracts::Side::Buy}));
  assert(swapped_state.seal());
  trading_sim::AsyncRiskOmsJournalWorkerV1 swapped_grc1(
      grc1_path,{7,11,*fingerprint},2,2,4);
  trading_sim::CommitGateV1 swapped_old_gate(
      swapped_state,trading_sim::make_grc1_worker_port(swapped_grc1),7,11);
  execution_projection::AsyncPartitionStorageOwnerV1 swapped_storage(
      config,registry,*manifest);
  execution_projection::AppliedIngressProjectionV1 swapped_projection(
      swapped_state,stream,ingress_file);
  execution_projection::Grc2CommitGateV1 swapped_gate(
      swapped_state,swapped_projection,swapped_storage,binding,*predecessor);
  execution_projection::CausalRecoveryV1 swapped_recovery(
      swapped_state,swapped_old_gate,swapped_grc1,swapped_storage,
      swapped_projection,swapped_gate,binding,dir/"routes.gro2",
      registry,*manifest);
  assert(swapped_recovery.recover()==
         execution_projection::CausalRecoveryStatusV1::SourceUnavailable);
  assert(!swapped_storage.owner_ready() && !swapped_projection.applied_cut() &&
         !swapped_state.healthy());
  std::filesystem::remove_all(dir);
}
