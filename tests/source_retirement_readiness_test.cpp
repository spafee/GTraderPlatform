#include <gtrader/source_retirement/retirement_readiness_v1.hpp>
#include <gtrader/source_retirement/retirement_history_v1.hpp>
#include <gtrader/source_retirement/successor_manifest_v1.hpp>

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
    assert(registry.register_source(old_source));
    const auto first=execution_flow::DurableSourceManifestV1::publish(
        dir/"first.gtm",1,registry,{old_stream});
    assert(first && registry.register_source(next_source));
    assert(execution_flow::DurableSourceManifestV1::publish_next(
        manifest_path,2,registry,{old_stream,next_stream},*first));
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
    const auto first_manifest=execution_flow::DurableSourceManifestV1::recover(
        dir/"first.gtm");
    assert(first_manifest);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover_next(
        manifest_path,*first_manifest,registry);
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
        {&old_source,&next_source},{}));
    assert(position_checkpoint.capture(1,*manifest,registry,oms,{},
        {&old_source,&next_source}));
    assert(position_checkpoint.verify(*manifest,registry,oms,{},
        {&old_source,&next_source}));
    assert(!position_checkpoint.verify(*manifest,registry,oms,{},
        {&next_source,&old_source}));
    const source_retirement::RetirementReadinessInputsV1 inputs{
        *manifest,registry,old_source,*terminal,producer,oms,risk,
        risk_checkpoint,position_checkpoint,{&old_source,&next_source},{},{}};
    const auto observed=source_retirement::RetirementReadinessV1::capture(inputs);
    assert(observed && observed->matches_exact(inputs));
    const auto transition=source_retirement::DurableRetirementTransitionV1::
        publish(dir/"transition.gtrt",*observed,inputs);
    assert(transition);
    const source_retirement::RetirementHistoryInputsV1 history_inputs{
        *manifest,registry,old_source,*terminal,producer,
        {&old_source,&next_source}};
    assert(source_retirement::validates_retirement_history_v1(
        *transition,history_inputs));
    const auto successor=source_retirement::DurableSuccessorManifestV1::publish(
        dir/"successor.gtm4",*transition,history_inputs,inputs);
    assert(successor);
    assert(successor->state(old_stream,history_inputs,inputs)==
           source_retirement::RetirementSourceStateV1::RetiredHistory);
    assert(successor->state(next_stream,history_inputs,inputs)==
           source_retirement::RetirementSourceStateV1::Active);
    const auto recovered_successor=
        source_retirement::DurableSuccessorManifestV1::recover(
            dir/"successor.gtm4",*transition,history_inputs);
    assert(recovered_successor &&
        recovered_successor->state(old_stream,history_inputs,inputs)==
            source_retirement::RetirementSourceStateV1::RetiredHistory);
    const auto moving=source_retirement::DurableSuccessorManifestV1::publish(
        dir/"moving.gtm4",*transition,history_inputs,inputs,[&](int) {
          assert(next_source.append_non_economic({1,1,7,90,1,1,1,1}).ack==
                 execution::AckLevel::BusinessApplied);
          assert(risk_checkpoint.capture(*manifest,registry,risk,oms,
              {&old_source,&next_source},{}));
          assert(position_checkpoint.capture(1,*manifest,registry,oms,{},
              {&old_source,&next_source}));
          return 0;
        });
    assert(!moving);
    assert(!source_retirement::DurableSuccessorManifestV1::recover(
        dir/"moving.gtm4",*transition,history_inputs));
    fs::rename(dir/"successor.gtm4",dir/"successor.saved");
    fs::copy_file(dir/"successor.saved",dir/"successor.gtm4");
    assert(recovered_successor->state(old_stream,history_inputs,inputs)==
           source_retirement::RetirementSourceStateV1::Unavailable);
    fs::remove(dir/"successor.gtm4");
    fs::rename(dir/"successor.saved",dir/"successor.gtm4");
    assert(recovered_successor->state(old_stream,history_inputs,inputs)==
           source_retirement::RetirementSourceStateV1::RetiredHistory);
    auto incomplete=inputs;
    incomplete.sources.pop_back();
    assert(!source_retirement::RetirementReadinessV1::capture(incomplete));
    auto reordered=inputs;
    std::swap(reordered.sources[0],reordered.sources[1]);
    assert(!source_retirement::RetirementReadinessV1::capture(reordered));
    assert(next_source.append_non_economic({2,1,7,90,2,1,1,1}).ack==
           execution::AckLevel::BusinessApplied);
    assert(recovered_successor->state(old_stream,history_inputs,inputs)==
           source_retirement::RetirementSourceStateV1::RetirementPending);
    const std::uint8_t bad_journal_byte{0x7f};
    const auto risk_size=fs::file_size(risk.path());
    const int mutated_risk=::open(risk.path().c_str(),O_RDWR);
    assert(mutated_risk>=0);
    assert(::pwrite(mutated_risk,&bad_journal_byte,1,
                    static_cast<off_t>(risk_size))==1 &&
           ::fsync(mutated_risk)==0);
    const auto damaged_risk=recovered_successor->inspect(
        old_stream,history_inputs,inputs);
    assert(damaged_risk.state==
               source_retirement::RetirementSourceStateV1::Unavailable &&
           damaged_risk.reason==
               source_retirement::RetirementSourceReasonV1::CurrentJournalInvalid &&
           damaged_risk.artifact==risk.path());
    assert(::ftruncate(mutated_risk,static_cast<off_t>(risk_size))==0 &&
           ::fsync(mutated_risk)==0 && ::close(mutated_risk)==0);
    assert(recovered_successor->state(old_stream,history_inputs,inputs)==
           source_retirement::RetirementSourceStateV1::RetirementPending);
    assert(recovered_successor->state(next_stream,history_inputs,inputs)==
           source_retirement::RetirementSourceStateV1::RetirementPending);
    const auto oms_size=fs::file_size(oms.path());
    const int mutated_oms=::open(oms.path().c_str(),O_RDWR);
    assert(mutated_oms>=0);
    assert(::pwrite(mutated_oms,&bad_journal_byte,1,
                    static_cast<off_t>(oms_size))==1 &&
           ::fsync(mutated_oms)==0);
    const auto damaged_oms=recovered_successor->inspect(
        old_stream,history_inputs,inputs);
    assert(damaged_oms.state==
               source_retirement::RetirementSourceStateV1::Unavailable &&
           damaged_oms.reason==
               source_retirement::RetirementSourceReasonV1::CurrentJournalInvalid &&
           damaged_oms.artifact==oms.path());
    assert(::ftruncate(mutated_oms,static_cast<off_t>(oms_size))==0 &&
           ::fsync(mutated_oms)==0 && ::close(mutated_oms)==0);
    assert(recovered_successor->state(old_stream,history_inputs,inputs)==
           source_retirement::RetirementSourceStateV1::RetirementPending);
    auto invalid_corrections=inputs;
    invalid_corrections.risk_corrections.emplace_back(nullptr,nullptr);
    const auto invalid_input=recovered_successor->inspect(
        old_stream,history_inputs,invalid_corrections);
    assert(invalid_input.state==
               source_retirement::RetirementSourceStateV1::Unavailable &&
           invalid_input.reason==
               source_retirement::RetirementSourceReasonV1::CurrentInputsInvalid);
    const auto pending_reopen=
        source_retirement::DurableSuccessorManifestV1::recover(
            dir/"successor.gtm4",*transition,history_inputs);
    assert(pending_reopen &&
        pending_reopen->state(old_stream,history_inputs,inputs)==
            source_retirement::RetirementSourceStateV1::RetirementPending);
    assert(!observed->matches_exact(inputs));
    assert(!source_retirement::RetirementReadinessV1::capture(inputs));
    assert(risk_checkpoint.capture(*manifest,registry,risk,oms,
        {&old_source,&next_source},{}));
    assert(position_checkpoint.capture(1,*manifest,registry,oms,{},
        {&old_source,&next_source}));
    assert(recovered_successor->state(old_stream,history_inputs,inputs)==
           source_retirement::RetirementSourceStateV1::RetiredHistory);
    assert(recovered_successor->state(next_stream,history_inputs,inputs)==
           source_retirement::RetirementSourceStateV1::Active);
    const auto complete_reopen=
        source_retirement::DurableSuccessorManifestV1::recover(
            dir/"successor.gtm4",*transition,history_inputs);
    assert(complete_reopen &&
        complete_reopen->state(old_stream,history_inputs,inputs)==
            source_retirement::RetirementSourceStateV1::RetiredHistory);
    const auto checkpoint_size=fs::file_size(risk_checkpoint.path());
    const int appended_checkpoint_fd=::open(risk_checkpoint.path().c_str(),O_RDWR);
    assert(appended_checkpoint_fd>=0);
    const std::uint8_t invalid_frame{0x7f};
    assert(::pwrite(appended_checkpoint_fd,&invalid_frame,1,
                    static_cast<off_t>(checkpoint_size))==1 &&
           ::fsync(appended_checkpoint_fd)==0);
    assert(recovered_successor->state(old_stream,history_inputs,inputs)==
           source_retirement::RetirementSourceStateV1::Unavailable);
    const auto damaged=recovered_successor->inspect(
        old_stream,history_inputs,inputs);
    assert(damaged.reason==
           source_retirement::RetirementSourceReasonV1::RiskCheckpointInvalid &&
           damaged.artifact==risk_checkpoint.path());
    assert(::ftruncate(appended_checkpoint_fd,
                       static_cast<off_t>(checkpoint_size))==0 &&
           ::fsync(appended_checkpoint_fd)==0 &&
           ::close(appended_checkpoint_fd)==0);
    assert(recovered_successor->state(old_stream,history_inputs,inputs)==
           source_retirement::RetirementSourceStateV1::RetiredHistory);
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
    assert(recovered_successor->state(old_stream,expanded,inputs)==
           source_retirement::RetirementSourceStateV1::Unavailable);
    const int checkpoint_fd=::open(risk_checkpoint.path().c_str(),O_RDWR);
    assert(checkpoint_fd>=0);
    std::uint8_t first{};
    assert(::pread(checkpoint_fd,&first,1,0)==1);
    const std::uint8_t changed=first^0x7fU;
    assert(::pwrite(checkpoint_fd,&changed,1,0)==1 &&
           ::fsync(checkpoint_fd)==0);
    assert(!source_retirement::validates_retirement_history_v1(
        *reopened,expanded));
    assert(recovered_successor->state(old_stream,expanded,inputs)==
           source_retirement::RetirementSourceStateV1::Unavailable);
    assert(::pwrite(checkpoint_fd,&first,1,0)==1 &&
           ::fsync(checkpoint_fd)==0);
    assert(::close(checkpoint_fd)==0);
    assert(source_retirement::validates_retirement_history_v1(
        *reopened,expanded));
    assert(old_source.append_non_economic({2,1,7,90,2,1,1,1}).ack==
           execution::AckLevel::BusinessApplied);
    assert(!source_retirement::validates_retirement_history_v1(
        *reopened,expanded));
    assert(recovered_successor->state(old_stream,expanded,inputs)==
           source_retirement::RetirementSourceStateV1::Unavailable);
  }
  fs::remove_all(dir);
}
