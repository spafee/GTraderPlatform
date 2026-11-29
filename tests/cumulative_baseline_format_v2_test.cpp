#include <gtrader/execution_flow/cumulative_baseline_format_v2.hpp>
#include <gtrader/source_retirement/materialized_baseline_v1.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdarg>
#include <cstring>
#include <dlfcn.h>
#include <filesystem>
#include <fcntl.h>
#include <string>
#include <unistd.h>

namespace {
std::atomic<const char*> first_forbidden{nullptr};
std::atomic<const char*> second_forbidden{nullptr};
std::atomic<const char*> third_forbidden{nullptr};
std::atomic<unsigned> forbidden_opens{0};
}

extern "C" int open(const char* path,int flags,...) {
  const auto* first=first_forbidden.load();
  const auto* second=second_forbidden.load();
  const auto* third=third_forbidden.load();
  if (path && ((first && std::strcmp(path,first)==0) ||
               (second && std::strcmp(path,second)==0) ||
               (third && std::strcmp(path,third)==0))) {
    forbidden_opens.fetch_add(1);
    errno=EACCES;
    return -1;
  }
  using Open=int (*)(const char*,int,...);
  static auto real_open=reinterpret_cast<Open>(::dlsym(RTLD_NEXT,"open"));
  if (!real_open) { errno=ENOSYS; return -1; }
  if (flags&O_CREAT) {
    va_list args;
    va_start(args,flags);
    const auto mode=va_arg(args,int);
    va_end(args);
    return real_open(path,flags,mode);
  }
  return real_open(path,flags);
}

