#include <gtrader/source_retirement/retirement_readiness_v1.hpp>
#include <gtrader/source_retirement/retirement_history_v1.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <filesystem>
#include <fcntl.h>
#include <string>
#include <utility>
#include <unistd.h>

int main() {
  using namespace gtrader;
  namespace fs=std::filesystem;
  std::string pattern="/tmp/gtrader-retirement-ready-XXXXXX";
  assert(::mkdtemp(pattern.data()));
  const fs::path dir(pattern);
  const execution::IngressStreamV1 old_stream{1,90,7,42};
  const execution::IngressStreamV1 next_stream{1,90,7,43};
  const auto old_path=dir/"old.gtw",next_path=dir/"next.gtw";
  const auto registry_path=dir/"sources.gts";
  const auto manifest_path=dir/"sources.gtm";
  const auto producer_path=dir/"old.gtp";
  const auto terminal_path=dir/"old.gtt";
  {
    execution::ExecutionIngressJournal old_source(old_path,old_stream);
    execution::ExecutionIngressJournal next_source(next_path,next_stream);
    execution_flow::DurableIngressSourceRegistry registry(registry_path);
    assert(old_source.healthy() && next_source.healthy());
    assert(registry.register_source(next_source));
    assert(registry.register_source(old_source));
    assert(execution_flow::DurableSourceManifestV1::publish(
        manifest_path,1,registry,{old_stream,next_stream}));
    gateway_sim::SimulatedProducerEpochV1 producer(
        producer_path,old_source,registry);
    assert(producer.send_non_economic({1,1,7,90,1,1,1,1}).ack==
           execution::AckLevel::BusinessApplied);
    const auto terminal=gateway_sim::SimulatedTerminalCandidateV1::publish(
        terminal_path,old_source,registry,1);
    assert(terminal && producer.close(*terminal));
  }
  {
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover(
        manifest_path);
    assert(registry.healthy() && manifest && manifest->matches(registry));
    risk::DurableQuantityRiskLedgerV1 risk(dir/"risk.grk",*manifest,registry);
    assert(risk.healthy());
    execution::ExecutionIngressJournal old_source(
        old_path,old_stream,{},execution::IngressOpenMode::RecoverExisting);
    execution::ExecutionIngressJournal next_source(
        next_path,next_stream,{},execution::IngressOpenMode::RecoverExisting);
    gateway_sim::SimulatedProducerEpochV1 producer(
        producer_path,old_source,registry,
        gateway_sim::SimulatedProducerOpenModeV1::RecoverExisting);
    const auto terminal=gateway_sim::SimulatedTerminalCandidateV1::recover(
        terminal_path);
    oms::DurableReservationLedger oms(dir/"orders.omj");
    risk::DurableRiskConsumerCheckpointV1 risk_checkpoint(
        dir/"risk.grcp",77);
    positions::DurablePositionCheckpointV2 position_checkpoint(
        dir/"position.gpc2",78);
    assert(old_source.healthy() && next_source.healthy() && terminal &&
           producer.closed_and_matches(*terminal) && oms.healthy());
    assert(risk_checkpoint.capture(*manifest,registry,risk,oms,
        {&next_source,&old_source},{}));
    assert(position_checkpoint.capture(1,*manifest,registry,oms,{},
        {&next_source,&old_source}));
    assert(position_checkpoint.verify(*manifest,registry,oms,{},
        {&next_source,&old_source}));
    assert(!position_checkpoint.verify(*manifest,registry,oms,{},
        {&old_source,&next_source}));
    const source_retirement::RetirementReadinessInputsV1 inputs{
        *manifest,registry,old_source,*terminal,producer,oms,risk,
        risk_checkpoint,position_checkpoint,{&next_source,&old_source},{},{}};
    const auto observed=source_retirement::RetirementReadinessV1::capture(inputs);
    assert(observed && observed->matches_exact(inputs));
    const auto transition=source_retirement::DurableRetirementTransitionV1::
        publish(dir/"transition.gtrt",*observed,inputs);
    assert(transition);
    const source_retirement::RetirementHistoryInputsV1 history_inputs{
        *manifest,registry,old_source,*terminal,producer,
        {&next_source,&old_source}};
    assert(source_retirement::validates_retirement_history_v1(
        *transition,history_inputs));
    auto incomplete=inputs;
    incomplete.sources.pop_back();
    assert(!source_retirement::RetirementReadinessV1::capture(incomplete));
    auto reordered=inputs;
    std::swap(reordered.sources[0],reordered.sources[1]);
    assert(!source_retirement::RetirementReadinessV1::capture(reordered));
    assert(next_source.append_non_economic({2,1,7,90,1,1,1,1}).ack==
           execution::AckLevel::BusinessApplied);
    assert(!observed->matches_exact(inputs));
    assert(!source_retirement::RetirementReadinessV1::capture(inputs));
    assert(risk_checkpoint.capture(*manifest,registry,risk,oms,
        {&next_source,&old_source},{}));
    assert(position_checkpoint.capture(1,*manifest,registry,oms,{},
        {&next_source,&old_source}));
    const auto reopened=source_retirement::DurableRetirementTransitionV1::
        recover_bound(transition->path(),transition->bound_cut());
    assert(reopened && source_retirement::validates_retirement_history_v1(
        *reopened,history_inputs));
    const execution::IngressStreamV1 third_stream{1,90,7,44};
    execution::ExecutionIngressJournal third_source(dir/"third.gtw",third_stream);
    assert(third_source.healthy() && registry.register_source(third_source));
    auto expanded=history_inputs;
    expanded.current_sources.push_back(&third_source);
    assert(!source_retirement::validates_retirement_history_v1(
        *reopened,history_inputs));
    assert(source_retirement::validates_retirement_history_v1(
        *reopened,expanded));
    const int checkpoint_fd=::open(risk_checkpoint.path().c_str(),O_RDWR);
    assert(checkpoint_fd>=0);
    std::uint8_t first{};
    assert(::pread(checkpoint_fd,&first,1,0)==1);
    const std::uint8_t changed=first^0x7fU;
    assert(::pwrite(checkpoint_fd,&changed,1,0)==1 &&
           ::fsync(checkpoint_fd)==0);
    assert(!source_retirement::validates_retirement_history_v1(
        *reopened,expanded));
    assert(::pwrite(checkpoint_fd,&first,1,0)==1 &&
           ::fsync(checkpoint_fd)==0);
    assert(::close(checkpoint_fd)==0);
    assert(source_retirement::validates_retirement_history_v1(
        *reopened,expanded));
    assert(old_source.append_non_economic({2,1,7,90,2,1,1,1}).ack==
           execution::AckLevel::BusinessApplied);
    assert(!source_retirement::validates_retirement_history_v1(
        *reopened,expanded));
  }
  fs::remove_all(dir);
}
