#include <gtrader/execution_projection/owned_ingress_bridge_v1.hpp>
#include <gtrader/execution_flow/source_manifest.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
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
void wait_for(const std::atomic<bool>& flag) {
  const auto deadline=std::chrono::steady_clock::now()+
      std::chrono::seconds(5);
  while (!flag.load(std::memory_order_acquire) &&
         std::chrono::steady_clock::now()<deadline)
    std::this_thread::yield();
  assert(flag.load(std::memory_order_acquire));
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
  char pattern[]="/tmp/gtrader-owned-ingress-bridge-XXXXXX";
  assert(::mkdtemp(pattern));
  const std::filesystem::path dir(pattern);
  const auto wal=dir/"source.gtw";
  const auto registry_path=dir/"sources.gts";
  const auto manifest_path=dir/"sources.gtm";
  const execution::IngressStreamV1 stream{1,90,7,42};
  std::array<execution::AsyncIngressCompletionV1,3> completions{};
  execution::IngressFileIdentityV1 file{};
  {
    execution::ExecutionIngressJournal journal(wal,stream);
    execution_flow::DurableIngressSourceRegistry registry(registry_path);
    assert(journal.healthy());
    file=*journal.file_identity();
    assert(registry.register_source(journal));
    assert(execution_flow::DurableSourceManifestV1::publish(
        manifest_path,1,registry,{stream}));
    for (std::uint64_t sequence=1;sequence<=completions.size();++sequence) {
      const runtime::EventEnvelopeV1 envelope{
          100+sequence,1,7,90,sequence,0,0,1};
      const auto appended=journal.append_non_economic(envelope);
      assert(appended.status==
             execution::IngressAppendStatus::ClassifiedNonEconomic);
      const auto cut=journal.validated_complete_prefix_cut();
      assert(cut);
      auto& completion=completions[sequence-1];
      completion.report.envelope=envelope;
      completion.status=
          execution::AsyncIngressCompletionStatusV1::ClassifiedNoEconomic;
      completion.result=appended;
      completion.cut=execution::AsyncIngressSourceCutV1{stream,file,*cut};
    }
  }
  execution_flow::DurableIngressSourceRegistry registry(
      registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
  const auto manifest=execution_flow::DurableSourceManifestV1::recover(
      manifest_path);
  assert(registry.healthy() && manifest && manifest->matches(registry));
  ems::DurableGrc1RouteOutboxV1 outbox(
      dir/"routes.gro2",dir/"legacy.grc1");
  assert(outbox.healthy());

  execution_projection::OwnedIngressBridgeV1 invalid(1);
  assert(!invalid.healthy());
  assert(invalid.bind_producer()==
         execution_projection::BridgeBindStatusV1::Invalid);
  assert(invalid.try_take().status==
         execution_projection::BridgeTakeStatusV1::Invalid);

  execution_projection::OwnedIngressBridgeV1 bridge(2);
  assert(bridge.healthy());
  assert(bridge.bind_producer()==
         execution_projection::BridgeBindStatusV1::WrongThread);
  assert(bridge.try_take().status==
         execution_projection::BridgeTakeStatusV1::Empty);
  execution_projection::BackgroundIngressResolverV1 owner_resolver(
      outbox,*manifest,registry);
  const auto wrong_provenance=owner_resolver.resolve(completions[0]);
  assert(wrong_provenance.status==execution_projection::ResolveStatusV1::Resolved);
  assert(bridge.try_publish(wrong_provenance)==
         execution_projection::BridgePublishStatusV1::WrongThread);
  std::atomic<bool> full{},drained{};
  std::atomic<std::uint64_t> sampled_publish_ns{};
  std::thread producer([&] {
    execution_projection::BackgroundIngressResolverV1 resolver(
        outbox,*manifest,registry);
    assert(bridge.bind_producer()==
           execution_projection::BridgeBindStatusV1::Bound);
    assert(bridge.bind_producer()==
           execution_projection::BridgeBindStatusV1::Bound);
    assert(bridge.try_take().status==
           execution_projection::BridgeTakeStatusV1::WrongThread);
    assert(bridge.try_publish(wrong_provenance)==
           execution_projection::BridgePublishStatusV1::WrongThread);
    assert(bridge.try_publish({execution_projection::ResolveStatusV1::Rejected,{}})==
           execution_projection::BridgePublishStatusV1::NotResolved);
    for (std::size_t i=0;i<completions.size();++i) {
      const auto resolved=resolver.resolve(completions[i]);
      assert(resolved.status==execution_projection::ResolveStatusV1::Resolved);
      if (i<2) {
        const auto before=std::chrono::steady_clock::now();
        const auto published=bridge.try_publish(resolved);
        const auto after=std::chrono::steady_clock::now();
        assert(published==execution_projection::BridgePublishStatusV1::Accepted);
        if (i==0) sampled_publish_ns.store(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                after-before).count(),std::memory_order_release);
      }
      else {
        assert(bridge.try_publish(resolved)==
               execution_projection::BridgePublishStatusV1::Full);
        full.store(true,std::memory_order_release);
        wait_for(drained);
        assert(bridge.try_publish(resolved)==
               execution_projection::BridgePublishStatusV1::Accepted);
      }
    }
  });
  wait_for(full);
  std::thread outsider([&] {
    assert(bridge.bind_producer()==
           execution_projection::BridgeBindStatusV1::WrongThread);
    assert(bridge.pending()==2);
  });
  outsider.join();
  trading_sim::PreallocatedRiskOmsV1 state(1,1,1,1,1,1,2,1);
  assert(state.seal());
  execution_projection::AppliedIngressProjectionV1 projection(state,stream,file);
  count_allocation=true;
  execution_projection::BridgeTakeResultV1 first;
  const bool trace_bridge=std::getenv("GTRADER_SPSC_TRACE_WINDOW")!=nullptr;
  if (trace_bridge) {
    constexpr char begin[]="GTRADER_SPSC_BEGIN:bridge_take_apply\n";
    (void)::write(STDERR_FILENO,begin,sizeof begin-1);
    if (std::getenv("GTRADER_SPSC_TRACE_INJECT_IO")) {
      const int descriptor=::open("/dev/null",O_RDONLY);
      if (descriptor>=0) ::close(descriptor);
    }
  }
  const auto sampled_take_start=std::chrono::steady_clock::now();
  {
    runtime::HotPathIoScopeV1 guard;
    first=bridge.try_take();
    assert(first.status==execution_projection::BridgeTakeStatusV1::Taken &&
           first.event);
    assert(projection.apply(*first.event).status==
           execution_projection::ApplyIngressStatusV1::ClassifiedNoEconomic);
  }
  const auto sampled_take_end=std::chrono::steady_clock::now();
  if (trace_bridge) {
    constexpr char end[]="GTRADER_SPSC_END:bridge_take_apply\n";
    (void)::write(STDERR_FILENO,end,sizeof end-1);
  }
  count_allocation=false;
  assert(allocation_count==0);
  drained.store(true,std::memory_order_release);
  producer.join();
  assert(bridge.pending()==2);
  for (std::uint64_t sequence=2;sequence<=3;++sequence) {
    const auto next=bridge.try_take();
    assert(next.status==execution_projection::BridgeTakeStatusV1::Taken &&
           next.event);
    const auto applied=projection.apply(*next.event);
    assert(applied.status==
           execution_projection::ApplyIngressStatusV1::ClassifiedNoEconomic &&
           applied.cut && applied.cut->source.prefix.sequence==sequence);
  }
  assert(bridge.pending()==0 && bridge.try_take().status==
         execution_projection::BridgeTakeStatusV1::Empty);
  if (std::getenv("GTRADER_SPSC_BENCHMARK_SAMPLE")) {
    const auto take_ns=std::chrono::duration_cast<std::chrono::nanoseconds>(
        sampled_take_end-sampled_take_start).count();
    std::fprintf(stderr,
        "{\"scenario\":\"bridge\",\"capacity\":2,\"iterations\":1,"
        "\"transport_ns\":%llu,\"durable_ns\":0,\"gateway_ns\":0,"
        "\"allocations\":%zu}\n",
        static_cast<unsigned long long>(
            sampled_publish_ns.load(std::memory_order_acquire)+take_ns),
        allocation_count);
  }
  std::filesystem::remove_all(dir);
}