void run_case(int mutation) {
  using namespace gtrader;
  namespace fs=std::filesystem;
  std::string pattern="/tmp/gtrader-cumulative-baseline-XXXXXX";
  assert(::mkdtemp(pattern.data()));
  const fs::path dir(pattern);
  const execution::IngressStreamV1 old_stream{1,90,7,42};
  const execution::IngressStreamV1 next_stream{1,90,7,43};
  const execution::IngressStreamV1 third_stream{1,80,7,1};
  const execution::IngressStreamV1 fourth_stream{1,70,7,1};
  const execution::IngressStreamV1 fifth_stream{1,60,7,1};
  const execution::IngressStreamV1 sixth_stream{1,50,7,1};
  const auto old_path=dir/"old.gtw";
  const auto next_path=dir/"next.gtw";
  const auto third_path=dir/"third.gtw";
  const auto fourth_path=dir/"fourth.gtw";
  const auto fifth_path=dir/"fifth.gtw";
  const auto sixth_path=dir/"sixth.gtw";
  const auto registry_path=dir/"sources.gts";
  const auto base_path=dir/"base.gtm";
  const auto latest_path=dir/"latest.gtm";
  const auto fourth_manifest_path=dir/"fourth.gtm";
  const auto fifth_manifest_path=dir/"fifth.gtm";
  const auto sixth_manifest_path=dir/"sixth.gtm";
  const auto risk_path=dir/"risk.grk";
  const auto oms_path=dir/"orders.omj";
  std::array<std::uint64_t,4> old_transition_cut{},old_history_cut{};
  std::array<std::uint64_t,4> next_transition_cut{},next_history_cut{};
  std::array<std::uint64_t,4> third_transition_cut{},third_history_cut{};
  execution_flow::HistoricalBaselineReferenceV1 first_reference;
  execution_flow::HistoricalBaselineReferenceV1 second_reference;
  execution_flow::HistoricalBaselineReferenceV2 second_cumulative_reference;
  execution_flow::HistoricalBaselineReferenceV2 refreshed_reference;
  {
    execution::ExecutionIngressJournal old(old_path,old_stream);
    execution::ExecutionIngressJournal next(next_path,next_stream);
    execution_flow::DurableIngressSourceRegistry registry(registry_path);
    assert(old.healthy() && next.healthy() &&
           registry.register_source(old));
    const auto first=execution_flow::DurableSourceManifestV1::publish(
        dir/"first.gtm",1,registry,{old_stream});
    assert(first && registry.register_source(next));
    const auto base=execution_flow::DurableSourceManifestV1::publish_next(
        base_path,2,registry,{old_stream,next_stream},*first);
    assert(base);
  }
  {
    execution_flow::DurableIngressSourceRegistry registry(registry_path,
        execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto first=execution_flow::DurableSourceManifestV1::recover(
        dir/"first.gtm");
    assert(first);
    const auto base=execution_flow::DurableSourceManifestV1::recover_next(
        base_path,*first,registry);
    assert(base);
    risk::DurableQuantityRiskLedgerV1 risk(risk_path,*base,registry);
    oms::DurableReservationLedger oms(oms_path);
    execution::ExecutionIngressJournal old(old_path,old_stream,{},
        execution::IngressOpenMode::RecoverExisting);
    execution::ExecutionIngressJournal next(next_path,next_stream,{},
        execution::IngressOpenMode::RecoverExisting);
    assert(risk.healthy() && oms.healthy());
    assert(risk.set_limit({1,10,99},5));
    assert(old.append_non_economic({101,1,7,90,1,501,101,1}).ack==
           execution::AckLevel::BusinessApplied);
    assert(next.append_non_economic({102,1,7,90,1,502,102,1}).ack==
           execution::AckLevel::BusinessApplied);
    gateway_sim::SimulatedProducerEpochV1 producer(dir/"old.gtp",old,registry);
    const auto terminal=gateway_sim::SimulatedTerminalCandidateV1::publish(
        dir/"old.gtt",old,registry,1);
    assert(terminal && producer.close(*terminal));
    risk::DurableRiskConsumerCheckpointV1 risk_checkpoint(dir/"old.grcp",77);
    positions::DurablePositionCheckpointV2 position_checkpoint(
        dir/"old.gpc2",78);
    const std::vector<const execution::ExecutionIngressJournal*> sources{
        &old,&next};
    assert(risk_checkpoint.capture(*base,registry,risk,oms,sources,{}));
    assert(position_checkpoint.capture(1,*base,registry,oms,{},sources));
    const source_retirement::RetirementReadinessInputsV1 current{
        *base,registry,old,*terminal,producer,oms,risk,risk_checkpoint,
        position_checkpoint,sources,{},{}};
    const auto readiness=source_retirement::RetirementReadinessV1::capture(
        current);
    assert(readiness);
    const auto transition=source_retirement::DurableRetirementTransitionV1::
        publish(dir/"old.gtrt",*readiness,current);
    assert(transition);
    old_transition_cut=transition->bound_cut();
    const source_retirement::RetirementHistoryInputsV1 history{
        *base,registry,old,*terminal,producer,sources};
    const auto retired=source_retirement::DurableSuccessorManifestV1::publish(
        dir/"old.gtm4",*transition,history,current);
    assert(retired);
    old_history_cut=retired->bound_cut();
  }
  {
    execution_flow::DurableIngressSourceRegistry registry(registry_path,
        execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto first=execution_flow::DurableSourceManifestV1::recover(
        dir/"first.gtm");
    assert(first);
    const auto base=execution_flow::DurableSourceManifestV1::
        recover_next_prefix(base_path,*first,registry);
    assert(base);
    execution::ExecutionIngressJournal old(old_path,old_stream,{},
        execution::IngressOpenMode::RecoverExisting);
    execution::ExecutionIngressJournal next(next_path,next_stream,{},
        execution::IngressOpenMode::RecoverExisting);
    execution::ExecutionIngressJournal third(third_path,third_stream);
    assert(old.healthy() && next.healthy() && third.healthy() &&
           registry.register_source(third));
    assert(third.append_non_economic({103,1,7,80,1,503,103,1}).ack==
           execution::AckLevel::BusinessApplied);
    const auto latest=execution_flow::DurableSourceManifestV1::publish_next(
        latest_path,3,registry,{old_stream,next_stream,third_stream},*base);
    assert(latest);
  }
  {
    execution_flow::DurableIngressSourceRegistry registry(registry_path,
        execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto first=execution_flow::DurableSourceManifestV1::recover(
        dir/"first.gtm");
    assert(first);
    const auto base=execution_flow::DurableSourceManifestV1::
        recover_next_prefix(base_path,*first,registry);
    assert(base);
    const auto latest=execution_flow::DurableSourceManifestV1::recover_next(
        latest_path,*base,registry);
    assert(latest);
    risk::DurableQuantityRiskLedgerV1 risk(risk_path,*latest,registry,
        risk::RiskJournalOpenModeV1::RecoverExisting);
    oms::DurableReservationLedger oms(oms_path);
    execution::ExecutionIngressJournal old(old_path,old_stream,{},
        execution::IngressOpenMode::RecoverExisting);
    execution::ExecutionIngressJournal next(next_path,next_stream,{},
        execution::IngressOpenMode::RecoverExisting);
    execution::ExecutionIngressJournal third(third_path,third_stream,{},
        execution::IngressOpenMode::RecoverExisting);
    gateway_sim::SimulatedProducerEpochV1 old_producer(dir/"old.gtp",old,
        registry,gateway_sim::SimulatedProducerOpenModeV1::RecoverExisting);
    const auto old_terminal=gateway_sim::SimulatedTerminalCandidateV1::
        recover(dir/"old.gtt");
    const auto old_transition=source_retirement::
        DurableRetirementTransitionV1::recover_bound(
            dir/"old.gtrt",old_transition_cut);
    assert(risk.healthy() && oms.healthy() && old_terminal &&
           old_transition);
    const std::vector<const execution::ExecutionIngressJournal*> sources{
        &old,&next,&third};
    risk::DurableRiskConsumerCheckpointV1 risk_checkpoint(dir/"latest.grcp",79);
    positions::DurablePositionCheckpointV2 position_checkpoint(
        dir/"latest.gpc2",80);
    assert(risk_checkpoint.capture(*latest,registry,risk,oms,sources,{}));
    assert(position_checkpoint.capture(1,*latest,registry,oms,{},sources));
    const source_retirement::RetirementHistoryInputsV1 old_history{
        *base,registry,old,*old_terminal,old_producer,sources};
    const auto old_retired=source_retirement::DurableSuccessorManifestV1::
        recover_historical_prefix(dir/"old.gtm4",*old_transition,
                                  old_history,old_history_cut);
    assert(old_retired);
    const source_retirement::RetirementReadinessInputsV1 old_current{
        *latest,registry,old,*old_terminal,old_producer,oms,risk,
        risk_checkpoint,position_checkpoint,sources,{},{}};
    const auto old_anchor=source_retirement::DurableCurrentLineageAnchorV1::
        publish(dir/"old.gtm5",*old_retired,*old_transition,
                old_history,old_current);
    assert(old_anchor);
    const auto first_archive=execution_flow::HistoricalFactArchiveV1::publish(
        dir/"first.gha",registry,*latest,
        {{&old,nullptr},{&next,nullptr},{&third,nullptr}});
    assert(first_archive);
    const auto first_baseline=source_retirement::MaterializedBaselineV1::
        publish(dir/"first.ghb",*old_retired,*old_anchor,*old_transition,
                old_history,old_current,*first_archive);
    assert(first_baseline);
    first_reference=first_baseline->reference();

    gateway_sim::SimulatedProducerEpochV1 next_producer(dir/"next.gtp",
        next,registry);
    const auto next_terminal=gateway_sim::SimulatedTerminalCandidateV1::
        publish(dir/"next.gtt",next,registry,1);
    assert(next_terminal && next_producer.close(*next_terminal));
    const source_retirement::RetirementReadinessInputsV1 next_current{
        *latest,registry,next,*next_terminal,next_producer,oms,risk,
        risk_checkpoint,position_checkpoint,sources,{},{}};
    const auto next_readiness=source_retirement::RetirementReadinessV1::
        capture(next_current);
    assert(next_readiness);
    const auto next_transition=source_retirement::
        DurableRetirementTransitionV1::publish(
            dir/"next.gtrt",*next_readiness,next_current);
    assert(next_transition);
    const source_retirement::RetirementHistoryInputsV1 next_history{
        *latest,registry,next,*next_terminal,next_producer,sources};
    const auto next_retired=source_retirement::DurableSuccessorManifestV1::
        publish(dir/"next.gtm4",*next_transition,next_history,next_current);
    assert(next_retired);
    next_transition_cut=next_transition->bound_cut();
    next_history_cut=next_retired->bound_cut();
  }
  {
    execution_flow::DurableIngressSourceRegistry registry(registry_path,
        execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto first=execution_flow::DurableSourceManifestV1::recover(
        dir/"first.gtm");
    assert(first);
    const auto base=execution_flow::DurableSourceManifestV1::
        recover_next_prefix(base_path,*first,registry);
    assert(base);
    const auto latest=execution_flow::DurableSourceManifestV1::
        recover_next_prefix(latest_path,*base,registry);
    assert(latest);
    execution::ExecutionIngressJournal fourth(fourth_path,fourth_stream);
    assert(fourth.healthy() && registry.register_source(fourth));
    assert(fourth.append_non_economic({104,1,7,70,1,504,104,1}).ack==
           execution::AckLevel::BusinessApplied);
    const auto fourth_manifest=execution_flow::DurableSourceManifestV1::
        publish_next(fourth_manifest_path,4,registry,
                     {old_stream,next_stream,third_stream,fourth_stream},
                     *latest);
    assert(fourth_manifest);
  }
  {
    execution_flow::DurableIngressSourceRegistry registry(registry_path,
        execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto first=execution_flow::DurableSourceManifestV1::recover(
        dir/"first.gtm");
    assert(first);
    const auto base=execution_flow::DurableSourceManifestV1::
        recover_next_prefix(base_path,*first,registry);
    assert(base);
    const auto latest=execution_flow::DurableSourceManifestV1::
        recover_next_prefix(latest_path,*base,registry);
    assert(latest);
    const auto fourth_manifest=execution_flow::DurableSourceManifestV1::
        recover_next(fourth_manifest_path,*latest,registry);
    assert(fourth_manifest);
    risk::DurableQuantityRiskLedgerV1 risk(risk_path,*fourth_manifest,registry,
        risk::RiskJournalOpenModeV1::RecoverExisting);
    oms::DurableReservationLedger oms(oms_path);
    execution::ExecutionIngressJournal old(old_path,old_stream,{},
        execution::IngressOpenMode::RecoverExisting);
    execution::ExecutionIngressJournal next(next_path,next_stream,{},
        execution::IngressOpenMode::RecoverExisting);
    execution::ExecutionIngressJournal third(third_path,third_stream,{},
        execution::IngressOpenMode::RecoverExisting);
    execution::ExecutionIngressJournal fourth(fourth_path,fourth_stream,{},
        execution::IngressOpenMode::RecoverExisting);
    assert(risk.healthy() && oms.healthy() && old.healthy() &&
           next.healthy() && third.healthy() && fourth.healthy());
    gateway_sim::SimulatedProducerEpochV1 next_producer(dir/"next.gtp",
        next,registry,gateway_sim::SimulatedProducerOpenModeV1::RecoverExisting);
    const auto next_terminal=gateway_sim::SimulatedTerminalCandidateV1::
        recover(dir/"next.gtt");
    const auto next_transition=source_retirement::
        DurableRetirementTransitionV1::recover_bound(
            dir/"next.gtrt",next_transition_cut);
    assert(next_terminal && next_transition);
    const std::vector<const execution::ExecutionIngressJournal*> sources{
        &old,&next,&third,&fourth};
    risk::DurableRiskConsumerCheckpointV1 risk_checkpoint(dir/"fourth.grcp",81);
    positions::DurablePositionCheckpointV2 position_checkpoint(
        dir/"fourth.gpc2",82);
    assert(risk_checkpoint.capture(*fourth_manifest,registry,risk,oms,
                                   sources,{}));
    assert(position_checkpoint.capture(1,*fourth_manifest,registry,oms,{},
                                       sources));
    const source_retirement::RetirementHistoryInputsV1 next_history{
        *latest,registry,next,*next_terminal,next_producer,sources};
    const auto next_retired=source_retirement::DurableSuccessorManifestV1::
        recover_historical_prefix(dir/"next.gtm4",*next_transition,
                                  next_history,next_history_cut);
    assert(next_retired);
    const source_retirement::RetirementReadinessInputsV1 next_current{
        *fourth_manifest,registry,next,*next_terminal,next_producer,oms,risk,
        risk_checkpoint,position_checkpoint,sources,{},{}};
    const auto next_anchor=source_retirement::DurableCurrentLineageAnchorV1::
        publish(dir/"next.gtm5",*next_retired,*next_transition,
                next_history,next_current);
    assert(next_anchor);
    const auto second_archive=execution_flow::HistoricalFactArchiveV1::publish(
        dir/"second.gha",registry,*fourth_manifest,
        {{&old,nullptr},{&next,nullptr},{&third,nullptr},{&fourth,nullptr}});
    assert(second_archive);
    const auto second_baseline=source_retirement::MaterializedBaselineV1::
        publish(dir/"second.ghb",*next_retired,*next_anchor,*next_transition,
                next_history,next_current,*second_archive);
    assert(second_baseline);
    second_reference=second_baseline->reference();

    const auto cumulative=execution_flow::CumulativeBaselineFormatV2::
        publish_extend(dir/"cumulative.ghb2",first_reference,
                       second_reference,registry,*fourth_manifest,sources);
    assert(cumulative && cumulative->retired_sources().size()==2);
    second_cumulative_reference=cumulative->reference();
    unsigned sync_calls{};
    const auto failed_seal=execution_flow::CumulativeBaselineFormatV2::
        publish_extend(dir/"failed-seal.ghb2",first_reference,
                       second_reference,registry,*fourth_manifest,sources,
                       [&](int) { return ++sync_calls==2 ? -1 : 0; });
    assert(!failed_seal && sync_calls==2);
    assert(fs::file_size(dir/"failed-seal.ghb2")<
           fs::file_size(dir/"cumulative.ghb2"));
    const auto torn=execution_flow::CumulativeBaselineFormatV2::
        publish_extend(dir/"torn.ghb2",first_reference,
                       second_reference,registry,*fourth_manifest,sources);
    assert(torn);
    const int torn_fd=::open((dir/"torn.ghb2").c_str(),O_WRONLY);
    assert(torn_fd>=0);
    assert(::ftruncate(torn_fd,static_cast<off_t>(
        torn->reference().cumulative.cut[2]-1))==0);
    assert(::close(torn_fd)==0);
    forbidden_opens.store(0);
    first_forbidden.store(old_path.c_str());
    second_forbidden.store(next_path.c_str());
    const auto recovered=execution_flow::CumulativeBaselineFormatV2::recover(
        cumulative->reference(),registry,*fourth_manifest,{&third,&fourth});
    assert(recovered && recovered->retired_sources().size()==2 &&
           forbidden_opens.load()==0);
    assert(!execution_flow::CumulativeBaselineFormatV2::recover(
        cumulative->reference(),registry,*fourth_manifest,{&third}));
    assert(!execution_flow::CumulativeBaselineFormatV2::recover(
        cumulative->reference(),registry,*fourth_manifest,{&third,&third}));
    assert(!execution_flow::CumulativeBaselineFormatV2::recover(
        cumulative->reference(),registry,*fourth_manifest,{&fourth,&third}));
    assert(!execution_flow::CumulativeBaselineFormatV2::recover(
        torn->reference(),registry,*fourth_manifest,{&third,&fourth}));
    auto wrong_reference=cumulative->reference();
    wrong_reference.archive={first_reference.archive_path,
                             first_reference.archive_cut};
    assert(!execution_flow::CumulativeBaselineFormatV2::recover(
        wrong_reference,registry,*fourth_manifest,{&third,&fourth}));
    wrong_reference=cumulative->reference();
    wrong_reference.baseline={first_reference.baseline_path,
                              first_reference.baseline_cut};
    assert(!execution_flow::CumulativeBaselineFormatV2::recover(
        wrong_reference,registry,*fourth_manifest,{&third,&fourth}));
    wrong_reference=cumulative->reference();
    wrong_reference.cumulative_version=3;
    assert(!execution_flow::CumulativeBaselineFormatV2::recover(
        wrong_reference,registry,*fourth_manifest,{&third,&fourth}));
    assert(forbidden_opens.load()==0);
    first_forbidden.store(nullptr);
    second_forbidden.store(nullptr);
  }
  {
    execution_flow::DurableIngressSourceRegistry registry(registry_path,
        execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto first=execution_flow::DurableSourceManifestV1::recover(
        dir/"first.gtm");
    assert(first);
    const auto base=execution_flow::DurableSourceManifestV1::
        recover_next_prefix(base_path,*first,registry);
    assert(base);
    const auto latest=execution_flow::DurableSourceManifestV1::
        recover_next_prefix(latest_path,*base,registry);
    assert(latest);
    const auto fourth_manifest=execution_flow::DurableSourceManifestV1::
        recover_next(fourth_manifest_path,*latest,registry);
    assert(fourth_manifest);
    risk::DurableQuantityRiskLedgerV1 risk(risk_path,*fourth_manifest,registry,
        risk::RiskJournalOpenModeV1::RecoverExisting);
    oms::DurableReservationLedger oms(oms_path);
    execution::ExecutionIngressJournal old(old_path,old_stream,{},
        execution::IngressOpenMode::RecoverExisting);
    execution::ExecutionIngressJournal next(next_path,next_stream,{},
        execution::IngressOpenMode::RecoverExisting);
    execution::ExecutionIngressJournal third(third_path,third_stream,{},
        execution::IngressOpenMode::RecoverExisting);
    execution::ExecutionIngressJournal fourth(fourth_path,fourth_stream,{},
        execution::IngressOpenMode::RecoverExisting);
    assert(risk.healthy() && oms.healthy() && old.healthy() &&
           next.healthy() && third.healthy() && fourth.healthy());
    gateway_sim::SimulatedProducerEpochV1 producer(dir/"third.gtp",third,
        registry);
    const auto terminal=gateway_sim::SimulatedTerminalCandidateV1::publish(
        dir/"third.gtt",third,registry,1);
    assert(terminal && producer.close(*terminal));
    const std::vector<const execution::ExecutionIngressJournal*> sources{
        &old,&next,&third,&fourth};
    risk::DurableRiskConsumerCheckpointV1 risk_checkpoint(dir/"third.grcp",83);
    positions::DurablePositionCheckpointV2 position_checkpoint(
        dir/"third.gpc2",84);
    assert(risk_checkpoint.capture(*fourth_manifest,registry,risk,oms,
                                   sources,{}));
    assert(position_checkpoint.capture(1,*fourth_manifest,registry,oms,{},
                                       sources));
    const source_retirement::RetirementReadinessInputsV1 current{
        *fourth_manifest,registry,third,*terminal,producer,oms,risk,
        risk_checkpoint,position_checkpoint,sources,{},{}};
    const auto readiness=source_retirement::RetirementReadinessV1::capture(
        current);
    assert(readiness);
    const auto transition=source_retirement::DurableRetirementTransitionV1::
        publish(dir/"third.gtrt",*readiness,current);
    assert(transition);
    third_transition_cut=transition->bound_cut();
    const source_retirement::RetirementHistoryInputsV1 history{
        *fourth_manifest,registry,third,*terminal,producer,sources};
    const auto retired=source_retirement::DurableSuccessorManifestV1::publish(
        dir/"third.gtm4",*transition,history,current);
    assert(retired);
    third_history_cut=retired->bound_cut();
  }
  {
    execution_flow::DurableIngressSourceRegistry registry(registry_path,
        execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto first=execution_flow::DurableSourceManifestV1::recover(
        dir/"first.gtm");
    assert(first);
    const auto base=execution_flow::DurableSourceManifestV1::
        recover_next_prefix(base_path,*first,registry);
    assert(base);
    const auto latest=execution_flow::DurableSourceManifestV1::
        recover_next_prefix(latest_path,*base,registry);
    assert(latest);
    const auto fourth_manifest=execution_flow::DurableSourceManifestV1::
        recover_next_prefix(fourth_manifest_path,*latest,registry);
    assert(fourth_manifest);
    execution::ExecutionIngressJournal fifth(fifth_path,fifth_stream);
    assert(fifth.healthy() && registry.register_source(fifth));
    assert(fifth.append_non_economic({105,1,7,60,1,505,105,1}).ack==
           execution::AckLevel::BusinessApplied);
    const auto fifth_manifest=execution_flow::DurableSourceManifestV1::
        publish_next(fifth_manifest_path,5,registry,
            {old_stream,next_stream,third_stream,fourth_stream,fifth_stream},
            *fourth_manifest);
    assert(fifth_manifest);
  }
  {
    execution_flow::DurableIngressSourceRegistry registry(registry_path,
        execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto first=execution_flow::DurableSourceManifestV1::recover(
        dir/"first.gtm");
    assert(first);
    const auto base=execution_flow::DurableSourceManifestV1::
        recover_next_prefix(base_path,*first,registry);
    assert(base);
    const auto latest=execution_flow::DurableSourceManifestV1::
        recover_next_prefix(latest_path,*base,registry);
    assert(latest);
    const auto fourth_manifest=execution_flow::DurableSourceManifestV1::
        recover_next_prefix(fourth_manifest_path,*latest,registry);
    assert(fourth_manifest);
    const auto fifth_manifest=execution_flow::DurableSourceManifestV1::
        recover_next(fifth_manifest_path,*fourth_manifest,registry);
    assert(fifth_manifest);
    risk::DurableQuantityRiskLedgerV1 risk(risk_path,*fifth_manifest,registry,
        risk::RiskJournalOpenModeV1::RecoverExisting);
    oms::DurableReservationLedger oms(oms_path);
    execution::ExecutionIngressJournal old(old_path,old_stream,{},
        execution::IngressOpenMode::RecoverExisting);
    execution::ExecutionIngressJournal next(next_path,next_stream,{},
        execution::IngressOpenMode::RecoverExisting);
    execution::ExecutionIngressJournal third(third_path,third_stream,{},
        execution::IngressOpenMode::RecoverExisting);
    execution::ExecutionIngressJournal fourth(fourth_path,fourth_stream,{},
        execution::IngressOpenMode::RecoverExisting);
    execution::ExecutionIngressJournal fifth(fifth_path,fifth_stream,{},
        execution::IngressOpenMode::RecoverExisting);
    assert(risk.healthy() && oms.healthy() && old.healthy() &&
           next.healthy() && third.healthy() && fourth.healthy() &&
           fifth.healthy());
    gateway_sim::SimulatedProducerEpochV1 producer(dir/"third.gtp",third,
        registry,gateway_sim::SimulatedProducerOpenModeV1::RecoverExisting);
    const auto terminal=gateway_sim::SimulatedTerminalCandidateV1::recover(
        dir/"third.gtt");
    const auto transition=source_retirement::DurableRetirementTransitionV1::
        recover_bound(dir/"third.gtrt",third_transition_cut);
    assert(terminal && transition);
    const std::vector<const execution::ExecutionIngressJournal*> sources{
        &old,&next,&third,&fourth,&fifth};
    risk::DurableRiskConsumerCheckpointV1 risk_checkpoint(dir/"fifth.grcp",85);
    positions::DurablePositionCheckpointV2 position_checkpoint(
        dir/"fifth.gpc2",86);
    assert(risk_checkpoint.capture(*fifth_manifest,registry,risk,oms,
                                   sources,{}));
    assert(position_checkpoint.capture(1,*fifth_manifest,registry,oms,{},
                                       sources));
    const source_retirement::RetirementHistoryInputsV1 history{
        *fourth_manifest,registry,third,*terminal,producer,sources};
    const auto retired=source_retirement::DurableSuccessorManifestV1::
        recover_historical_prefix(dir/"third.gtm4",*transition,history,
                                  third_history_cut);
    assert(retired);
    const source_retirement::RetirementReadinessInputsV1 current{
        *fifth_manifest,registry,third,*terminal,producer,oms,risk,
        risk_checkpoint,position_checkpoint,sources,{},{}};
    const auto anchor=source_retirement::DurableCurrentLineageAnchorV1::
        publish(dir/"third.gtm5",*retired,*transition,history,current);
    assert(anchor);
    const auto archive=execution_flow::HistoricalFactArchiveV1::publish(
        dir/"third.gha",registry,*fifth_manifest,
        {{&old,nullptr},{&next,nullptr},{&third,nullptr},{&fourth,nullptr},
         {&fifth,nullptr}});
    assert(archive);
    const auto baseline=source_retirement::MaterializedBaselineV1::publish(
        dir/"third.ghb",*retired,*anchor,*transition,history,current,*archive);
    assert(baseline);
    const auto third_cumulative=execution_flow::CumulativeBaselineFormatV2::
        publish_extend(dir/"third-cumulative.ghb2",
                       second_cumulative_reference,baseline->reference(),
                       registry,*fifth_manifest,sources);
    assert(third_cumulative && third_cumulative->retired_sources().size()==3);
    assert(!execution_flow::CumulativeBaselineFormatV2::publish_refresh(
        dir/"wrong-refresh.ghb2",second_cumulative_reference,
        baseline->reference(),registry,*fifth_manifest,sources));
    const auto refresh_archive=execution_flow::HistoricalFactArchiveV1::
        publish(dir/"refresh.gha",registry,*fifth_manifest,
                {{&old,nullptr},{&next,nullptr},{&third,nullptr},
                 {&fourth,nullptr},{&fifth,nullptr}});
    assert(refresh_archive);
    const auto refresh_baseline=source_retirement::MaterializedBaselineV1::
        publish(dir/"refresh.ghb",*retired,*anchor,*transition,
                history,current,*refresh_archive);
    assert(refresh_baseline);
    const auto refreshed=execution_flow::CumulativeBaselineFormatV2::
        publish_refresh(dir/"refresh.ghb2",third_cumulative->reference(),
                        refresh_baseline->reference(),registry,
                        *fifth_manifest,sources);
    assert(refreshed && refreshed->retired_sources().size()==3);
    assert(!execution_flow::CumulativeBaselineFormatV2::publish_extend(
        dir/"duplicate-retirement.ghb2",third_cumulative->reference(),
        refresh_baseline->reference(),registry,*fifth_manifest,sources));
    unsigned refresh_sync_calls{};
    const auto failed_refresh=execution_flow::CumulativeBaselineFormatV2::
        publish_refresh(dir/"failed-refresh.ghb2",
                        third_cumulative->reference(),
                        refresh_baseline->reference(),registry,
                        *fifth_manifest,sources,
                        [&](int) { return ++refresh_sync_calls==2 ? -1 : 0; });
    assert(!failed_refresh && refresh_sync_calls==2 &&
           fs::file_size(dir/"failed-refresh.ghb2")<
               fs::file_size(dir/"refresh.ghb2"));
    refreshed_reference=refreshed->reference();
    forbidden_opens.store(0);
    first_forbidden.store(old_path.c_str());
    second_forbidden.store(next_path.c_str());
    third_forbidden.store(third_path.c_str());
    const auto recovered=execution_flow::CumulativeBaselineFormatV2::recover(
        third_cumulative->reference(),registry,*fifth_manifest,
        {&fourth,&fifth});
    assert(recovered && recovered->retired_sources().size()==3 &&
           forbidden_opens.load()==0);
    const auto reopened_refresh=execution_flow::CumulativeBaselineFormatV2::
        recover(refreshed->reference(),registry,*fifth_manifest,
                {&fourth,&fifth});
    assert(reopened_refresh && reopened_refresh->retired_sources().size()==3 &&
           forbidden_opens.load()==0);
    auto swapped_chain=refreshed->reference();
    swapped_chain.cumulative=third_cumulative->reference().cumulative;
    assert(!execution_flow::CumulativeBaselineFormatV2::recover(
        swapped_chain,registry,*fifth_manifest,{&fourth,&fifth}));
    swapped_chain=refreshed->reference();
    swapped_chain.cumulative_version=2;
    assert(!execution_flow::CumulativeBaselineFormatV2::recover(
        swapped_chain,registry,*fifth_manifest,{&fourth,&fifth}));
    assert(forbidden_opens.load()==0);
    first_forbidden.store(nullptr);
    second_forbidden.store(nullptr);
    third_forbidden.store(nullptr);
  }
  {
    execution_flow::DurableIngressSourceRegistry registry(registry_path,
        execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto first=execution_flow::DurableSourceManifestV1::recover(
        dir/"first.gtm");
    assert(first);
    const auto base=execution_flow::DurableSourceManifestV1::
        recover_next_prefix(base_path,*first,registry);
    assert(base);
    const auto latest=execution_flow::DurableSourceManifestV1::
        recover_next_prefix(latest_path,*base,registry);
    assert(latest);
    const auto fourth_manifest=execution_flow::DurableSourceManifestV1::
        recover_next_prefix(fourth_manifest_path,*latest,registry);
    assert(fourth_manifest);
    const auto fifth_manifest=execution_flow::DurableSourceManifestV1::
        recover_next_prefix(fifth_manifest_path,*fourth_manifest,registry);
    assert(fifth_manifest);
    execution::ExecutionIngressJournal sixth(sixth_path,sixth_stream);
    assert(sixth.healthy() && registry.register_source(sixth));
    assert(sixth.append_non_economic({106,1,7,50,1,506,106,1}).ack==
           execution::AckLevel::BusinessApplied);
    const auto sixth_manifest=execution_flow::DurableSourceManifestV1::
        publish_next(sixth_manifest_path,6,registry,
            {old_stream,next_stream,third_stream,fourth_stream,
             fifth_stream,sixth_stream},*fifth_manifest);
    assert(sixth_manifest);
  }
  {
    execution_flow::DurableIngressSourceRegistry registry(registry_path,
        execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto first=execution_flow::DurableSourceManifestV1::recover(
        dir/"first.gtm");
    assert(first);
    const auto base=execution_flow::DurableSourceManifestV1::
        recover_next_prefix(base_path,*first,registry);
    assert(base);
    const auto latest=execution_flow::DurableSourceManifestV1::
        recover_next_prefix(latest_path,*base,registry);
    assert(latest);
    const auto fourth_manifest=execution_flow::DurableSourceManifestV1::
        recover_next_prefix(fourth_manifest_path,*latest,registry);
    assert(fourth_manifest);
    const auto fifth_manifest=execution_flow::DurableSourceManifestV1::
        recover_next_prefix(fifth_manifest_path,*fourth_manifest,registry);
    assert(fifth_manifest);
    const auto sixth_manifest=execution_flow::DurableSourceManifestV1::
        recover_next(sixth_manifest_path,*fifth_manifest,registry);
    assert(sixth_manifest);
    execution::ExecutionIngressJournal fourth(fourth_path,fourth_stream,{},
        execution::IngressOpenMode::RecoverExisting);
    execution::ExecutionIngressJournal fifth(fifth_path,fifth_stream,{},
        execution::IngressOpenMode::RecoverExisting);
    execution::ExecutionIngressJournal sixth(sixth_path,sixth_stream,{},
        execution::IngressOpenMode::RecoverExisting);
    assert(fourth.healthy() && fifth.healthy() && sixth.healthy());
    forbidden_opens.store(0);
    first_forbidden.store(old_path.c_str());
    second_forbidden.store(next_path.c_str());
    third_forbidden.store(third_path.c_str());
    const auto recovered=execution_flow::CumulativeBaselineFormatV2::recover(
        refreshed_reference,registry,*sixth_manifest,
        {&fourth,&fifth,&sixth});
    assert(recovered && recovered->retired_sources().size()==3 &&
           forbidden_opens.load()==0);
    assert(!execution_flow::CumulativeBaselineFormatV2::recover(
        refreshed_reference,registry,*sixth_manifest,{&fourth,&fifth}));
    assert(!execution_flow::CumulativeBaselineFormatV2::recover(
        refreshed_reference,registry,*sixth_manifest,
        {&fourth,&fifth,&fifth}));
    assert(forbidden_opens.load()==0);
    first_forbidden.store(nullptr);
    second_forbidden.store(nullptr);
    third_forbidden.store(nullptr);
    if (mutation==0) {
      fs::last_write_time(old_path,
          fs::last_write_time(old_path)+std::chrono::seconds(1));
    } else if (mutation==3) {
      const auto replacement=dir/"replacement.ghb2";
      assert(fs::copy_file(refreshed_reference.cumulative.path,replacement));
      fs::rename(replacement,refreshed_reference.cumulative.path);
    } else {
      const auto path=mutation==1 ? dir/"third.gtt" : fourth_manifest_path;
      const int fd=::open(path.c_str(),O_WRONLY|O_APPEND);
      assert(fd>=0);
      const char byte='x';
      assert(::write(fd,&byte,1)==1);
      assert(::close(fd)==0);
    }
    first_forbidden.store(old_path.c_str());
    second_forbidden.store(next_path.c_str());
    third_forbidden.store(third_path.c_str());
    assert(!execution_flow::CumulativeBaselineFormatV2::recover(
        refreshed_reference,registry,*sixth_manifest,
        {&fourth,&fifth,&sixth}));
    assert(forbidden_opens.load()==0);
    first_forbidden.store(nullptr);
    second_forbidden.store(nullptr);
    third_forbidden.store(nullptr);
  }
}

int main() {
  for (int mutation=0;mutation<4;++mutation) run_case(mutation);
}
