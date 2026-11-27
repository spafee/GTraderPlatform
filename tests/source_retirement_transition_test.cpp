#include <gtrader/source_retirement/retirement_transition_v1.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <array>
#include <cerrno>
#include <filesystem>
#include <fcntl.h>
#include <string>
#include <vector>
#include <unistd.h>

int main() {
  using namespace gtrader;
  namespace fs=std::filesystem;
  std::string pattern="/tmp/gtrader-retirement-frame-XXXXXX";
  assert(::mkdtemp(pattern.data()));
  const fs::path dir(pattern);
  const execution::IngressStreamV1 stream{1,90,7,42};
  const auto wal=dir/"source.gtw",registry_path=dir/"sources.gts";
  const auto manifest_path=dir/"sources.gtm",terminal_path=dir/"source.gtt";
  const auto producer_path=dir/"producer.gtp",oms_path=dir/"orders.omj";
  const auto risk_path=dir/"risk.grk",risk_checkpoint_path=dir/"risk.grcp";
  const auto position_path=dir/"position.gpc2";
  const auto frame_path=dir/"retirement.gtrt";
  const auto uncertain_path=dir/"uncertain.gtrt";
  {
    execution::ExecutionIngressJournal source(wal,stream);
    execution_flow::DurableIngressSourceRegistry registry(registry_path);
    assert(source.healthy() && registry.register_source(source));
    assert(execution_flow::DurableSourceManifestV1::publish(
        manifest_path,1,registry,{stream}));
    gateway_sim::SimulatedProducerEpochV1 producer(
        producer_path,source,registry);
    assert(producer.send_non_economic({1,1,7,90,1,1,1,1}).ack==
           execution::AckLevel::BusinessApplied);
    const auto terminal=gateway_sim::SimulatedTerminalCandidateV1::publish(
        terminal_path,source,registry,1);
    assert(terminal && producer.close(*terminal));
  }
  std::array<std::uint64_t,4> published_cut{};
  {
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover(
        manifest_path);
    assert(manifest);
    risk::DurableQuantityRiskLedgerV1 risk(risk_path,*manifest,registry);
    assert(risk.healthy() && risk.set_limit({1,10,99},5));
    execution::ExecutionIngressJournal source(
        wal,stream,{},execution::IngressOpenMode::RecoverExisting);
    gateway_sim::SimulatedProducerEpochV1 producer(
        producer_path,source,registry,
        gateway_sim::SimulatedProducerOpenModeV1::RecoverExisting);
    const auto terminal=gateway_sim::SimulatedTerminalCandidateV1::recover(
        terminal_path);
    oms::DurableReservationLedger oms(oms_path);
    risk::DurableRiskConsumerCheckpointV1 risk_checkpoint(
        risk_checkpoint_path,77);
    positions::DurablePositionCheckpointV2 position(position_path,78);
    assert(risk.healthy() && source.healthy() && terminal && oms.healthy());
    assert(risk_checkpoint.capture(*manifest,registry,risk,oms,{&source},{}));
    assert(position.capture(1,*manifest,registry,oms,{}, {&source}));
    const source_retirement::RetirementReadinessInputsV1 inputs{
        *manifest,registry,source,*terminal,producer,oms,risk,
        risk_checkpoint,position,{&source},{},{}};
    const auto readiness=source_retirement::RetirementReadinessV1::capture(
        inputs);
    assert(readiness);
    const auto published=source_retirement::DurableRetirementTransitionV1::
        publish(frame_path,*readiness,inputs);
    assert(published && published->matches_exact(inputs));
    published_cut=published->bound_cut();
    assert(!source_retirement::DurableRetirementTransitionV1::publish(
        frame_path,*readiness,inputs));
    assert(!source_retirement::DurableRetirementTransitionV1::publish(
        uncertain_path,*readiness,inputs,[](int fd) {
          assert(::fsync(fd)==0);
          errno=EIO;
          return -1;
        }));
  }
  {
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover(
        manifest_path);
    assert(manifest);
    risk::DurableQuantityRiskLedgerV1 risk(
        risk_path,*manifest,registry,risk::RiskJournalOpenModeV1::RecoverExisting);
    execution::ExecutionIngressJournal source(
        wal,stream,{},execution::IngressOpenMode::RecoverExisting);
    gateway_sim::SimulatedProducerEpochV1 producer(
        producer_path,source,registry,
        gateway_sim::SimulatedProducerOpenModeV1::RecoverExisting);
    const auto terminal=gateway_sim::SimulatedTerminalCandidateV1::recover(
        terminal_path);
    oms::DurableReservationLedger oms(oms_path);
    risk::DurableRiskConsumerCheckpointV1 risk_checkpoint(
        risk_checkpoint_path,77,
        risk::RiskConsumerCheckpointOpenModeV1::RecoverExisting);
    positions::DurablePositionCheckpointV2 position(
        position_path,78,positions::PositionCheckpointOpenModeV2::RecoverExisting);
    assert(risk.healthy() && source.healthy() && terminal && oms.healthy());
    const source_retirement::RetirementReadinessInputsV1 inputs{
        *manifest,registry,source,*terminal,producer,oms,risk,
        risk_checkpoint,position,{&source},{},{}};
    const auto recovered=source_retirement::DurableRetirementTransitionV1::
        recover(frame_path,inputs,published_cut);
    assert(recovered && recovered->matches_exact(inputs));
    assert(!source_retirement::DurableRetirementTransitionV1::recover(
        uncertain_path,inputs,{},[](int) {
          errno=EIO;
          return -1;
        }));
    assert(source_retirement::DurableRetirementTransitionV1::recover(
        uncertain_path,inputs));
    const auto saved=dir/"retirement.saved";
    fs::rename(frame_path,saved);
    fs::copy_file(saved,frame_path);
    assert(!recovered->matches_exact(inputs));
    assert(!source_retirement::DurableRetirementTransitionV1::recover(
        frame_path,inputs,published_cut));
    fs::remove(frame_path);
    fs::rename(saved,frame_path);
    assert(recovered->matches_exact(inputs));
    const int fd=::open(frame_path.c_str(),O_RDWR);
    assert(fd>=0);
    std::uint8_t first{};
    assert(::pread(fd,&first,1,0)==1);
    const std::uint8_t changed=first^0x7fU;
    assert(::pwrite(fd,&changed,1,0)==1 && ::fsync(fd)==0);
    assert(!recovered->matches_exact(inputs));
    assert(::pwrite(fd,&first,1,0)==1 && ::fsync(fd)==0);
    assert(::close(fd)==0);
    assert(recovered->matches_exact(inputs));
    assert(risk.set_limit({1,20,99},6));
    assert(risk_checkpoint.capture(*manifest,registry,risk,oms,{&source},{}));
    const auto later=source_retirement::RetirementReadinessV1::capture(inputs);
    assert(later && !recovered->matches_exact(inputs));
    const auto alternate=source_retirement::DurableRetirementTransitionV1::
        publish(dir/"alternate.gtrt",*later,inputs);
    assert(alternate && alternate->bound_cut()[2]==published_cut[2]);
    const auto size=static_cast<std::size_t>(published_cut[2]);
    std::vector<std::uint8_t> replacement(size);
    const int alternate_fd=::open(alternate->path().c_str(),O_RDONLY);
    const int original_fd=::open(frame_path.c_str(),O_RDWR);
    assert(alternate_fd>=0 && original_fd>=0);
    assert(::pread(alternate_fd,replacement.data(),size,0)==
           static_cast<ssize_t>(size));
    assert(::pwrite(original_fd,replacement.data(),size,0)==
           static_cast<ssize_t>(size) && ::fsync(original_fd)==0);
    assert(::close(alternate_fd)==0 && ::close(original_fd)==0);
    assert(!source_retirement::DurableRetirementTransitionV1::recover(
        frame_path,inputs,published_cut));
    assert(source_retirement::DurableRetirementTransitionV1::recover(
        frame_path,inputs)); // Unbound inspection only.
    assert(source.append_non_economic({2,1,7,90,2,1,1,1}).ack==
           execution::AckLevel::BusinessApplied);
    assert(!recovered->matches_exact(inputs));
    assert(!source_retirement::DurableRetirementTransitionV1::recover(
        frame_path,inputs,published_cut));
  }
  fs::remove_all(dir);
}
