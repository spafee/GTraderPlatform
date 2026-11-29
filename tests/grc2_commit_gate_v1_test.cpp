#include <gtrader/execution_projection/grc2_commit_gate_v1.hpp>
#include <gtrader/trading_sim/commit_gate_v1.hpp>
#include <gtrader/ems/gro2_wal_v1.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <thread>
#include <unistd.h>

using namespace gtrader;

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
  execution_projection::AppliedIngressCutV1 forged{};
  assert(gate.submit(command,forged).status==
         execution_projection::Grc2GateSubmitStatusV1::StaleCut);
  assert(gate.submit(command,std::nullopt).status==
         execution_projection::Grc2GateSubmitStatusV1::TransportAccepted);
  assert(state.reserved_lots({1,10,40})==0);
  assert(gate.submit(command,std::nullopt).status==
         execution_projection::Grc2GateSubmitStatusV1::Busy);
  std::optional<execution_projection::PartitionStorageCompletionV1> done;
  const auto deadline=std::chrono::steady_clock::now()+
      std::chrono::seconds(5);
  while (!done && std::chrono::steady_clock::now()<deadline) {
    done=storage.try_poll();
    if (!done) std::this_thread::yield();
  }
  assert(done);
  const auto applied=gate.on_completion(*done);
  assert(applied.status==
         execution_projection::Grc2GateCompletionStatusV1::BusinessApplied);
  assert(applied.business &&
         applied.business->status==trading_sim::RiskOmsStatusV1::Applied &&
         applied.business->admission &&
         applied.business->admission->token==601 &&
         state.reserved_lots({1,10,40})==2);
  const auto replay=gate.submit(command,std::nullopt);
  assert(replay.status==execution_projection::Grc2GateSubmitStatusV1::Replay &&
         replay.business &&
         replay.business->status==trading_sim::RiskOmsStatusV1::Applied &&
         replay.business->admission &&
         replay.business->admission->token==601);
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
  assert(gate.on_completion(*done).status==
         execution_projection::Grc2GateCompletionStatusV1::Ignored);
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
  assert(gate.on_completion(*stale).status==
         execution_projection::Grc2GateCompletionStatusV1::RetryCut);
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
  assert(gate.submit(next,std::nullopt).status==
         execution_projection::Grc2GateSubmitStatusV1::StaleCut);
  assert(gate.submit(next,*applied_source.cut).status==
         execution_projection::Grc2GateSubmitStatusV1::TransportAccepted);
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
  const auto rejected_replay=gate.submit(next,*applied_source.cut);
  assert(rejected_replay.status==
         execution_projection::Grc2GateSubmitStatusV1::Replay &&
         rejected_replay.business &&
         rejected_replay.business->status==
             trading_sim::RiskOmsStatusV1::Applied);
  // Lose the next owner ACK after its GRC2 frame reaches storage. The
  // volatile state must remain at the last observed ACK, and restart must
  // require interleaved recovery before accepting any fresh command.
  auto lost=next;
  lost.risk_command_id=103;
  lost.oms_command_id=203;
  lost.intent.intent_id=303;
  lost.reservation_id=503;
  assert(gate.submit(lost,*applied_source.cut).status==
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
  assert(recovery.recovered_grc2().size()==3 && !recovery.bind_owner());
  recovery.stop();
  std::filesystem::remove_all(dir);
}
