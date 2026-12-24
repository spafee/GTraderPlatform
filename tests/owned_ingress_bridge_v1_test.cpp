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
#include <string_view>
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
      *manifest,registry);
  // A journal ACK alone cannot bind an economic event to an in-memory order.
  auto foreign=completions[0];
  ++foreign.cut->stream.epoch;
  assert(owner_resolver.resolve(foreign).status==execution_projection::ResolveStatusV1::Unavailable);
  auto unbound=completions[0];
  unbound.economic=true;
  unbound.status=execution::AsyncIngressCompletionStatusV1::BusinessApplied;
  assert(owner_resolver.resolve(unbound).status==execution_projection::ResolveStatusV1::Unavailable);
  const auto wrong_provenance=owner_resolver.resolve(completions[0]);
  assert(wrong_provenance.status==execution_projection::ResolveStatusV1::Resolved);
  assert(bridge.try_publish(wrong_provenance)==
         execution_projection::BridgePublishStatusV1::WrongThread);
  std::atomic<bool> full{},drained{};
  std::thread producer([&] {
    execution_projection::BackgroundIngressResolverV1 resolver(
        *manifest,registry);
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
        const auto published=bridge.try_publish(resolved);
        assert(published==execution_projection::BridgePublishStatusV1::Accepted);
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
  const auto* trace_window=std::getenv("GTRADER_SPSC_TRACE_WINDOW");
  const bool trace_bridge=trace_window &&
      std::string_view(trace_window)=="bridge_take_apply";
  if (trace_bridge) {
    constexpr char begin[]="GTRADER_SPSC_BEGIN:bridge_take_apply\n";
    assert(::write(STDERR_FILENO,begin,sizeof begin-1)==
           static_cast<ssize_t>(sizeof begin-1));
    if (std::getenv("GTRADER_SPSC_TRACE_INJECT_IO")) {
      const int descriptor=::open("/dev/null",O_RDONLY);
      if (descriptor>=0) ::close(descriptor);
    }
  }
  {
    runtime::HotPathIoScopeV1 guard;
    first=bridge.try_take();
    assert(first.status==execution_projection::BridgeTakeStatusV1::Taken &&
           first.event);
    assert(projection.apply(*first.event).status==
           execution_projection::ApplyIngressStatusV1::ClassifiedNoEconomic);
  }
  if (trace_bridge) {
    constexpr char end[]="GTRADER_SPSC_END:bridge_take_apply\n";
    assert(::write(STDERR_FILENO,end,sizeof end-1)==
           static_cast<ssize_t>(sizeof end-1));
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

  trading_sim::PreallocatedRiskOmsV1 revoked_state(1,1,1,1,1,1,2,1);
  assert(revoked_state.seal());
  execution_projection::AppliedIngressProjectionV1 revoked_projection(
      revoked_state,stream,file);
  execution_projection::OwnedIngressBridgeV1 revocation_bridge(3);
  assert(revocation_bridge.healthy());
  assert(revocation_bridge.bind_authority(revoked_projection)==
         execution_projection::BridgeBindStatusV1::Bound);
  std::atomic<std::uint64_t> captured_generation{};
  std::thread revoking_producer([&] {
    assert(revocation_bridge.bind_producer()==
           execution_projection::BridgeBindStatusV1::Bound);
    execution_projection::BackgroundIngressResolverV1 resolver(
        *manifest,registry);
    const auto generation=revocation_bridge.capture_authority_generation();
    assert(generation==1);
    captured_generation.store(generation,std::memory_order_release);
    const auto first=resolver.resolve(completions[0]);
    const auto stale=resolver.resolve(completions[1]);
    const auto overflow=resolver.resolve(completions[2]);
    assert(first.status==execution_projection::ResolveStatusV1::Resolved &&
           stale.status==execution_projection::ResolveStatusV1::Resolved &&
           overflow.status==execution_projection::ResolveStatusV1::Resolved);
    assert(revocation_bridge.try_publish(first,generation)==
           execution_projection::BridgePublishStatusV1::Accepted);
    assert(revocation_bridge.try_publish_revocation(stream,file,generation)==
           execution_projection::BridgePublishStatusV1::Accepted);
    assert(revocation_bridge.try_publish(stale,generation)==
           execution_projection::BridgePublishStatusV1::Accepted);
    assert(revocation_bridge.try_publish(overflow,generation)==
           execution_projection::BridgePublishStatusV1::Full);
    assert(revocation_bridge.finish_producing());
  });
  revoking_producer.join();
  const auto before_revoke=revocation_bridge.try_take();
  assert(before_revoke.status==execution_projection::BridgeTakeStatusV1::Taken &&
         before_revoke.event && !before_revoke.revocation);
  assert(revoked_projection.apply(*before_revoke.event).status==
         execution_projection::ApplyIngressStatusV1::ClassifiedNoEconomic);
  const bool trace_revocation=trace_window &&
      std::string_view(trace_window)=="bridge_revocation_apply";
  if (trace_revocation) {
    constexpr char begin[]="GTRADER_SPSC_BEGIN:bridge_revocation_apply\n";
    assert(::write(STDERR_FILENO,begin,sizeof begin-1)==
           static_cast<ssize_t>(sizeof begin-1));
    if (std::getenv("GTRADER_SPSC_TRACE_INJECT_IO")) {
      const int descriptor=::open("/dev/null",O_RDONLY);
      if (descriptor>=0) ::close(descriptor);
    }
  }
  const auto revoke=revocation_bridge.try_take();
  assert(revoke.status==execution_projection::BridgeTakeStatusV1::Taken &&
         revoke.revocation && !revoke.event &&
         revoke.revocation->authority_generation==
             captured_generation.load(std::memory_order_acquire));
  assert(revoked_projection.revoke_authority(*revoke.revocation));
  assert(!revoked_projection.applied_cut());
  const auto after_revoke=revocation_bridge.try_take();
  assert(after_revoke.status==execution_projection::BridgeTakeStatusV1::Taken &&
         after_revoke.event && !after_revoke.revocation);
  const auto stale_apply=revoked_projection.apply(*after_revoke.event);
  assert(stale_apply.status==
         execution_projection::ApplyIngressStatusV1::RevokedCredential &&
         !stale_apply.cut && revoked_state.position_lots(1,10,99)==0);
  assert(revoked_projection.apply(*after_revoke.event).status==
         execution_projection::ApplyIngressStatusV1::RevokedCredential);
  if (trace_revocation) {
    constexpr char end[]="GTRADER_SPSC_END:bridge_revocation_apply\n";
    assert(::write(STDERR_FILENO,end,sizeof end-1)==
           static_cast<ssize_t>(sizeof end-1));
  }
  assert(revocation_bridge.drained());

  trading_sim::PreallocatedRiskOmsV1 overflow_state(1,1,1,1,1,1,2,1);
  assert(overflow_state.seal());
  execution_projection::AppliedIngressProjectionV1 overflow_projection(
      overflow_state,stream,file);
  execution_projection::OwnedIngressBridgeV1 overflow_bridge(2);
  assert(overflow_bridge.bind_authority(overflow_projection)==
         execution_projection::BridgeBindStatusV1::Bound);
  std::thread overflow_producer([&] {
    assert(overflow_bridge.bind_producer()==
           execution_projection::BridgeBindStatusV1::Bound);
    execution_projection::BackgroundIngressResolverV1 resolver(
        *manifest,registry);
    const auto generation=overflow_bridge.capture_authority_generation();
    const auto event=resolver.resolve(completions[0]);
    const auto second_event=resolver.resolve(completions[1]);
    assert(event.status==execution_projection::ResolveStatusV1::Resolved &&
           second_event.status==execution_projection::ResolveStatusV1::Resolved);
    assert(overflow_bridge.try_publish(event,generation)==
           execution_projection::BridgePublishStatusV1::Accepted);
    assert(overflow_bridge.try_publish(second_event,generation)==
           execution_projection::BridgePublishStatusV1::Accepted);
    assert(overflow_bridge.try_publish_revocation(stream,file,generation)==
           execution_projection::BridgePublishStatusV1::Full);
    assert(!overflow_bridge.finish_producing());
  });
  overflow_producer.join();
  const auto retained_before_fault=overflow_bridge.try_take();
  assert(retained_before_fault.status==
             execution_projection::BridgeTakeStatusV1::Taken &&
         retained_before_fault.event &&
         overflow_projection.apply(*retained_before_fault.event,
             retained_before_fault.authority_generation).status==
             execution_projection::ApplyIngressStatusV1::ClassifiedNoEconomic);
  const auto second_before_fault=overflow_bridge.try_take();
  assert(second_before_fault.status==
             execution_projection::BridgeTakeStatusV1::Taken &&
         second_before_fault.event &&
         overflow_projection.apply(*second_before_fault.event,
             second_before_fault.authority_generation).status==
             execution_projection::ApplyIngressStatusV1::ClassifiedNoEconomic);
  const auto overflow_revocation=overflow_bridge.try_take();
  assert(overflow_revocation.status==
             execution_projection::BridgeTakeStatusV1::Taken &&
         overflow_revocation.revocation &&
         overflow_projection.revoke_authority(*overflow_revocation.revocation));
  assert(overflow_projection.authority_generation()==2 &&
         !overflow_projection.applied_cut());
  assert(overflow_bridge.try_take().status==
         execution_projection::BridgeTakeStatusV1::ProducerFaulted);
  assert(overflow_state.position_lots(1,10,99)==0);
  if (std::getenv("GTRADER_SPSC_BENCHMARK_SAMPLE")) {
    const auto* count_text=std::getenv("GTRADER_SPSC_BENCHMARK_ITERATIONS");
    char* end=nullptr;
    const auto iterations=count_text ? std::strtoull(count_text,&end,10) : 1;
    assert(iterations>0 && iterations<=10000 &&
           (!count_text || (end && !*end)));
    execution_projection::OwnedIngressBridgeV1 measured(2);
    assert(measured.healthy());
    std::atomic<bool> ready{},go{};
    std::atomic<std::uint64_t> publish_total{};
    std::thread measured_producer([&] {
      execution_projection::BackgroundIngressResolverV1 resolver(
          *manifest,registry);
      const auto resolved=resolver.resolve(completions[2]);
      assert(resolved.status==execution_projection::ResolveStatusV1::Resolved);
      assert(measured.bind_producer()==execution_projection::BridgeBindStatusV1::Bound);
      ready.store(true,std::memory_order_release);
      wait_for(go);
      std::uint64_t elapsed{};
      for (std::uint64_t count=0;count<iterations;) {
        const auto start=std::chrono::steady_clock::now();
        const auto status=measured.try_publish(resolved);
        const auto finish=std::chrono::steady_clock::now();
        if (status==execution_projection::BridgePublishStatusV1::Accepted) {
          elapsed+=std::chrono::duration_cast<std::chrono::nanoseconds>(
              finish-start).count();
          ++count;
        } else {
          assert(status==execution_projection::BridgePublishStatusV1::Full);
          std::this_thread::yield();
        }
      }
      publish_total.store(elapsed,std::memory_order_release);
    });
    wait_for(ready);
    allocation_count=0;
    count_allocation=true;
    const auto batch_start=std::chrono::steady_clock::now();
    go.store(true,std::memory_order_release);
    std::uint64_t take_total{};
    for (std::uint64_t count=0;count<iterations;) {
      const auto start=std::chrono::steady_clock::now();
      const auto taken=measured.try_take();
      if (taken.status==execution_projection::BridgeTakeStatusV1::Taken) {
        assert(taken.event);
        assert(projection.apply(*taken.event).status==
               execution_projection::ApplyIngressStatusV1::Replay);
        const auto finish=std::chrono::steady_clock::now();
        take_total+=std::chrono::duration_cast<std::chrono::nanoseconds>(
            finish-start).count();
        ++count;
      } else {
        assert(taken.status==execution_projection::BridgeTakeStatusV1::Empty);
        std::this_thread::yield();
      }
    }
    const auto batch_end=std::chrono::steady_clock::now();
    count_allocation=false;
    measured_producer.join();
    assert(measured.pending()==0);
    const auto publish_ns=publish_total.load(std::memory_order_acquire);
    const auto batch_ns=std::chrono::duration_cast<std::chrono::nanoseconds>(
        batch_end-batch_start).count();
    std::fprintf(stderr,
        "{\"scenario\":\"bridge\",\"capacity\":2,"
        "\"iterations\":%llu,\"transport_ns\":%llu,"
        "\"durable_ns\":0,\"gateway_ns\":0,"
        "\"gateway_side_ns\":0,\"allocations\":%zu,"
        "\"publish_ns\":%llu,\"take_apply_ns\":%llu,"
        "\"batch_elapsed_ns\":%llu}\n",
        iterations,static_cast<unsigned long long>(publish_ns+take_total),
        allocation_count,static_cast<unsigned long long>(publish_ns),
        static_cast<unsigned long long>(take_total),
        static_cast<unsigned long long>(batch_ns));
  }
  std::filesystem::remove_all(dir);
}
