#include <gtrader/execution_projection/partition_storage_owner_v1.hpp>
#include <gtrader/execution_flow/source_manifest.hpp>
#include <gtrader/trading_sim/async_risk_oms_journal_v1.hpp>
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
#include <thread>
#include <unistd.h>

using namespace gtrader;
namespace {
thread_local bool count_allocation{};
thread_local std::size_t allocation_count{};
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
    execution_projection::AsyncPartitionStorageOwnerV1 owner(
        config,registry,*manifest);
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
  {
    const auto bad_ingress=dir/"corrupt-fills.gtw";
    const auto bad_registry_path=dir/"corrupt-sources.gts";
    const auto bad_manifest_path=dir/"corrupt-sources.gtm";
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
    const auto bad_grc1_path=dir/"corrupt-old.grc1";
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
    bad_config.grc2_path=dir/"corrupt.grc2";
    bad_config.anchor_path=dir/"corrupt.gra2";
    bad_config.binding=bad_bound;
    bad_config.mode=execution_projection::PartitionStorageOpenModeV1::CreateNew;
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
    const int fd=::open(bad_ingress.c_str(),O_RDWR);
    assert(fd>=0);
    char byte{};
    assert(::pread(fd,&byte,1,20)==1);
    byte^=1;
    assert(::pwrite(fd,&byte,1,20)==1 && ::fsync(fd)==0);
    ::close(fd);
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
