#include <gtrader/execution_projection/partition_storage_owner_v1.hpp>
#include <gtrader/execution_projection/grc2_commit_gate_v1.hpp>
#include <gtrader/execution_flow/source_manifest.hpp>
#include <gtrader/gateway_sim/async_simulated_gateway_v1.hpp>
#include <gtrader/market_reference/durable_market_reference_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>
#include <gtrader/strategy_sim/durable_quote_decision_v1.hpp>
#include <gtrader/trading_sim/async_risk_oms_journal_v1.hpp>
#include <gtrader/trading_sim/commit_gate_v1.hpp>
#include <gtrader/trading_sim/grc2_source_witness_v1.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fcntl.h>
#include <new>
#include <semaphore>
#include <thread>
#include <unistd.h>

#include "observed_pread.hpp"

using namespace gtrader;
namespace {
thread_local bool count_allocation{};
thread_local std::size_t allocation_count{};
// The factory runs once on the storage thread. These fixtures never submit
// cancels. Arm the probe only while the request and completion rings are idle.
void observe_worker(execution_projection::PartitionStorageConfigV1& config,
                    ObservedRead& scan) {
  config.make_recovered_cancel_verifier=[&scan](execution::ExecutionIngressJournal&) {
    observed_read=&scan;
    return [](const auto&,const auto&) { return false; };
  };
}
trading_sim::Grc2SourceAuthorityV1 authority(
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry) {
  const auto manifest_file=manifest.file_identity();
  const auto cut=registry.capture_cut();
  assert(cut);
  return {manifest.generation(),manifest_file.first,manifest_file.second,
          manifest.checksum(),cut->device,cut->inode,cut->byte_size,
          cut->prefix_crc32,
          trading_sim::grc2_path_hash_v1(manifest.path()),
          trading_sim::grc2_path_hash_v1(registry.path())};
}
trading_sim::Grc2RecordV1 record(
    const trading_sim::Grc2JournalBindingV1& bound) {
  trading_sim::Grc2RecordV1 value{};
  value.identity=bound.identity;
  value.sequence=1;
  value.predecessor=bound.predecessor;
  value.ingress=bound.ingress_genesis;
  value.source_authority=bound.source_authority;
  value.command.risk_command_id=101;
  value.command.oms_command_id=201;
  value.command.intent={301,1,10,20,30,40,
                        contracts::Side::Buy,100,2,0};
  value.command.order_id=401;
  value.command.order_revision=1;
  value.command.reservation_id=501;
  value.prepared_status=trading_sim::RiskOmsStatusV1::Ready;
  value.prospective_token=601;
  return value;
}

// Stop the actual storage worker between writing Unknown and its fsync.
// Only the owner can release it, so waiting for storage on the owner would
// trip the watchdog even if the filesystem happened to be fast.
struct BlockedUnknown {
  const std::thread::id owner=std::this_thread::get_id();
  std::binary_semaphore entered{0},resume{0};
  static ssize_t write_frame(void* context,int fd,const void* data,std::size_t size) noexcept {
    auto& self=*static_cast<BlockedUnknown*>(context);
    assert(std::this_thread::get_id()!=self.owner && !runtime::HotPathIoScopeV1::active());
    const auto written=::write(fd,data,size);
    if (written==static_cast<ssize_t>(size) && size==ems::Gro2FrameV1{}.size()) {
      const auto frame=ems::decode_gro2({static_cast<const std::uint8_t*>(data),size});
      assert(frame);
      if (frame->kind==ems::Gro2KindV1::Unknown) {
        self.entered.release();
        assert(self.resume.try_acquire_for(std::chrono::seconds(5)));
      }
    }
    return written;
  }
};

void verify_blocked_unknown(const std::filesystem::path& dir) {
  using namespace execution_projection;
  using Submit=PartitionStorageSubmitStatusV1;
  using Done=PartitionStorageCompletionStatusV1;
  constexpr std::uint64_t plan=86,session=31;
  assert(std::filesystem::create_directory(dir));
  const execution::IngressStreamV1 stream{1,90,7,42};
  execution::IngressFileIdentityV1 file{};
  execution_flow::DurableIngressSourceRegistry registry(dir/"sources.gts");
  {
    execution::ExecutionIngressJournal ingress(dir/"fills.gtw",stream);
    assert(ingress.healthy() && registry.register_source(ingress));
    file=*ingress.file_identity();
    assert(execution_flow::DurableSourceManifestV1::publish(
        dir/"sources.gtm",1,registry,{stream}));
  }
  const auto manifest=execution_flow::DurableSourceManifestV1::recover(dir/"sources.gtm");
  assert(manifest && manifest->matches(registry));
  trading_sim::PreallocatedRiskOmsV1 state(1,1,3,3,5,601,2,1);
  assert(state.preload_limit({1,10,99},4) &&
         state.preload_order({1,902,1,10,7,99,8,contracts::Side::Buy}) && state.seal());
  const auto fingerprint=state.preload_fingerprint(7,11);
  assert(fingerprint);
  trading_sim::AsyncRiskOmsJournalWorkerV1 old(dir/"old.grc1",{7,11,*fingerprint},2,2,4);
  assert(old.start()==trading_sim::Grc1WorkerStartStatusV1::Ready && old.bind_owner());
  trading_sim::CommitGateV1 prior(state,trading_sim::make_grc1_worker_port(old),7,11);
  assert(prior.initialize()==trading_sim::CommitGateInitStatusV1::Ready);
  const auto frozen=prior.freeze_for_causal();
  assert(frozen);
  old.stop();
  const trading_sim::Grc2JournalBindingV1 binding{
      {7,11,*fingerprint},*frozen,{stream,file,0,0,0},authority(*manifest,registry)};
  PartitionStorageConfigV1 config{
      dir/"fills.gtw",dir/"old.grc1",dir/"new.grc2",dir/"anchor.gra2",binding,1,2,4};
  ems::GatewayClaimQueueV1 claims(1);
  trading_sim::RiskOmsCommandV1 command{};
  {
    const strategy_sim::QuoteSourceV1 feed{1,20,3,7};
    const strategy_sim::StrategyIntentConfigV1 strategy{
        feed,10,300,7,99,contracts::Side::Buy,100,4,99,10,10};
    const contracts::MarketReferenceV1 market{
        {1,1,"USD",2},{2,1,"America/New_York"},
        {1,10,300,1},{7,99,1,1,2,{1,2},{1,0},{100,0}}};
    market_reference::DurableMarketReferenceV1 reference(dir/"reference.grf");
    assert(reference.publish(1,market)==market_reference::ReferencePublishStatusV1::Published);
    const auto cut=reference.current();
    assert(cut);
    strategy_sim::DurableQuoteDecisionV1 decisions(dir/"decision.gqd",strategy,
        dir/"reference.grf",strategy_sim::DecisionJournalOpenModeV1::CreateNew,cut);
    const strategy_sim::NormalizedTopOfBookV1 quote{
        feed,1,7,99,100,101,{2,1,20241128},98,99,2,4};
    const auto candidate=decisions.evaluate(quote,105);
    assert(candidate.intent);
    command={1,11,*candidate.intent,902,1,802};
    config.route=PartitionRouteWiringV1{dir/"routes.gro2",dir/"decision.gqd",strategy,
        dir/"reference.grf",*cut,&claims};
  }
  // Reject inconsistent storage bindings before starting a worker. In
  // particular, a pinned quorum must never open with a local-only writer.
  {
    auto trial=config;
    trial.mode=PartitionStorageOpenModeV1::RecoverExisting;
    auto& continuation=trial.route->continuation.emplace();
    auto& snapshot=continuation.retirement.snapshot;
    snapshot.source_path=trial.route->gro2_path;
    snapshot.archive.packed_bytes=128;
    snapshot.witness_path=dir/"witness.g2h";
    snapshot.quorum={1,2379,{0x23}};
    auto& receipt=continuation.manifest.emplace();
    receipt.path=dir/"manifest.g2m";
    receipt.initial.path=dir/"cut.g2c";
    receipt.witness=ems::Gro2StorageWitnessReceiptV1{snapshot.witness_path,{}};
    receipt.quorum_genesis=3;
    const auto reject=[&] {
      AsyncPartitionStorageOwnerV1 invalid(trial,registry,*manifest);
      assert(invalid.start()==PartitionStorageStartStatusV1::InvalidConfig);
      assert(!invalid.bind_owner() && !std::filesystem::exists(receipt.path));
    };
    reject();  // No child selected for a quorum-bound genesis.
    continuation.process_backend=true;
    receipt.quorum_genesis=0;
    reject();  // Missing independent revision.
    receipt.quorum_genesis=3;
    snapshot.quorum={};
    reject();  // Lost cluster binding.
    receipt.quorum_genesis=0;
    snapshot.quorum.port=2379;
    reject();  // Partial configuration may not silently select local mode.
    snapshot.quorum={};
    receipt.witness->path=receipt.initial.path;
    snapshot.witness_path=receipt.initial.path;
    reject();  // A cut file cannot witness itself.
  }
  BlockedUnknown stall;
  config.hooks.route_write_context=&stall;
  config.hooks.route_write=BlockedUnknown::write_frame;
  std::atomic<bool> pause_pop{true};
  gateway_sim::AsyncSimulatedGatewayV1 gateway(claims,1,&pause_pop,nullptr,nullptr,session);
  assert(gateway.start()==gateway_sim::AsyncGatewayStartStatusV1::Ready &&
         gateway.bind_response_owner());
  AsyncPartitionStorageOwnerV1 storage(config,registry,*manifest);
  assert(storage.start()==PartitionStorageStartStatusV1::Ready && storage.bind_owner());
  AppliedIngressProjectionV1 projection(state,stream,file);
  Grc2CommitGateV1 gate(state,projection,storage,binding,*frozen);
  assert(gate.initialize()==Grc2GateInitStatusV1::Ready);
  const auto take=[&](Done status) {
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(5);
    for (;;) {
      if (auto done=storage.try_poll()) {
        assert(done->status==status);
        return *done;
      }
      assert(std::chrono::steady_clock::now()<deadline);
      std::this_thread::yield();
    }
  };
  assert(storage.try_submit_non_economic({701,1,7,90,1,plan,0,1})==Submit::Accepted);
  const auto initial=take(Done::IngressNoEconomic);
  assert(initial.resolved);
  const auto applied=projection.apply(*initial.resolved);
  assert(applied.cut && gate.submit(command,applied.cut).status==
         Grc2GateSubmitStatusV1::TransportAccepted);
  const auto admitted=gate.on_completion(take(Done::CausalDurable));
  assert(admitted.route_permit);
  const auto& permit=*admitted.route_permit;
  assert(storage.try_submit_route_ready(plan,permit,0,session)==Submit::Accepted);
  assert(take(Done::RouteReady).request_id==plan);
  const auto claim=[&] { return storage.try_submit_route_claim(plan,permit,0,session); };
  {
    runtime::HotPathIoScopeV1 hot;
    assert(claim()==Submit::Accepted);
  }
  assert(stall.entered.try_acquire_for(std::chrono::seconds(5)));

  // Admit the next source event while Unknown is in flight. That fills
  // the one-slot ring, so a duplicate claim must receive backpressure.
  // A paused consumer keeps any premature publication visible in pending().
  const runtime::EventEnvelopeV1 next{702,1,7,90,2,plan,0,1};
  const auto prior_allocations=allocation_count;
  count_allocation=true;
  {
    runtime::HotPathIoScopeV1 hot;
    assert(storage.try_submit_non_economic(next)==Submit::Accepted);
    assert(claim()==Submit::Backpressure);
    const auto depth=storage.queue_snapshot();
    assert(depth.requests==1 && !depth.completions && !depth.faulted);
    for (unsigned i=0;i<64;++i) {
      // A pre-trade hold does not establish a position or grant another send.
      const auto result=gate.query_position({1,10,99},applied.cut);
      assert(result.status==Grc2PositionQueryStatusV1::UnknownPosition && !result.snapshot);
      const auto replay=gate.submit(command,applied.cut);
      assert(replay.status==Grc2GateSubmitStatusV1::Replay && replay.replay_reservation &&
             replay.replay_reservation->grc2_sequence==1 &&
             replay.replay_reservation->hold.lots==4 && state.reserved_lots({1,10,99})==4);
      assert(!storage.try_poll() && claims.pending()==0 && !gateway.try_poll());
    }
  }
  count_allocation=false;
  assert(allocation_count==prior_allocations);
  stall.resume.release();
  assert(take(Done::RouteClaimed).request_id==plan);
  const auto resumed=take(Done::IngressNoEconomic);
  assert(resumed.request_id==next.event_id && resumed.resolved && !storage.faulted());
  const auto updated=projection.apply(*resumed.resolved);
  assert(updated.cut && updated.cut->source.prefix.sequence==2);
  assert(claim()==Submit::Accepted);
  assert(take(Done::RouteAlreadyUnknown).request_id==plan && claims.pending()==1);
  storage.stop();
  gateway.stop();
  const auto response=gateway.try_poll();
  assert(response && response->plan.plan_id==plan &&
         response->plan.risk_token==permit.admission().token &&
         !gateway.try_poll() && !claims.pending() && storage.unresolved().empty());
}
}
void* operator new(std::size_t size) {
  if (count_allocation) ++allocation_count;
  if (void* value=std::malloc(size)) return value;
  throw std::bad_alloc();
}
void operator delete(void* value) noexcept { std::free(value); }
void operator delete(void* value,std::size_t) noexcept { std::free(value); }
int main() {
  char name[]="/tmp/gtrader-partition-owner-XXXXXX";
  assert(::mkdtemp(name));
  const std::filesystem::path dir(name);
  verify_blocked_unknown(dir/"blocked");
  const auto ingress_path=dir/"fills.gtw";
  const auto grc1_path=dir/"old.grc1";
  const auto grc2_path=dir/"new.grc2";
  const auto anchor_path=dir/"transition.gra2";
  const auto registry_path=dir/"sources.gts";
  const auto manifest_path=dir/"sources.gtm";
  const execution::IngressStreamV1 stream{1,90,70,42};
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
  trading_sim::Grc1FileIdentityV1 grc1_file{};
  {
    trading_sim::AsyncRiskOmsJournalWorkerV1 grc1(
        grc1_path,{7,11,13},2,2,4);
    assert(grc1.start()==trading_sim::Grc1WorkerStartStatusV1::Ready);
    grc1_file=grc1.file_identity();
    grc1.stop();
  }
  execution_flow::DurableIngressSourceRegistry registry(
      registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
  const auto manifest=execution_flow::DurableSourceManifestV1::recover(
      manifest_path);
  assert(manifest && manifest->matches(registry));
  const trading_sim::Grc2JournalBindingV1 bound{
      {7,11,13},{grc1_file,0,0,0},
      {stream,ingress_file,0,0,0},authority(*manifest,registry)};
  execution_projection::PartitionStorageConfigV1 config{
      ingress_path,grc1_path,grc2_path,anchor_path,bound,
      2,2,4,execution_projection::PartitionStorageOpenModeV1::CreateNew};
  {
    auto idle=config;
    idle.grc2_path=dir/"idle.grc2";
    idle.anchor_path=dir/"idle.gra2";
    {
      execution_projection::AsyncPartitionStorageOwnerV1 initial(
          idle,registry,*manifest);
      assert(initial.start()==
             execution_projection::PartitionStorageStartStatusV1::Ready);
      initial.stop();
    }
    idle.mode=execution_projection::PartitionStorageOpenModeV1::RecoverExisting;
    execution_projection::AsyncPartitionStorageOwnerV1 pending(
        idle,registry,*manifest);
    assert(pending.start()==
           execution_projection::PartitionStorageStartStatusV1::RecoveryRequired);
    assert(!pending.bind_owner());
    pending.stop();
  }
  // Each following block is a separate transition fixture that reuses the
  // empty GRC1 file; discard only that fixture's independent marker.
  assert(std::filesystem::remove(
      trading_sim::grc2_source_witness_path_v1(grc1_path)));
  {
    std::atomic<bool> pause{true};
    auto queue=config;
    queue.grc2_path=dir/"queue.grc2";
    queue.anchor_path=dir/"queue.gra2";
    queue.request_capacity=1;
    queue.completion_capacity=1;
    queue.hooks.pause_before_pop=&pause;
    execution_projection::AsyncPartitionStorageOwnerV1 owner(
        queue,registry,*manifest);
    assert(owner.start()==
           execution_projection::PartitionStorageStartStatusV1::Ready);
    assert(owner.bind_owner());
    std::atomic<execution_projection::PartitionStorageSubmitStatusV1>
        wrong_thread{};
    std::thread outsider([&] {
      wrong_thread.store(owner.try_submit_grc2(record(bound)));
      assert(!owner.try_poll());
    });
    outsider.join();
    assert(wrong_thread.load()==
           execution_projection::PartitionStorageSubmitStatusV1::WrongThread);
    count_allocation=true;
    const auto submitted=owner.try_submit_grc2(record(bound));
    count_allocation=false;
    assert(submitted==
           execution_projection::PartitionStorageSubmitStatusV1::Accepted);
    assert(allocation_count==0);
    assert(owner.try_submit_grc2(record(bound))==
           execution_projection::PartitionStorageSubmitStatusV1::Backpressure);
    const auto queued=owner.queue_snapshot();
    assert(queued.requests==1 && queued.completions==0 && !queued.faulted);
    owner.stop();
    assert(owner.unresolved().size()==1 &&
           owner.unresolved()[0].request_id==101 &&
           owner.unresolved()[0].kind==
               execution_projection::PartitionStorageRequestKindV1::CausalCommand);
  }
  assert(std::filesystem::remove(
      trading_sim::grc2_source_witness_path_v1(grc1_path)));
  {
    auto wrong=config;
    wrong.grc2_path=dir/"wrong.grc2";
    wrong.anchor_path=dir/"wrong.gra2";
    wrong.binding.predecessor.sequence=1;
    wrong.binding.predecessor.byte_size=188;
    wrong.binding.predecessor.prefix_crc32=1;
    execution_projection::AsyncPartitionStorageOwnerV1 rejected(
        wrong,registry,*manifest);
    assert(rejected.start()==
           execution_projection::PartitionStorageStartStatusV1::PredecessorUnavailable);
  }
  {
    auto failure=config;
    failure.grc2_path=dir/"failure.grc2";
    failure.anchor_path=dir/"failure.gra2";
    failure.hooks.anchor.fail_witness_data_sync=true;
    {
      execution_projection::AsyncPartitionStorageOwnerV1 owner(
          failure,registry,*manifest);
      assert(owner.start()==
             execution_projection::PartitionStorageStartStatusV1::Ready);
      assert(owner.bind_owner());
      assert(owner.try_submit_grc2(record(bound))==
             execution_projection::PartitionStorageSubmitStatusV1::Accepted);
      std::optional<execution_projection::PartitionStorageCompletionV1> done;
      const auto deadline=std::chrono::steady_clock::now()+
          std::chrono::seconds(5);
      while (!done && std::chrono::steady_clock::now()<deadline) {
        done=owner.try_poll();
        if (!done) std::this_thread::yield();
      }
      assert(done && done->status==
          execution_projection::PartitionStorageCompletionStatusV1::Unavailable &&
          !done->causal_ack && owner.faulted());
      owner.stop();
    }
    failure.hooks.anchor.fail_witness_data_sync=false;
    failure.mode=execution_projection::PartitionStorageOpenModeV1::RecoverExisting;
    execution_projection::AsyncPartitionStorageOwnerV1 recovered(
        failure,registry,*manifest);
    assert(recovered.start()==
           execution_projection::PartitionStorageStartStatusV1::RecoveryRequired);
    assert(recovered.recovered_grc2().size()==1);
    recovered.stop();
  }
  assert(std::filesystem::remove(
      trading_sim::grc2_source_witness_path_v1(grc1_path)));
  {
    struct stat source{};
    assert(::stat(ingress_path.c_str(),&source)==0);
    ObservedRead scan{source.st_dev,source.st_ino};
    auto sampled=config;
    observe_worker(sampled,scan);
    execution_projection::AsyncPartitionStorageOwnerV1 owner(
        sampled,registry,*manifest);
    assert(owner.start()==
           execution_projection::PartitionStorageStartStatusV1::Ready);
    assert(owner.bind_owner());
    assert(owner.try_submit_grc2(record(bound))==
           execution_projection::PartitionStorageSubmitStatusV1::Accepted);
    const auto deadline=std::chrono::steady_clock::now()+
        std::chrono::seconds(5);
    while (owner.queue_snapshot().completions==0 &&
           std::chrono::steady_clock::now()<deadline)
      std::this_thread::yield();
    const auto ready=owner.queue_snapshot();
    assert(ready.requests==0 && ready.completions==1 && !ready.faulted);
    auto done=owner.try_poll();
    assert(done && done->status==
        execution_projection::PartitionStorageCompletionStatusV1::CausalDurable &&
        done->causal_ack && done->causal_ack->record.sequence==1);
    const auto drained=owner.queue_snapshot();
    assert(drained.requests==0 && drained.completions==0 && !drained.faulted);
    const runtime::EventEnvelopeV1 event{701,1,70,90,1,0,0,1};
    assert(owner.try_submit_non_economic(event)==
           execution_projection::PartitionStorageSubmitStatusV1::Accepted);
    done.reset();
    while (!done && std::chrono::steady_clock::now()<deadline) {
      done=owner.try_poll();
      if (!done) std::this_thread::yield();
    }
    assert(done && done->status==
        execution_projection::PartitionStorageCompletionStatusV1::IngressNoEconomic &&
        done->ingress && done->ingress->cut &&
        done->ingress->cut->prefix.sequence==1 &&
        done->ingress->cut->prefix.byte_size>0);
    const auto applied_source=*done->ingress->cut;
    auto next=record(bound);
    next.sequence=2;
    next.command.risk_command_id=102;
    next.command.oms_command_id=202;
    next.command.intent.intent_id=302;
    next.prospective_token=602;
    assert(owner.try_submit_grc2(next)==
           execution_projection::PartitionStorageSubmitStatusV1::Accepted);
    done.reset();
    while (!done && std::chrono::steady_clock::now()<deadline) {
      done=owner.try_poll();
      if (!done) std::this_thread::yield();
    }
    assert(done && done->status==
        execution_projection::PartitionStorageCompletionStatusV1::CausalStaleCut &&
        !done->causal_ack);
    // The durable source cut from the classified completion above is the
    // only valid boundary for the next causal command.
    next.ingress={applied_source.stream,applied_source.file,
                  applied_source.prefix.sequence,
                  applied_source.prefix.byte_size,
                  applied_source.prefix.crc32};
    scan.bytes=0;
    assert(owner.try_submit_grc2(next)==
           execution_projection::PartitionStorageSubmitStatusV1::Accepted);
    done.reset();
    while (!done && std::chrono::steady_clock::now()<deadline) {
      done=owner.try_poll();
      if (!done) std::this_thread::yield();
    }
    assert(done && done->status==
        execution_projection::PartitionStorageCompletionStatusV1::CausalDurable &&
        done->causal_ack && done->causal_ack->record.sequence==2 &&
        done->causal_ack->record.ingress.sequence==1);
    // One whole ingress read before the causal write, one after its witness.
    assert(scan.bytes==2*applied_source.prefix.byte_size);
    owner.stop();
  }
  config.mode=execution_projection::PartitionStorageOpenModeV1::RecoverExisting;
  {
    execution_projection::AsyncPartitionStorageOwnerV1 restarted(
        config,registry,*manifest);
    assert(restarted.start()==
           execution_projection::PartitionStorageStartStatusV1::RecoveryRequired);
    assert(restarted.recovered_grc2().size()==2 &&
           restarted.recovered_ingress().size()==1);
    assert(restarted.recovered_source_cuts().size()==1 &&
           restarted.recovered_source_cuts()[0].prefix.sequence==1 &&
           restarted.recovered_source_cuts()[0].prefix.byte_size==
               restarted.recovered_grc2()[1].record.ingress.byte_size &&
           restarted.recovered_source_cuts()[0].prefix.crc32==
               restarted.recovered_grc2()[1].record.ingress.prefix_crc32);
    assert(!restarted.bind_owner());
    restarted.stop();
  }
  for (const bool after_write:{false,true}) {
    const auto fixture=dir/(after_write ? "after" : "before");
    assert(std::filesystem::create_directory(fixture));
    const auto bad_ingress=fixture/"corrupt-fills.gtw";
    const auto bad_registry_path=fixture/"corrupt-sources.gts";
    const auto bad_manifest_path=fixture/"corrupt-sources.gtm";
    execution::IngressFileIdentityV1 bad_file{};
    {
      execution::ExecutionIngressJournal journal(bad_ingress,stream);
      execution_flow::DurableIngressSourceRegistry sources(bad_registry_path);
      assert(journal.healthy());
      bad_file=*journal.file_identity();
      assert(sources.register_source(journal));
      assert(execution_flow::DurableSourceManifestV1::publish(
          bad_manifest_path,1,sources,{stream}));
    }
    execution_flow::DurableIngressSourceRegistry sources(
        bad_registry_path,
        execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto bad_manifest=execution_flow::DurableSourceManifestV1::recover(
        bad_manifest_path);
    assert(bad_manifest && bad_manifest->matches(sources));
    auto bad_bound=bound;
    const auto bad_grc1_path=fixture/"corrupt-old.grc1";
    {
      trading_sim::AsyncRiskOmsJournalWorkerV1 bad_grc1(
          bad_grc1_path,{7,11,13},2,2,4);
      assert(bad_grc1.start()==
             trading_sim::Grc1WorkerStartStatusV1::Ready);
      bad_bound.predecessor.file=bad_grc1.file_identity();
      bad_grc1.stop();
    }
    bad_bound.ingress_genesis.file=bad_file;
    bad_bound.source_authority=authority(*bad_manifest,sources);
    auto bad_config=config;
    bad_config.ingress_path=bad_ingress;
    bad_config.grc1_path=bad_grc1_path;
    bad_config.grc2_path=fixture/"corrupt.grc2";
    bad_config.anchor_path=fixture/"corrupt.gra2";
    bad_config.binding=bad_bound;
    bad_config.mode=execution_projection::PartitionStorageOpenModeV1::CreateNew;
    ObservedRead trigger{},tail{};
    if (after_write) observe_worker(bad_config,trigger);
    execution_projection::AsyncPartitionStorageOwnerV1 owner(
        bad_config,sources,*bad_manifest);
    assert(owner.start()==
           execution_projection::PartitionStorageStartStatusV1::Ready);
    assert(owner.bind_owner());
    const runtime::EventEnvelopeV1 event{801,1,70,90,1,0,0,1};
    assert(owner.try_submit_non_economic(event)==
           execution_projection::PartitionStorageSubmitStatusV1::Accepted);
    std::optional<execution_projection::PartitionStorageCompletionV1> done;
    const auto deadline=std::chrono::steady_clock::now()+
        std::chrono::seconds(5);
    while (!done && std::chrono::steady_clock::now()<deadline) {
      done=owner.try_poll();
      if (!done) std::this_thread::yield();
    }
    assert(done && done->ingress && done->ingress->cut);
    const auto cut=*done->ingress->cut;
    struct stat anchor{};
    assert(::stat(bad_config.anchor_path.c_str(),&anchor)==0);
    int marker=-1;
    if (after_write) {
      // Arm the ingress last-byte fault only once the anchor is read.
      // The trigger retouches a separate scratch file, not any journal.
      marker=::open((fixture/"marker").c_str(),O_CREAT|O_EXCL|O_RDWR,0600);
      struct stat wal{};
      assert(marker>=0 && ::stat(bad_ingress.c_str(),&wal)==0 && wal.st_size>0);
      tail={wal.st_dev,wal.st_ino,-1,wal.st_size-1};
      trigger={anchor.st_dev,anchor.st_ino,marker,-1,0,false,&tail};
    } else {
      const int fd=::open(bad_ingress.c_str(),O_RDWR);
      assert(fd>=0);
      char byte{};
      assert(::pread(fd,&byte,1,20)==1);
      byte^=1;
      assert(::pwrite(fd,&byte,1,20)==1 && ::fsync(fd)==0);
      ::close(fd);
    }
    auto command=record(bad_bound);
    command.ingress={cut.stream,cut.file,cut.prefix.sequence,
                     cut.prefix.byte_size,cut.prefix.crc32};
    assert(owner.try_submit_grc2(command)==
           execution_projection::PartitionStorageSubmitStatusV1::Accepted);
    done.reset();
    while (!done && std::chrono::steady_clock::now()<deadline) {
      done=owner.try_poll();
      if (!done) std::this_thread::yield();
    }
    assert(done && done->status==
        execution_projection::PartitionStorageCompletionStatusV1::Unavailable &&
        !done->causal_ack && owner.faulted());
    owner.stop();
    const auto advanced=std::filesystem::file_size(bad_config.anchor_path)>
        static_cast<std::uint64_t>(anchor.st_size);
    assert(advanced==after_write);
    if (after_write)
      assert(trigger.fired && tail.fired && tail.bytes==cut.prefix.byte_size-1 &&
             ::close(marker)==0);
  }
  {
    const auto capacity_ingress=dir/"capacity-fills.gtw";
    const auto capacity_grc1=dir/"capacity-old.grc1";
    const auto capacity_registry=dir/"capacity-sources.gts";
    const auto capacity_manifest=dir/"capacity-sources.gtm";
    execution::IngressFileIdentityV1 source_file{};
    {
      execution::ExecutionIngressJournal journal(capacity_ingress,stream);
      execution_flow::DurableIngressSourceRegistry sources(capacity_registry);
      assert(journal.healthy());
      source_file=*journal.file_identity();
      assert(sources.register_source(journal));
      assert(execution_flow::DurableSourceManifestV1::publish(
          capacity_manifest,1,sources,{stream}));
    }
    trading_sim::Grc1FileIdentityV1 old_file{};
    {
      trading_sim::AsyncRiskOmsJournalWorkerV1 old(
          capacity_grc1,{7,11,13},2,2,4);
      assert(old.start()==trading_sim::Grc1WorkerStartStatusV1::Ready);
      old_file=old.file_identity();
      old.stop();
    }
    execution_flow::DurableIngressSourceRegistry sources(
        capacity_registry,
        execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto source_manifest=execution_flow::DurableSourceManifestV1::recover(
        capacity_manifest);
    assert(source_manifest && source_manifest->matches(sources));
    const trading_sim::Grc2JournalBindingV1 capacity_binding{
        {7,11,13},{old_file,0,0,0},
        {stream,source_file,0,0,0},authority(*source_manifest,sources)};
    execution_projection::PartitionStorageConfigV1 capacity_config{
        capacity_ingress,capacity_grc1,dir/"capacity.grc2",
        dir/"capacity.gra2",capacity_binding,2,2,1,
        execution_projection::PartitionStorageOpenModeV1::CreateNew};
    {
      execution_projection::AsyncPartitionStorageOwnerV1 owner(
          capacity_config,sources,*source_manifest);
      assert(owner.start()==
             execution_projection::PartitionStorageStartStatusV1::Ready);
      assert(owner.bind_owner());
      const runtime::EventEnvelopeV1 first{901,1,70,90,1,0,0,1};
      const runtime::EventEnvelopeV1 second{902,1,70,90,2,0,0,1};
      assert(owner.try_submit_non_economic(first)==
             execution_projection::PartitionStorageSubmitStatusV1::Accepted);
      const auto deadline=std::chrono::steady_clock::now()+
          std::chrono::seconds(5);
      std::optional<execution_projection::PartitionStorageCompletionV1> done;
      while (!done && std::chrono::steady_clock::now()<deadline) {
        done=owner.try_poll();
        if (!done) std::this_thread::yield();
      }
      assert(done && done->status==
             execution_projection::PartitionStorageCompletionStatusV1::IngressNoEconomic);
      assert(owner.try_submit_non_economic(second)==
             execution_projection::PartitionStorageSubmitStatusV1::Accepted);
      done.reset();
      while (!done && std::chrono::steady_clock::now()<deadline) {
        done=owner.try_poll();
        if (!done) std::this_thread::yield();
      }
      assert(done && done->status==
             execution_projection::PartitionStorageCompletionStatusV1::IngressRejected &&
             !owner.faulted());
      owner.stop();
    }
    capacity_config.mode=
        execution_projection::PartitionStorageOpenModeV1::RecoverExisting;
    execution_projection::AsyncPartitionStorageOwnerV1 restarted(
        capacity_config,sources,*source_manifest);
    assert(restarted.start()==
           execution_projection::PartitionStorageStartStatusV1::RecoveryRequired &&
           restarted.recovered_ingress().size()==1);
    restarted.stop();
    // The first acknowledged non-economic event has no GRC2 commit. Its
    // independent source witness must still reject a same-inode GTW rollback.
    assert(::truncate(capacity_ingress.c_str(),0)==0);
    execution_projection::AsyncPartitionStorageOwnerV1 rolled_back(
        capacity_config,sources,*source_manifest);
    assert(rolled_back.start()==
           execution_projection::PartitionStorageStartStatusV1::SourceUnavailable);
    rolled_back.stop();
  }
  std::filesystem::remove_all(dir);
}
