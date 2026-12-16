#include <gtrader/execution_projection/ingress_projection_bridge_v1.hpp>
#include <gtrader/execution_projection/owned_ingress_bridge_v1.hpp>
#include <gtrader/ems/gro2_wal_v1.hpp>
#include <gtrader/execution/async_ingress_worker_v1.hpp>
#include <gtrader/execution_flow/source_manifest.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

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
#include <utility>
#include <sys/stat.h>
#include <unistd.h>

using namespace gtrader;
namespace {
thread_local bool count_allocation{};
thread_local std::size_t allocation_count{};
std::uint64_t path_hash(const std::filesystem::path& path) {
  std::uint64_t hash=14695981039346656037ULL;
  for (const unsigned char byte:path.string()) {
    hash^=byte;
    hash*=1099511628211ULL;
  }
  return hash;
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
  char directory[]="/tmp/gtrader-ingress-projection-XXXXXX";
  assert(::mkdtemp(directory));
  const std::filesystem::path root(directory);
  const auto ingress_path=root/"fills.gtw";
  const auto outbox_path=root/"routes.gro2";
  const auto grc_path=root/"commands.grc1";
  const auto registry_path=root/"sources.gts";
  const auto manifest_path=root/"sources.gtm";
  const execution::IngressStreamV1 stream{1,90,7,42};
  execution::IngressFileIdentityV1 identity{};
  {
    execution::ExecutionIngressJournal journal(ingress_path,stream);
    execution_flow::DurableIngressSourceRegistry registry(registry_path);
    assert(journal.healthy());
    identity=*journal.file_identity();
    assert(registry.register_source(journal));
    assert(execution_flow::DurableSourceManifestV1::publish(
        manifest_path,1,registry,{stream}));
  }
  {
    // A persisted GRO2 V2 Unknown fixture. The separate Outbox tests cover
    // the evidence checks required to write this record in the first place.
    ems::Gro2WalV1 wal(outbox_path);
    assert(wal.healthy());
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover(
        manifest_path);
    const auto registry_cut=registry.capture_cut();
    assert(manifest && registry_cut && manifest->matches(registry));
    const auto manifest_file=manifest->file_identity();
    ems::Gro2RecordV1 ready{};
    ready.version=2;
    for (auto& field:ready.fields) field=1;
    ready.fields[0]=85; ready.fields[1]=100;
    ready.fields[2]=1; ready.fields[3]=10;
    ready.fields[4]=901; ready.fields[5]=1;
    ready.fields[6]=801; ready.fields[7]=7;
    ready.fields[8]=99; ready.fields[9]=4;
    ready.fields[10]=1; ready.fields[11]=1;
    ready.fields[12]=100; ready.fields[13]=99;
    ready.fields[34]=manifest->generation();
    ready.fields[35]=manifest_file.first;
    ready.fields[36]=manifest_file.second;
    ready.fields[37]=registry_cut->device;
    ready.fields[38]=registry_cut->inode;
    ready.fields[39]=registry_cut->byte_size;
    ready.fields[40]=registry_cut->prefix_crc32;
    ready.fields[44]=path_hash(manifest_path);
    ready.fields[45]=path_hash(registry_path);
    ready.fields[46]=31;
    ready.fields[47]=0;
    assert(wal.append_ready(ready)==ems::Gro2ReadyStatusV1::Appended);
    assert(wal.append_unknown(85)==ems::Gro2UnknownStatusV1::Appended);
    ready.fields[0]=86;
    ready.fields[10]=2;
    assert(wal.append_ready(ready)==ems::Gro2ReadyStatusV1::Appended);
    ready.fields[0]=87;
    ready.fields[10]=3;
    ready.fields[11]=static_cast<std::uint64_t>(contracts::Side::Sell);
    assert(wal.append_ready(ready)==ems::Gro2ReadyStatusV1::Appended);
    assert(wal.append_unknown(87)==ems::Gro2UnknownStatusV1::Appended);
  }
  const auto foreign_path=root/"foreign.gtw";
  const execution::IngressStreamV1 foreign_stream{1,91,7,42};
  execution::IngressFileIdentityV1 foreign_identity{};
  {
    execution::ExecutionIngressJournal foreign(foreign_path,foreign_stream);
    assert(foreign.healthy());
    foreign_identity=*foreign.file_identity();
  }
  trading_sim::PreallocatedRiskOmsV1 state(1,1,1,1,1,1,2,1);
  assert(state.preload_limit({1,10,99},4));
  assert(state.preload_order({1,901,1,10,7,99,4,contracts::Side::Buy}));
  assert(state.seal());
  trading_sim::RiskOmsCommandV1 command{};
  command.risk_command_id=1;
  command.oms_command_id=11;
  command.intent={100,1,10,300,7,99,contracts::Side::Buy,100,4,0};
  command.order_id=901;
  command.order_revision=1;
  command.reservation_id=801;
  assert(state.apply(state.prepare(command)).status==
         trading_sim::RiskOmsStatusV1::Applied);

  execution::TradeReportV1 report{};
  report.envelope={41,1,7,90,1,85,700,1};
  report.execution_id=601;
  report.order_id=901;
  report.order_revision=1;
  report.account_id=10;
  report.venue_session_id=31;
  report.venue_id=7;
  report.instrument_id=99;
  report.side=contracts::Side::Buy;
  report.quantity_lots=2;
  report.price_ticks=100;
  execution_projection::OwnedIngressBridgeV1 bridge(2);
  assert(bridge.healthy());
  std::thread background([&] {
    assert(bridge.bind_producer()==
           execution_projection::BridgeBindStatusV1::Bound);
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover(
        manifest_path);
    assert(registry.healthy() && manifest && manifest->matches(registry));
    ems::DurableGrc1RouteOutboxV1 outbox(outbox_path,grc_path,
        ems::Gro2WalOpenModeV1::RecoverExisting);
    assert(outbox.healthy());
    execution_projection::BackgroundIngressResolverV1 resolver(
        outbox,*manifest,registry);
    execution::AsyncIngressWorkerV1 worker(ingress_path,stream,identity,2,2,2);
    assert(worker.start()==execution::AsyncIngressStartStatusV1::Ready);
    assert(worker.bind_owner());
    const auto wait_completion=[&] {
      const auto deadline=std::chrono::steady_clock::now()+
          std::chrono::seconds(5);
      std::optional<execution::AsyncIngressCompletionV1> completion;
      while (!(completion=worker.try_poll()) &&
             std::chrono::steady_clock::now()<deadline)
        std::this_thread::yield();
      return completion;
    };
    assert(worker.try_submit_trade(report)==
           execution::AsyncIngressSubmitStatusV1::TransportAccepted);
    auto completion=wait_completion();
    assert(completion && completion->status==
           execution::AsyncIngressCompletionStatusV1::BusinessApplied);
    const auto economic_source_cut=*completion->cut;
    auto wrong_source=*completion->cut;
    ++wrong_source.file.inode;
    assert(!outbox.session_bound_unknown_plan_for_source(
        85,*manifest,registry,wrong_source));
    wrong_source=*completion->cut;
    ++wrong_source.stream.epoch;
    assert(!outbox.session_bound_unknown_plan_for_source(
        85,*manifest,registry,wrong_source));
    {
      runtime::HotPathIoScopeV1 guard;
      assert(resolver.resolve(*completion).status==
             execution_projection::ResolveStatusV1::WrongThread);
    }
    const auto result=resolver.resolve(*completion);
    assert(result.status==execution_projection::ResolveStatusV1::Resolved);
    assert(bridge.try_publish(result)==
           execution_projection::BridgePublishStatusV1::Accepted);
    const runtime::EventEnvelopeV1 info{42,1,7,90,2,85,700,1};
    assert(worker.try_submit_non_economic(info)==
           execution::AsyncIngressSubmitStatusV1::TransportAccepted);
    completion=wait_completion();
    assert(completion && completion->status==
           execution::AsyncIngressCompletionStatusV1::ClassifiedNoEconomic);
    const auto info_result=resolver.resolve(*completion);
    assert(info_result.status==
           execution_projection::ResolveStatusV1::Resolved);
    assert(bridge.try_publish(info_result)==
           execution_projection::BridgePublishStatusV1::Accepted);
    auto wrong_session=report;
    wrong_session.envelope.event_id=43;
    wrong_session.envelope.producer_sequence=3;
    wrong_session.execution_id=602;
    wrong_session.venue_session_id=32;
    assert(worker.try_submit_trade(wrong_session)==
           execution::AsyncIngressSubmitStatusV1::TransportAccepted);
    completion=wait_completion();
    assert(completion && completion->status==
           execution::AsyncIngressCompletionStatusV1::BusinessApplied);
    assert(resolver.resolve(*completion).status==
           execution_projection::ResolveStatusV1::Unavailable);
    auto ready_only=wrong_session;
    ready_only.envelope.event_id=44;
    ready_only.envelope.producer_sequence=4;
    ready_only.envelope.correlation_id=86;
    ready_only.execution_id=603;
    ready_only.venue_session_id=31;
    assert(worker.try_submit_trade(ready_only)==
           execution::AsyncIngressSubmitStatusV1::TransportAccepted);
    completion=wait_completion();
    assert(completion && completion->status==
           execution::AsyncIngressCompletionStatusV1::BusinessApplied);
    assert(resolver.resolve(*completion).status==
           execution_projection::ResolveStatusV1::Unavailable);
    // A standalone journal has no route context. The resolver must
    // check the price before it binds the report to the original order.
    std::uint64_t sequence=4;
    for (auto side:{contracts::Side::Buy,contracts::Side::Sell}) {
      for (int ticks:{99,100,101}) {
        auto priced=report;
        ++sequence;
        priced.envelope.event_id=40+sequence;
        priced.envelope.producer_sequence=sequence;
        priced.envelope.correlation_id=side==contracts::Side::Buy ? 85 : 87;
        priced.execution_id=600+sequence;
        priced.side=side;
        priced.price_ticks=ticks;
        assert(worker.try_submit_trade(priced)==
               execution::AsyncIngressSubmitStatusV1::TransportAccepted);
        const auto done=wait_completion();
        assert(done && done->status==execution::AsyncIngressCompletionStatusV1::BusinessApplied);
        const bool allowed=side==contracts::Side::Buy ? ticks<=100 : ticks>=100;
        const auto expected=allowed ? execution_projection::ResolveStatusV1::Resolved :
                                      execution_projection::ResolveStatusV1::Unavailable;
        assert(resolver.resolve(*done).status==expected);
      }
    }
    worker.stop();
    execution::AsyncIngressWorkerV1 foreign_worker(
        foreign_path,foreign_stream,foreign_identity,2,2,2);
    assert(foreign_worker.start()==
           execution::AsyncIngressStartStatusV1::Ready);
    assert(foreign_worker.bind_owner());
    auto foreign_report=report;
    foreign_report.envelope.producer_id=91;
    assert(foreign_worker.try_submit_trade(foreign_report)==
           execution::AsyncIngressSubmitStatusV1::TransportAccepted);
    const auto foreign_deadline=std::chrono::steady_clock::now()+
        std::chrono::seconds(5);
    std::optional<execution::AsyncIngressCompletionV1> foreign_completion;
    while (!(foreign_completion=foreign_worker.try_poll()) &&
           std::chrono::steady_clock::now()<foreign_deadline)
      std::this_thread::yield();
    assert(foreign_completion && foreign_completion->status==
           execution::AsyncIngressCompletionStatusV1::BusinessApplied);
    assert(resolver.resolve(*foreign_completion).status==
           execution_projection::ResolveStatusV1::Unavailable);
    foreign_worker.stop();
    struct stat before_truncate{};
    assert(::stat(ingress_path.c_str(),&before_truncate)==0 &&
           before_truncate.st_size>0);
    const int ingress_fd=::open(ingress_path.c_str(),O_RDWR|O_CLOEXEC);
    assert(ingress_fd>=0);
    std::uint8_t original_byte{};
    assert(::pread(ingress_fd,&original_byte,1,0)==1);
    const auto changed_byte=static_cast<std::uint8_t>(original_byte^0xffU);
    assert(::pwrite(ingress_fd,&changed_byte,1,0)==1);
    assert(!outbox.session_bound_unknown_plan_for_source(
        85,*manifest,registry,economic_source_cut));
    assert(::pwrite(ingress_fd,&original_byte,1,0)==1);
    assert(::close(ingress_fd)==0);
    assert(::truncate(ingress_path.c_str(),static_cast<off_t>(
        economic_source_cut.prefix.byte_size-1))==0);
    struct stat after_truncate{};
    assert(::stat(ingress_path.c_str(),&after_truncate)==0 &&
           before_truncate.st_dev==after_truncate.st_dev &&
           before_truncate.st_ino==after_truncate.st_ino);
    assert(!outbox.session_bound_unknown_plan_for_source(
        85,*manifest,registry,economic_source_cut));
  });
  background.join();
  assert(bridge.pending()==2);
  count_allocation=true;
  execution_projection::BridgeTakeResultV1 first,second;
  {
    runtime::HotPathIoScopeV1 guard;
    first=bridge.try_take();
    second=bridge.try_take();
  }
  count_allocation=false;
  assert(allocation_count==0);
  auto resolved=std::move(first.event);
  auto informational=std::move(second.event);
  assert(first.status==execution_projection::BridgeTakeStatusV1::Taken &&
         second.status==execution_projection::BridgeTakeStatusV1::Taken &&
         bridge.pending()==0);
  assert(resolved && informational);
  execution_projection::AppliedIngressProjectionV1 projection(
      state,stream,identity);
  assert(projection.apply(*informational).status==
         execution_projection::ApplyIngressStatusV1::OutOfOrder);
  auto wrong_file=identity;
  ++wrong_file.inode;
  execution_projection::AppliedIngressProjectionV1 wrong_source(
      state,stream,wrong_file);
  assert(wrong_source.apply(*resolved).status==
         execution_projection::ApplyIngressStatusV1::WrongSource);
  std::atomic<execution_projection::ApplyIngressStatusV1> other_status{};
  std::thread outsider([&] {
    other_status.store(projection.apply(*resolved).status);
  });
  outsider.join();
  assert(other_status.load()==
         execution_projection::ApplyIngressStatusV1::WrongThread);
  execution_projection::ApplyIngressResultV1 applied;
  count_allocation=true;
  {
    runtime::HotPathIoScopeV1 guard;
    applied=projection.apply(*resolved);
  }
  count_allocation=false;
  assert(allocation_count==0);
  assert(applied.status==execution_projection::ApplyIngressStatusV1::Applied);
  assert(applied.cut && applied.cut->source.prefix.sequence==1);
  assert(state.reserved_lots({1,10,99})==2);
  assert(state.order_view(1,901)->executed==2);
  assert(state.position_lots(1,10,99)==2);
  count_allocation=true;
  execution_projection::ApplyIngressResultV1 replayed,info_applied;
  {
    runtime::HotPathIoScopeV1 guard;
    replayed=projection.apply(*resolved);
    info_applied=projection.apply(*informational);
  }
  count_allocation=false;
  assert(allocation_count==0);
  assert(replayed.status==execution_projection::ApplyIngressStatusV1::Replay);
  assert(state.position_lots(1,10,99)==2);
  assert(info_applied.status==
         execution_projection::ApplyIngressStatusV1::ClassifiedNoEconomic);
  assert(info_applied.cut && info_applied.cut->source.prefix.sequence==2);
  assert(state.position_lots(1,10,99)==2);
  std::filesystem::remove_all(root);
}
