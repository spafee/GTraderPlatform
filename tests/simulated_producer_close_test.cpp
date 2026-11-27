#include <gtrader/gateway_sim/simulated_producer_epoch_v1.hpp>

#include <cassert>
#include <cerrno>
#include <filesystem>
#include <fcntl.h>
#include <string>
#include <unistd.h>

int main() {
  namespace fs=std::filesystem;
  using namespace gtrader;
  std::string pattern="/tmp/gtrader-sim-producer-XXXXXX";
  assert(::mkdtemp(pattern.data()));
  const fs::path dir(pattern);
  const auto wal=dir/"source.gtw";
  const auto registry_path=dir/"sources.gts";
  const auto candidate_path=dir/"source.gtt";
  const auto producer_path=dir/"producer.gtp";
  const execution::IngressStreamV1 stream{1,90,7,42};
  {
    execution::ExecutionIngressJournal source(wal,stream);
    execution_flow::DurableIngressSourceRegistry registry(registry_path);
    assert(source.healthy() && registry.register_source(source));
    gateway_sim::SimulatedProducerEpochV1 producer(
        producer_path,source,registry);
    assert(producer.status()==gateway_sim::SimulatedProducerStatusV1::Open);
    gateway_sim::SimulatedProducerEpochV1 concurrent(
        producer_path,source,registry,
        gateway_sim::SimulatedProducerOpenModeV1::RecoverExisting);
    assert(concurrent.status()==
           gateway_sim::SimulatedProducerStatusV1::WriterBusy);
    const runtime::EventEnvelopeV1 first{1,1,7,90,1,1,1,1};
    assert(producer.send_non_economic(first).ack==
           execution::AckLevel::BusinessApplied);
    const auto candidate=gateway_sim::SimulatedTerminalCandidateV1::publish(
        candidate_path,source,registry,1);
    assert(candidate && candidate->matches(source,registry));
    assert(producer.close(*candidate));
    assert(producer.status()==gateway_sim::SimulatedProducerStatusV1::Closed);
    assert(producer.closed_and_matches(*candidate));
    // An in-place change after close must invalidate the live producer object.
    const int producer_fd=::open(producer_path.c_str(),O_RDWR);
    assert(producer_fd>=0);
    std::uint8_t terminal_byte{};
    assert(::pread(producer_fd,&terminal_byte,1,65)==1);
    const std::uint8_t changed_byte=terminal_byte^0x7fU;
    assert(::pwrite(producer_fd,&changed_byte,1,65)==1 &&
           ::fsync(producer_fd)==0);
    assert(!producer.closed_and_matches(*candidate));
    assert(::pwrite(producer_fd,&terminal_byte,1,65)==1 &&
           ::fsync(producer_fd)==0);
    assert(::close(producer_fd)==0);
    assert(producer.closed_and_matches(*candidate));
    const runtime::EventEnvelopeV1 late{2,1,7,90,2,1,1,1};
    assert(producer.send_non_economic(late).status==
           execution::IngressAppendStatus::NotHealthy);
    assert(source.last_durable_sequence()==1);
  }
  {
    execution::ExecutionIngressJournal source(
        wal,stream,{},execution::IngressOpenMode::RecoverExisting);
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto candidate=gateway_sim::SimulatedTerminalCandidateV1::recover(
        candidate_path);
    assert(source.healthy() && registry.healthy() && candidate);
    gateway_sim::SimulatedProducerEpochV1 producer(
        producer_path,source,registry,
        gateway_sim::SimulatedProducerOpenModeV1::RecoverExisting);
    assert(producer.status()==gateway_sim::SimulatedProducerStatusV1::Closed);
    assert(producer.closed_and_matches(*candidate));
    const runtime::EventEnvelopeV1 late{2,1,7,90,2,1,1,1};
    assert(producer.send_non_economic(late).status==
           execution::IngressAppendStatus::NotHealthy);
    // A direct Ingress bypass is detected as invalid terminal evidence.
    assert(source.append_non_economic(late).ack==
           execution::AckLevel::BusinessApplied);
    assert(!producer.closed_and_matches(*candidate));
  }
  {
    const execution::IngressStreamV1 other{1,91,8,43};
    execution::ExecutionIngressJournal source(dir/"other.gtw",other);
    execution_flow::DurableIngressSourceRegistry registry(dir/"other.gts");
    assert(source.healthy() && registry.register_source(source));
    const auto path=dir/"other.gtp";
    gateway_sim::SimulatedProducerEpochV1 producer(path,source,registry);
    assert(producer.status()==gateway_sim::SimulatedProducerStatusV1::Open);
    const runtime::EventEnvelopeV1 first{1,1,8,91,1,1,1,1};
    assert(producer.send_non_economic(first).ack==
           execution::AckLevel::BusinessApplied);
    const auto candidate=gateway_sim::SimulatedTerminalCandidateV1::publish(
        dir/"other.gtt",source,registry,1);
    assert(candidate);
    assert(!producer.close(*candidate,
        [](int) { errno=EIO; return -1; }));
    assert(producer.status()==gateway_sim::SimulatedProducerStatusV1::IoError);
    assert(producer.send_non_economic(first).status==
           execution::IngressAppendStatus::NotHealthy);
  }
  {
    const execution::IngressStreamV1 other{1,91,8,43};
    execution::ExecutionIngressJournal source(
        dir/"other.gtw",other,{},execution::IngressOpenMode::RecoverExisting);
    execution_flow::DurableIngressSourceRegistry registry(
        dir/"other.gts",execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto candidate=gateway_sim::SimulatedTerminalCandidateV1::recover(
        dir/"other.gtt");
    assert(source.healthy() && registry.healthy() && candidate);
    gateway_sim::SimulatedProducerEpochV1 recovered(
        dir/"other.gtp",source,registry,
        gateway_sim::SimulatedProducerOpenModeV1::RecoverExisting);
    assert(recovered.status()==gateway_sim::SimulatedProducerStatusV1::Closed);
    assert(recovered.closed_and_matches(*candidate));
  }
  {
    const execution::IngressStreamV1 racing{1,92,9,44};
    execution::ExecutionIngressJournal source(dir/"racing.gtw",racing);
    execution_flow::DurableIngressSourceRegistry registry(dir/"racing.gts");
    assert(source.healthy() && registry.register_source(source));
    gateway_sim::SimulatedProducerEpochV1 producer(
        dir/"racing.gtp",source,registry);
    assert(producer.status()==gateway_sim::SimulatedProducerStatusV1::Open);
    const runtime::EventEnvelopeV1 first{1,1,9,92,1,1,1,1};
    const runtime::EventEnvelopeV1 late{2,1,9,92,2,1,1,1};
    assert(producer.send_non_economic(first).ack==
           execution::AckLevel::BusinessApplied);
    const auto candidate=gateway_sim::SimulatedTerminalCandidateV1::publish(
        dir/"racing.gtt",source,registry,1);
    assert(candidate);
    assert(!producer.close(*candidate,[&](int fd) {
      assert(source.append_non_economic(late).ack==
             execution::AckLevel::BusinessApplied);
      return ::fsync(fd);
    }));
    assert(producer.status()==gateway_sim::SimulatedProducerStatusV1::Closed);
    assert(!producer.closed_and_matches(*candidate));
    assert(producer.send_non_economic(late).status==
           execution::IngressAppendStatus::NotHealthy);
  }
  {
    const execution::IngressStreamV1 tampered{1,93,10,45};
    execution::ExecutionIngressJournal source(dir/"tampered.gtw",tampered);
    execution_flow::DurableIngressSourceRegistry registry(dir/"tampered.gts");
    assert(source.healthy() && registry.register_source(source));
    gateway_sim::SimulatedProducerEpochV1 producer(
        dir/"tampered.gtp",source,registry);
    assert(producer.send_non_economic({1,1,10,93,1,1,1,1}).ack==
           execution::AckLevel::BusinessApplied);
    const auto candidate=gateway_sim::SimulatedTerminalCandidateV1::publish(
        dir/"tampered.gtt",source,registry,1);
    assert(candidate);
    assert(!producer.close(*candidate,[](int fd) {
      const std::uint8_t changed=0x7f;
      return ::pwrite(fd,&changed,1,65)==1 ? ::fsync(fd) : -1;
    }));
    assert(producer.status()==gateway_sim::SimulatedProducerStatusV1::Closed);
    assert(!producer.closed_and_matches(*candidate));
  }
  fs::remove_all(dir);
}
