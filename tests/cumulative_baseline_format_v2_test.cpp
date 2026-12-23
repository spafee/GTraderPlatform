#include <gtrader/execution_flow/cumulative_baseline_format_v2.hpp>
#include <gtrader/source_retirement/materialized_baseline_v1.hpp>
#include <gtrader/source_retirement/cumulative_materialized_baseline_v2.hpp>
#include <gtrader/source_retirement/current_retirement_view_v1.hpp>
#include <gtrader/risk/external_correction_reconciler_v1.hpp>
#include <gtrader/execution_flow/durable_correction_recovery_v2.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>
#include "durable_risk_trace_marker.hpp"

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <filesystem>
#include <functional>
#include <fcntl.h>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <tuple>
#include <unistd.h>

namespace {
std::atomic<const char*> first_forbidden{nullptr};
std::atomic<const char*> second_forbidden{nullptr};
std::atomic<const char*> third_forbidden{nullptr};
std::atomic<unsigned> forbidden_opens{0};
bool trace_owner_window_only{},test_admission{};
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

auto wal_snapshot(const std::filesystem::path& path) {
  struct stat info{};
  assert(::lstat(path.c_str(),&info)==0 && S_ISREG(info.st_mode));
  std::ifstream input(path,std::ios::binary);
  assert(input.good());
  const std::string bytes(std::istreambuf_iterator<char>{input},{});
  assert(!input.bad() && info.st_size>=0 &&
         bytes.size()==static_cast<std::size_t>(info.st_size));
  return std::tuple{info.st_dev,info.st_ino,bytes};
}

void run_case(int mutation,bool v9=false,bool test_late_replacement=false) {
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
  const execution::TradeReportV1 fill{
      {700,1,7,90,1,800,700,1},500,901,1,10,4001,7,99,
      contracts::Side::Buy,4,90};
  std::uint64_t witnessed_reservation=801;
  const auto verify_old=[&](const execution::TradeReportV1& report,
      const execution::IngressReconciliationWitnessV1& witness) {
    using Verification=execution::IngressReconciliationVerificationV1;
    if (report.execution_id!=fill.execution_id ||
        witness.authority_bytes!=std::vector<std::uint8_t>{1})
      return Verification(false);
    return Verification::for_external_reservation(witnessed_reservation);
  };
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
  std::optional<source_retirement::DurableCurrentLineageAnchorV1>
      third_anchor;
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
    risk::DurableQuantityRiskLedgerV1 risk(risk_path,*base,registry,
        risk::RiskJournalOpenModeV1::CreateIfMissing,{},verify_old);
    oms::DurableReservationLedger oms(oms_path);
    execution::ExecutionIngressJournal next(next_path,next_stream,{},
        execution::IngressOpenMode::RecoverExisting);
    assert(risk.healthy() && oms.healthy());
    assert(risk.set_limit({1,10,99},5));
    const contracts::ExecutionIntentV1 intent{
        100,1,10,300,7,99,contracts::Side::Buy,100,4,0};
    assert(risk.admit(1,intent).admission);
    assert(risk.bind_route(1,901,1,801));
    assert(oms.add({1,901,1,10,7,99,4,contracts::Side::Buy})==
           oms::Status::Ok);
    assert(oms.reserve_external(91,1,901,1,801,4)==oms::Status::Ok);
    if (v9) {
      {
        execution::ExecutionIngressJournal writer(old_path,old_stream,{},
            execution::IngressOpenMode::RecoverExisting,{},
            [](const execution::TradeReportV1&) { return false; });
        assert(writer.commit_raw_trade(fill).status==
               execution::IngressAppendStatus::RawDurable);
      }
      execution::ExecutionIngressJournal pending(old_path,old_stream,{},
          execution::IngressOpenMode::RecoverExisting,{},{},verify_old);
      const auto cut=pending.validated_unclassified_raw_cut();
      assert(cut && pending.reconcile_unclassified_raw({1,*cut,{1}}).status==
             execution::IngressAppendStatus::ReconciliationCommitted);
    }
    execution::ExecutionIngressJournal old(old_path,old_stream,{},
        execution::IngressOpenMode::RecoverExisting,{},{},verify_old);
    assert(old.healthy());
    if (!v9)
      assert(old.append(fill).ack==execution::AckLevel::BusinessApplied);
    assert(risk.register_fill(1,92,fill,oms,old));
    assert(oms.apply_external_fill_v2(92,1,7,4001,801,500,4)==
           oms::Status::Ok);
    assert(risk.consume_fill(1,fill,old)==risk::ConsumeStatusV1::Applied);
    assert(next.append_non_economic({102,1,7,90,1,502,102,1}).ack==
           execution::AckLevel::BusinessApplied);
    gateway_sim::SimulatedProducerEpochV1 producer(dir/"old.gtp",old,registry);
    const auto terminal=gateway_sim::SimulatedTerminalCandidateV1::publish(
        dir/"old.gtt",old,registry,1);
    assert(terminal && producer.close(*terminal));
    risk::DurableRiskConsumerCheckpointV1 risk_checkpoint(dir/"old.grcp",77);
    positions::DurablePositionCheckpointV2 position_checkpoint(
        dir/"old.gpc2",78,
        positions::PositionCheckpointOpenModeV2::CreateIfMissing,{},
        verify_old);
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
        execution::IngressOpenMode::RecoverExisting,{},{},verify_old);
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
        risk::RiskJournalOpenModeV1::RecoverExisting,{},verify_old);
    oms::DurableReservationLedger oms(oms_path);
    execution::ExecutionIngressJournal old(old_path,old_stream,{},
        execution::IngressOpenMode::RecoverExisting,{},{},verify_old);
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
        dir/"latest.gpc2",80,
        positions::PositionCheckpointOpenModeV2::CreateIfMissing,{},
        verify_old);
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
    execution::ExecutionIngressJournal fourth(
        fourth_path,fourth_stream,{},execution::IngressOpenMode::CreateIfMissing,
        {},[](const execution::TradeReportV1&) { return true; });
    assert(fourth.healthy() && registry.register_source(fourth));
    assert(fourth.append_non_economic({104,1,7,70,1,504,104,1}).ack==
           execution::AckLevel::BusinessApplied);
    assert(fourth.enable_strict_trade_admission());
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
        risk::RiskJournalOpenModeV1::RecoverExisting,{},verify_old);
    oms::DurableReservationLedger oms(oms_path);
    execution::ExecutionIngressJournal old(old_path,old_stream,{},
        execution::IngressOpenMode::RecoverExisting,{},{},verify_old);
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
        dir/"fourth.gpc2",82,
        positions::PositionCheckpointOpenModeV2::CreateIfMissing,{},
        verify_old);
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
    const auto old_before=wal_snapshot(old_path);
    const auto next_before=wal_snapshot(next_path);
    source_retirement::CumulativePublicationHooksV2 archive_fault;
    archive_fault.archive_before_sync=[](int) { return -1; };
    assert(!source_retirement::CumulativeMaterializedBaselineV2::
        publish_extend({dir/"archive-fault.gha",dir/"archive-fault.ghb",
                        dir/"archive-fault.ghb2"},first_reference,
                       *next_retired,*next_anchor,*next_transition,
                       next_history,next_current,std::move(archive_fault)));
    assert(!fs::exists(dir/"archive-fault.ghb") &&
           !fs::exists(dir/"archive-fault.ghb2"));
    source_retirement::CumulativePublicationHooksV2 baseline_fault;
    baseline_fault.baseline_before_sync=[](int) { return -1; };
    assert(!source_retirement::CumulativeMaterializedBaselineV2::
        publish_extend({dir/"baseline-fault.gha",dir/"baseline-fault.ghb",
                        dir/"baseline-fault.ghb2"},first_reference,
                       *next_retired,*next_anchor,*next_transition,
                       next_history,next_current,std::move(baseline_fault)));
    assert(!fs::exists(dir/"baseline-fault.ghb2"));
    unsigned coordinator_sync_calls{};
    source_retirement::CumulativePublicationHooksV2 failed_hooks;
    failed_hooks.cumulative_before_sync=[&](int) {
      return ++coordinator_sync_calls==2 ? -1 : 0;
    };
    const auto failed_coordinator=source_retirement::
        CumulativeMaterializedBaselineV2::publish_extend(
            {dir/"failed-second.gha",dir/"failed-second.ghb",
             dir/"failed-second.ghb2"},first_reference,
            *next_retired,*next_anchor,*next_transition,
            next_history,next_current,std::move(failed_hooks));
    assert(!failed_coordinator && coordinator_sync_calls==2 &&
           fs::exists(dir/"failed-second.ghb2"));
    const auto cumulative=source_retirement::CumulativeMaterializedBaselineV2::
        publish_extend({dir/"second.gha",dir/"second.ghb",
                        dir/"cumulative.ghb2"},first_reference,
                       *next_retired,*next_anchor,*next_transition,
                       next_history,next_current);
    assert(cumulative && cumulative->retired_sources().size()==2);
    assert(fs::file_size(dir/"failed-second.ghb2")<
           fs::file_size(dir/"cumulative.ghb2"));
    assert(wal_snapshot(old_path)==old_before &&
           wal_snapshot(next_path)==next_before);
    second_reference=cumulative->latest_reference();
    second_cumulative_reference=cumulative->reference();
    assert(second_cumulative_reference.archive_version==(v9 ? 3 : 2));
    if (test_late_replacement) {
      const execution::TradeReportV1 active_fill{
          {900,1,7,60,1,800,700,1},600,1001,1,10,5001,7,99,
          contracts::Side::Buy,1,100};
      {
        execution::ExecutionIngressJournal raw(fifth_path,fifth_stream,{},
            execution::IngressOpenMode::CreateIfMissing,{},
            [](const execution::TradeReportV1&) { return false; });
        assert(registry.register_source(raw));
        assert(raw.commit_raw_trade(active_fill).status==
               execution::IngressAppendStatus::RawDurable);
      }
      const auto extended=execution_flow::DurableSourceManifestV1::publish_next(
          fifth_manifest_path,5,registry,
          {old_stream,next_stream,third_stream,fourth_stream,fifth_stream},
          *fourth_manifest);
      assert(extended);
      unsigned calls{};
      unsigned replace_at{};
      std::function<void()> replace_artifact;
      const auto verify_fifth=[&](const execution::TradeReportV1& report,
          const execution::IngressReconciliationWitnessV1& witness) {
        using Verification=execution::IngressReconciliationVerificationV1;
        if (++calls==replace_at && replace_artifact) replace_artifact();
        if (report.execution_id!=active_fill.execution_id ||
            witness.authority_bytes!=std::vector<std::uint8_t>{2})
          return Verification(false);
        return Verification::for_external_reservation(901);
      };
      {
        execution::ExecutionIngressJournal pending(fifth_path,fifth_stream,
            {},execution::IngressOpenMode::RecoverExisting,{},{},verify_fifth);
        const auto cut=pending.validated_unclassified_raw_cut();
        assert(cut && pending.reconcile_unclassified_raw({1,*cut,{2}}).status==
               execution::IngressAppendStatus::ReconciliationCommitted);
      }
      execution::ExecutionIngressJournal fifth(fifth_path,fifth_stream,{},
          execution::IngressOpenMode::RecoverExisting,{},{},verify_fifth);
      assert(fifth.healthy());
      const auto recover=[&] {
        return execution_flow::CumulativeBaselineFormatV2::recover(
            second_cumulative_reference,registry,*extended,
            {&third,&fourth,&fifth});
      };
      first_forbidden.store(old_path.c_str());
      second_forbidden.store(next_path.c_str());
      forbidden_opens.store(0);
      for (const auto& path:{second_cumulative_reference.archive.path,
                             second_cumulative_reference.baseline.path,
                             second_cumulative_reference.cumulative.path}) {
        calls=0;
        assert(recover() && calls>0);
        replace_at=calls;
        calls=0;
        bool replaced=false;
        const auto detached=dir/"detached-evidence";
        replace_artifact=[&] {
          fs::rename(path,detached);
          assert(fs::copy_file(detached,path));
          replaced=true;
        };
        assert(!recover() && replaced);
        replace_artifact={};
        fs::rename(detached,path);
        assert(recover());
      }
      assert(forbidden_opens.load()==0);
      first_forbidden.store(nullptr);
      second_forbidden.store(nullptr);
      fs::remove_all(dir);
      return;
    }
    if (v9) {
      unsigned changed_at_seal{};
      const auto refused=execution_flow::CumulativeBaselineFormatV2::
          publish_extend(dir/"changed-authorization.ghb2",first_reference,
              second_reference,registry,*fourth_manifest,sources,[&](int) {
                if (++changed_at_seal==2) witnessed_reservation=802;
                return 0;
              });
      assert(!refused && changed_at_seal==2 &&
             fs::file_size(dir/"changed-authorization.ghb2")<
                 fs::file_size(dir/"cumulative.ghb2"));
      witnessed_reservation=801;
    }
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
    const auto manifest=execution_flow::DurableSourceManifestV1::
        recover_next(fourth_manifest_path,*latest,registry);
    assert(manifest);
    oms::DurableReservationLedger oms(oms_path);
    std::optional<risk::RiskLiabilitySnapshotV1> full_liabilities;
    {
      risk::DurableQuantityRiskLedgerV1 full_risk(risk_path,*manifest,registry,
          risk::RiskJournalOpenModeV1::RecoverExisting,{},verify_old);
      assert(full_risk.healthy());
      full_liabilities=full_risk.liabilities_snapshot();
      assert(full_liabilities);
    }
    execution::ExecutionIngressJournal third(third_path,third_stream,{},
        execution::IngressOpenMode::RecoverExisting);
    execution::ExecutionIngressJournal fourth(fourth_path,fourth_stream,{},
        execution::IngressOpenMode::RecoverExisting);
    assert(oms.healthy() && third.healthy() && fourth.healthy());
    assert(third.append_non_economic({706,1,7,80,2,506,706,1}).ack==
           execution::AckLevel::BusinessApplied);
    std::optional<positions::PositionDeltaProjectionV2> full_position;
    {
      execution::ExecutionIngressJournal old(old_path,old_stream,{},
          execution::IngressOpenMode::RecoverExisting,{},{},verify_old);
      execution::ExecutionIngressJournal next(next_path,next_stream,{},
          execution::IngressOpenMode::RecoverExisting);
      assert(old.healthy() && next.healthy());
      full_position=positions::PositionDeltaProjectionV2::rebuild_opened(
          *manifest,registry,oms,{}, {&old,&next,&third,&fourth},{});
      assert(full_position);
    }
    forbidden_opens.store(0);
    first_forbidden.store(old_path.c_str());
    second_forbidden.store(next_path.c_str());
    trace_durable_risk_owner_window("baseline_v2_factory",true);
    {
      runtime::HotPathIoScopeV1 owner_scope;
      const auto blocked=risk::DurableQuantityRiskLedgerV1::
          recover_from_cumulative_baseline(risk_path,*manifest,registry,oms,
              second_cumulative_reference,{&third,&fourth});
      assert(!blocked);
    }
    trace_durable_risk_owner_window("baseline_v2_factory",false);
    const auto compact_risk=risk::DurableQuantityRiskLedgerV1::
        recover_from_cumulative_baseline(risk_path,*manifest,registry,oms,
            second_cumulative_reference,{&third,&fourth});
    const auto compact_position=positions::PositionDeltaProjectionV2::
        rebuild_from_cumulative_baseline(*manifest,registry,oms,
            second_cumulative_reference,{&third,&fourth});
    assert(compact_risk && compact_position && forbidden_opens.load()==0);
    if (trace_owner_window_only) {
      first_forbidden.store(nullptr);
      second_forbidden.store(nullptr);
      fs::remove_all(dir);
      return;
    }
    assert(!risk::DurableQuantityRiskLedgerV1::
        recover_from_cumulative_baseline(risk_path,*manifest,registry,oms,
            second_cumulative_reference,{&third}));
    assert(!positions::PositionDeltaProjectionV2::
        rebuild_from_cumulative_baseline(*manifest,registry,oms,
            second_cumulative_reference,{&third,&third}));
    const auto compact_liabilities=compact_risk->liabilities_snapshot();
    assert(compact_liabilities &&
           compact_liabilities->scopes.size()==full_liabilities->scopes.size() &&
           compact_liabilities->tokens.size()==full_liabilities->tokens.size());
    for (std::size_t i=0;i<full_liabilities->scopes.size();++i) {
      assert(compact_liabilities->scopes[i].scope==
                 full_liabilities->scopes[i].scope &&
             compact_liabilities->scopes[i].maximum_lots==
                 full_liabilities->scopes[i].maximum_lots &&
             compact_liabilities->scopes[i].reserved_lots==
                 full_liabilities->scopes[i].reserved_lots);
    }
    for (std::size_t i=0;i<full_liabilities->tokens.size();++i) {
      const auto& actual=compact_liabilities->tokens[i];
      const auto& expected=full_liabilities->tokens[i];
      assert(actual.admission.token==expected.admission.token &&
             actual.admission.command_id==expected.admission.command_id &&
             actual.admission.intent.intent_id==
                 expected.admission.intent.intent_id &&
             actual.admission.intent.open_quantity_lots==
                 expected.admission.intent.open_quantity_lots &&
             actual.remaining_lots==expected.remaining_lots &&
             actual.cancelled_pending_late_fill==
                 expected.cancelled_pending_late_fill &&
             actual.order_id==expected.order_id &&
             actual.order_revision==expected.order_revision &&
             actual.reservation_id==expected.reservation_id &&
             actual.cancel_fact.has_value()==expected.cancel_fact.has_value());
    }
    assert(compact_position->lots_snapshot()==full_position->lots_snapshot() &&
           compact_position->execution_identities()==
               full_position->execution_identities() &&
           compact_position->correction_identities()==
               full_position->correction_identities() &&
           forbidden_opens.load()==0);
    {
    risk::DurableRiskConsumerCheckpointV1 risk_checkpoint(
        dir/"cumulative.grcp3",87);
    assert(risk_checkpoint.capture_cumulative_baseline(*manifest,registry,
        *compact_risk,oms,second_cumulative_reference,{&third,&fourth},{}));
    assert(risk_checkpoint.verify_cumulative_baseline(*manifest,registry,
        *compact_risk,oms,second_cumulative_reference,{&third,&fourth},{}) &&
        forbidden_opens.load()==0);
    positions::DurablePositionCheckpointV2 position_checkpoint(
        dir/"cumulative.gpc4",88);
    assert(position_checkpoint.capture_cumulative_baseline(*manifest,registry,
        oms,second_cumulative_reference,{&third,&fourth}));
    assert(position_checkpoint.verify_cumulative_baseline(*manifest,registry,
        oms,second_cumulative_reference,{&third,&fourth}) &&
        forbidden_opens.load()==0);
    const auto combined=source_retirement::CurrentRetirementViewV1::
        read_combined(*manifest,registry,oms,*compact_risk,risk_checkpoint,
            position_checkpoint,second_cumulative_reference,
            {&third,&fourth},{},{1,10,99});
    assert(combined && combined->combined.risk_reserved_lots==0 &&
           combined->combined.position.delta_lots(1,10,99)==4 &&
           combined->evidence_kind==source_retirement::
               CurrentRetirementEvidenceKindV1::CumulativeBaseline &&
           combined->combined.successor_cut==
               second_cumulative_reference.cumulative.cut &&
           std::count_if(combined->source_states.begin(),
               combined->source_states.end(),[](const auto& source) {
                 return source.state==source_retirement::
                     RetirementSourceStateV1::RetiredHistory;
               })==2 && forbidden_opens.load()==0);
    assert(third.append_non_economic({707,1,7,80,3,507,707,1}).ack==
           execution::AckLevel::BusinessApplied);
    assert(!compact_position->lots_snapshot() &&
           !risk_checkpoint.verify_cumulative_baseline(*manifest,registry,
               *compact_risk,oms,second_cumulative_reference,
               {&third,&fourth},{}) &&
           !position_checkpoint.verify_cumulative_baseline(*manifest,registry,
               oms,second_cumulative_reference,{&third,&fourth}));
    assert(risk_checkpoint.capture_cumulative_baseline(*manifest,registry,
        *compact_risk,oms,second_cumulative_reference,{&third,&fourth},{}));
    assert(risk_checkpoint.verify_cumulative_baseline(*manifest,registry,
        *compact_risk,oms,second_cumulative_reference,{&third,&fourth},{}) &&
        !position_checkpoint.verify_cumulative_baseline(*manifest,registry,
            oms,second_cumulative_reference,{&third,&fourth}));
    assert(!source_retirement::CurrentRetirementViewV1::read_combined(
        *manifest,registry,oms,*compact_risk,risk_checkpoint,
        position_checkpoint,second_cumulative_reference,{&third,&fourth},
        {},{1,10,99}));
    assert(position_checkpoint.capture_cumulative_baseline(*manifest,registry,
        oms,second_cumulative_reference,{&third,&fourth}));
    assert(position_checkpoint.verify_cumulative_baseline(*manifest,registry,
        oms,second_cumulative_reference,{&third,&fourth}) &&
        forbidden_opens.load()==0);
    assert(source_retirement::CurrentRetirementViewV1::read_combined(
        *manifest,registry,oms,*compact_risk,risk_checkpoint,
        position_checkpoint,second_cumulative_reference,{&third,&fourth},
        {},{1,10,99}));
    }
    risk::DurableRiskConsumerCheckpointV1 recovered_risk_checkpoint(
        dir/"cumulative.grcp3",87,
        risk::RiskConsumerCheckpointOpenModeV1::RecoverExisting);
    positions::DurablePositionCheckpointV2 recovered_position_checkpoint(
        dir/"cumulative.gpc4",88,
        positions::PositionCheckpointOpenModeV2::RecoverExisting);
    assert(recovered_risk_checkpoint.healthy() &&
           recovered_position_checkpoint.healthy() &&
           recovered_risk_checkpoint.verify_cumulative_baseline(*manifest,
               registry,*compact_risk,oms,second_cumulative_reference,
               {&third,&fourth},{}) &&
           recovered_position_checkpoint.verify_cumulative_baseline(*manifest,
               registry,oms,second_cumulative_reference,{&third,&fourth}) &&
           forbidden_opens.load()==0);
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
        risk::RiskJournalOpenModeV1::RecoverExisting,{},verify_old);
    oms::DurableReservationLedger oms(oms_path);
    execution::ExecutionIngressJournal old(old_path,old_stream,{},
        execution::IngressOpenMode::RecoverExisting,{},{},verify_old);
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
        dir/"third.gtt",third,registry,3);
    assert(terminal && producer.close(*terminal));
    const std::vector<const execution::ExecutionIngressJournal*> sources{
        &old,&next,&third,&fourth};
    risk::DurableRiskConsumerCheckpointV1 risk_checkpoint(dir/"third.grcp",83);
    positions::DurablePositionCheckpointV2 position_checkpoint(
        dir/"third.gpc2",84,
        positions::PositionCheckpointOpenModeV2::CreateIfMissing,{},
        verify_old);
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
        risk::RiskJournalOpenModeV1::RecoverExisting,{},verify_old);
    oms::DurableReservationLedger oms(oms_path);
    execution::ExecutionIngressJournal old(old_path,old_stream,{},
        execution::IngressOpenMode::RecoverExisting,{},{},verify_old);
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
        dir/"fifth.gpc2",86,
        positions::PositionCheckpointOpenModeV2::CreateIfMissing,{},
        verify_old);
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
    third_anchor=*anchor;
    const auto third_cumulative=source_retirement::
        CumulativeMaterializedBaselineV2::publish_extend(
            {dir/"third.gha",dir/"third.ghb",
             dir/"third-cumulative.ghb2"},second_cumulative_reference,
            *retired,*anchor,*transition,history,current);
    assert(third_cumulative && third_cumulative->retired_sources().size()==3);
    const auto prior_payload=execution_flow::MaterializedBaselineFormatV1::
        inspect_frame(third_cumulative->latest_reference().baseline_path,
                      third_cumulative->latest_reference().baseline_cut);
    assert(prior_payload && prior_payload->payload.lots.size()==1 &&
           prior_payload->payload.lots[0].lots==4 &&
           prior_payload->payload.risk_scopes.size()==1 &&
           prior_payload->payload.risk_scopes[0].reserved_lots==0);
    assert(!execution_flow::CumulativeBaselineFormatV2::publish_refresh(
        dir/"wrong-refresh.ghb2",second_cumulative_reference,
        third_cumulative->latest_reference(),registry,*fifth_manifest,sources));
    const auto old_before_correction=wal_snapshot(old_path);
    const auto next_before_correction=wal_snapshot(next_path);
    const auto third_before_correction=wal_snapshot(third_path);
    assert(fourth.append_non_economic({702,1,7,70,2,502,702,1}).ack==
           execution::AckLevel::BusinessApplied);
    execution::ExecutionCorrectionV2 reverse{
        703,1,7,70,1,3,900,700,{1,7,4001,500},0,1,
        execution::CorrectionKindV2::Reverse};
    reverse.source_key={1,70,7,1,703};
    reverse.target_source_key={1,90,7,42,700};
    assert(fourth.commit_raw_correction(reverse).ack==
           execution::AckLevel::DurableCommitted);
    forbidden_opens.store(0);
    first_forbidden.store(old_path.c_str());
    second_forbidden.store(next_path.c_str());
    third_forbidden.store(third_path.c_str());
    const auto old_baseline_unavailable=[&] {
      return !execution_flow::CumulativeBaselineFormatV2::recover(
                  third_cumulative->reference(),registry,*fifth_manifest,
                  {&fourth,&fifth}) &&
          !positions::PositionDeltaProjectionV2::
              rebuild_from_cumulative_baseline(*fifth_manifest,registry,oms,
                  third_cumulative->reference(),{&fourth,&fifth}) &&
          forbidden_opens.load()==0;
    };
    assert(old_baseline_unavailable());
    assert(!execution_flow::CumulativeBaselineFormatV2::recover(
        third_cumulative->reference(),registry,*fifth_manifest,
        {&fourth,&fifth}));
    assert(!risk::DurableQuantityRiskLedgerV1::
        recover_from_cumulative_baseline(risk_path,*fifth_manifest,registry,
            oms,third_cumulative->reference(),{&fourth,&fifth}));
    assert(!positions::PositionDeltaProjectionV2::
        rebuild_from_cumulative_baseline(*fifth_manifest,registry,oms,
            third_cumulative->reference(),{&fourth,&fifth}));
    assert(forbidden_opens.load()==0);
    first_forbidden.store(nullptr);
    second_forbidden.store(nullptr);
    third_forbidden.store(nullptr);
    execution::CorrectionFileIdentityV2 correction_identity{};
    {
      execution::DurableCorrectionJournalV2 initial(dir/"late.gtc");
      assert(initial.healthy() && initial.commit(reverse)==
             execution::CorrectionStatusV2::DurableCommitted &&
             initial.file_identity());
      correction_identity=*initial.file_identity();
    }
    assert(old_baseline_unavailable());
    execution::DurableCorrectionJournalV2 corrections(
        dir/"late.gtc",execution::CorrectionJournalOpenModeV2::RecoverExisting,
        correction_identity);
    assert(corrections.healthy());
    const execution_flow::CorrectionBindingV2 logical{
        reverse.target,reverse.target_source_key,reverse.source_key,900,93};
    const auto binding=execution_flow::bind_correction_file(logical,
                                                            corrections);
    assert(binding);
    execution_flow::DurableCorrectionRecoveryV2 recovery(dir/"late.gtr",
                                                        *binding);
    assert(risk.register_pending_correction(1,fill,fourth,reverse,
                                            corrections,recovery));
    assert(old_baseline_unavailable());
    assert(recovery.reconcile(old,fourth,corrections,oms)==
           execution_flow::CorrectionFlowStatusV2::Applied);
    assert(old_baseline_unavailable());
    assert(risk::ExternalCorrectionReconcilerV1::reconcile(
        risk,oms,old,fourth,corrections,recovery,1,fill,reverse)==
        risk::CorrectionReconcileStatusV1::Applied);
    assert(old_baseline_unavailable());
    assert(fourth.classify_raw_correction(reverse,corrections)==
           execution::RawCorrectionClassificationStatusV1::Classified);
    assert(!positions::PositionDeltaProjectionV2::
        rebuild_from_cumulative_baseline(*fifth_manifest,registry,oms,
            third_cumulative->reference(),{&fourth,&fifth}) &&
           forbidden_opens.load()==0);
    const positions::CorrectionSourceLocationV2 location{
        fourth_stream,corrections.path(),recovery.path()};
    const std::vector<positions::OpenedCorrectionSourceV2> opened_correction{
        {fourth_stream,&corrections,&recovery}};
    assert(risk_checkpoint.capture(*fifth_manifest,registry,risk,oms,sources,
                                   {{&corrections,&recovery}}));
    assert(position_checkpoint.capture(1,*fifth_manifest,registry,oms,
                                       {location},sources,opened_correction));
    auto corrected=current;
    corrected.risk_corrections={{&corrections,&recovery}};
    corrected.position_corrections={location};
    const auto refreshed=source_retirement::CumulativeMaterializedBaselineV2::
        publish_refresh({dir/"refresh.gha",dir/"refresh.ghb",
                         dir/"refresh.ghb2"},third_cumulative->reference(),
                        *retired,*anchor,*transition,history,corrected);
    assert(refreshed && refreshed->retired_sources().size()==3);
    const auto refreshed_payload=execution_flow::MaterializedBaselineFormatV1::
        inspect_frame(refreshed->latest_reference().baseline_path,
                      refreshed->latest_reference().baseline_cut);
    assert(refreshed_payload &&
           refreshed_payload->payload.risk_scopes.size()==1 &&
           refreshed_payload->payload.risk_scopes[0].reserved_lots==4 &&
           refreshed_payload->payload.correction_identities.size()==1 &&
           refreshed_payload->payload.correction_revisions.size()==1 &&
           (refreshed_payload->payload.lots.empty() ||
            (refreshed_payload->payload.lots.size()==1 &&
             refreshed_payload->payload.lots[0].lots==0)));
    forbidden_opens.store(0);
    first_forbidden.store(old_path.c_str());
    second_forbidden.store(next_path.c_str());
    third_forbidden.store(third_path.c_str());
    const auto projected_refresh=positions::PositionDeltaProjectionV2::
        rebuild_from_cumulative_baseline(*fifth_manifest,registry,oms,
            refreshed->reference(),{&fourth,&fifth});
    assert(projected_refresh && projected_refresh->correction_identities() &&
           projected_refresh->correction_identities()->size()==1 &&
           projected_refresh->lots_snapshot() &&
           forbidden_opens.load()==0);
    first_forbidden.store(nullptr);
    second_forbidden.store(nullptr);
    third_forbidden.store(nullptr);
    assert(wal_snapshot(old_path)==old_before_correction &&
           wal_snapshot(next_path)==next_before_correction &&
           wal_snapshot(third_path)==third_before_correction);
    assert(!execution_flow::CumulativeBaselineFormatV2::publish_extend(
        dir/"duplicate-retirement.ghb2",third_cumulative->reference(),
        refreshed->latest_reference(),registry,*fifth_manifest,sources));
    unsigned refresh_sync_calls{};
    const auto failed_refresh=execution_flow::CumulativeBaselineFormatV2::
        publish_refresh(dir/"failed-refresh.ghb2",
                        third_cumulative->reference(),
                        refreshed->latest_reference(),registry,
                        *fifth_manifest,sources,
                        [&](int) { return ++refresh_sync_calls==2 ? -1 : 0; });
    assert(!failed_refresh && refresh_sync_calls==2 &&
           fs::file_size(dir/"failed-refresh.ghb2")<
               fs::file_size(dir/"refresh.ghb2"));
    const auto failed_postcheck=execution_flow::CumulativeBaselineFormatV2::
        publish_refresh(dir/"failed-postcheck.ghb2",
                        third_cumulative->reference(),
                        refreshed->latest_reference(),registry,
                        *fifth_manifest,sources,{},[] { return false; });
    assert(!failed_postcheck &&
           fs::file_size(dir/"failed-postcheck.ghb2")<
               fs::file_size(dir/"refresh.ghb2"));
    const auto thrown_postcheck=execution_flow::CumulativeBaselineFormatV2::
        publish_refresh(dir/"thrown-postcheck.ghb2",
                        third_cumulative->reference(),
                        refreshed->latest_reference(),registry,
                        *fifth_manifest,sources,{},[]() -> bool {
                          throw std::runtime_error("post-seal rejection");
                        });
    assert(!thrown_postcheck &&
           fs::file_size(dir/"thrown-postcheck.ghb2")<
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
        recover_next(fifth_manifest_path,*fourth_manifest,registry);
    assert(fifth_manifest);
    oms::DurableReservationLedger oms(oms_path);
    execution::ExecutionIngressJournal fourth(fourth_path,fourth_stream,{},
        execution::IngressOpenMode::RecoverExisting);
    execution::ExecutionIngressJournal fifth(fifth_path,fifth_stream,{},
        execution::IngressOpenMode::RecoverExisting);
    struct stat correction_info{};
    assert(::lstat((dir/"late.gtc").c_str(),&correction_info)==0);
    execution::DurableCorrectionJournalV2 corrections(
        dir/"late.gtc",execution::CorrectionJournalOpenModeV2::RecoverExisting,
        execution::CorrectionFileIdentityV2{
            static_cast<std::uint64_t>(correction_info.st_dev),
            static_cast<std::uint64_t>(correction_info.st_ino)});
    execution_flow::DurableCorrectionRecoveryV2 recovery(dir/"late.gtr");
    assert(oms.healthy() && fourth.healthy() && fifth.healthy() &&
           corrections.healthy() && recovery.healthy() &&
           recovery.checkpointed());
    forbidden_opens.store(0);
    first_forbidden.store(old_path.c_str());
    second_forbidden.store(next_path.c_str());
    third_forbidden.store(third_path.c_str());
    const auto compact_risk=risk::DurableQuantityRiskLedgerV1::
        recover_from_cumulative_baseline(risk_path,*fifth_manifest,registry,
            oms,refreshed_reference,{&fourth,&fifth},
            {{&fourth,&corrections,&recovery,&oms}});
    assert(compact_risk && compact_risk->reserved_lots({1,10,99})==4 &&
           forbidden_opens.load()==0);
    risk::DurableRiskConsumerCheckpointV1 risk_checkpoint(
        dir/"refresh.grcp3",89);
    positions::DurablePositionCheckpointV2 position_checkpoint(
        dir/"refresh.gpc4",90);
    assert(risk_checkpoint.capture_cumulative_baseline(*fifth_manifest,
        registry,*compact_risk,oms,refreshed_reference,{&fourth,&fifth},
        {{&corrections,&recovery}}));
    assert(position_checkpoint.capture_cumulative_baseline(*fifth_manifest,
        registry,oms,refreshed_reference,{&fourth,&fifth}) &&
        forbidden_opens.load()==0);
    const auto combined=source_retirement::CurrentRetirementViewV1::
        read_combined(*fifth_manifest,registry,oms,*compact_risk,
            risk_checkpoint,position_checkpoint,refreshed_reference,
            {&fourth,&fifth},{{&corrections,&recovery}},{1,10,99});
    assert(combined && combined->combined.risk_reserved_lots==4 &&
           combined->combined.position.delta_lots(1,10,99)==0 &&
           std::count_if(combined->source_states.begin(),
               combined->source_states.end(),[](const auto& source) {
                 return source.state==source_retirement::
                     RetirementSourceStateV1::RetiredHistory;
               })==3 && forbidden_opens.load()==0);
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
    execution::ExecutionIngressJournal sixth(
        sixth_path,sixth_stream,{},execution::IngressOpenMode::CreateIfMissing,
        {},[](const execution::TradeReportV1&) { return true; });
    assert(sixth.healthy() && registry.register_source(sixth));
    assert(sixth.enable_strict_trade_admission());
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
    oms::DurableReservationLedger oms(oms_path);
    struct stat correction_info{};
    assert(::lstat((dir/"late.gtc").c_str(),&correction_info)==0);
    execution::DurableCorrectionJournalV2 corrections(
        dir/"late.gtc",execution::CorrectionJournalOpenModeV2::RecoverExisting,
        execution::CorrectionFileIdentityV2{
            static_cast<std::uint64_t>(correction_info.st_dev),
            static_cast<std::uint64_t>(correction_info.st_ino)});
    execution_flow::DurableCorrectionRecoveryV2 recovery(dir/"late.gtr");
    assert(oms.healthy() && corrections.healthy() && recovery.healthy() &&
           recovery.checkpointed());
    forbidden_opens.store(0);
    first_forbidden.store(old_path.c_str());
    second_forbidden.store(next_path.c_str());
    third_forbidden.store(third_path.c_str());
    const auto recovered=execution_flow::CumulativeBaselineFormatV2::recover(
        refreshed_reference,registry,*sixth_manifest,
        {&fourth,&fifth,&sixth});
    assert(recovered && recovered->retired_sources().size()==3 &&
           forbidden_opens.load()==0);
    const auto refreshed_archive=execution_flow::HistoricalFactArchiveV1::
        recover(refreshed_reference.archive.path,refreshed_reference.archive.cut);
    assert(refreshed_archive &&
           refreshed_archive->format_version()==(v9 ? 3 : 2) &&
           refreshed_archive->facts().front().reconciled_reservation_id==
               (v9 ? 801 : 0));
    auto compact_risk=risk::DurableQuantityRiskLedgerV1::
        recover_from_cumulative_baseline(risk_path,*sixth_manifest,registry,
            oms,refreshed_reference,{&fourth,&fifth,&sixth},
            {{&fourth,&corrections,&recovery,&oms}},verify_old);
    const auto compact_position=positions::PositionDeltaProjectionV2::
        rebuild_from_cumulative_baseline(*sixth_manifest,registry,oms,
            refreshed_reference,{&fourth,&fifth,&sixth});
    assert(compact_risk && compact_position &&
           compact_risk->reserved_lots({1,10,99})==4 &&
           compact_position->correction_identities() &&
           compact_position->correction_identities()->size()==1 &&
           forbidden_opens.load()==0);
    risk::DurableRiskConsumerCheckpointV1 risk_checkpoint(
        dir/"refresh.grcp3",89,
        risk::RiskConsumerCheckpointOpenModeV1::RecoverExisting);
    positions::DurablePositionCheckpointV2 position_checkpoint(
        dir/"refresh.gpc4",90,
        positions::PositionCheckpointOpenModeV2::RecoverExisting);
    assert(risk_checkpoint.healthy() && position_checkpoint.healthy() &&
           risk_checkpoint.capture_cumulative_baseline(*sixth_manifest,
               registry,*compact_risk,oms,refreshed_reference,
               {&fourth,&fifth,&sixth},{{&corrections,&recovery}}) &&
           position_checkpoint.capture_cumulative_baseline(*sixth_manifest,
               registry,oms,refreshed_reference,{&fourth,&fifth,&sixth}) &&
           forbidden_opens.load()==0);
    const auto combined=source_retirement::CurrentRetirementViewV1::
        read_combined(*sixth_manifest,registry,oms,*compact_risk,
            risk_checkpoint,position_checkpoint,refreshed_reference,
            {&fourth,&fifth,&sixth},{{&corrections,&recovery}},{1,10,99});
    assert(combined && combined->source_states.size()==6 &&
           combined->combined.risk_reserved_lots==4 &&
           std::count_if(combined->source_states.begin(),
               combined->source_states.end(),[](const auto& source) {
                 return source.state==source_retirement::
                     RetirementSourceStateV1::RetiredHistory;
               })==3 && forbidden_opens.load()==0);
    if (mutation==4) {
      first_forbidden.store(nullptr);
      second_forbidden.store(nullptr);
      third_forbidden.store(nullptr);
      execution::ExecutionIngressJournal old(old_path,old_stream,{},
          execution::IngressOpenMode::RecoverExisting,{},{},verify_old);
      execution::ExecutionIngressJournal next(next_path,next_stream,{},
          execution::IngressOpenMode::RecoverExisting);
      execution::ExecutionIngressJournal third(third_path,third_stream,{},
          execution::IngressOpenMode::RecoverExisting);
      assert(old.healthy() && next.healthy() && third.healthy() &&
             third_anchor);
      gateway_sim::SimulatedProducerEpochV1 producer(dir/"third.gtp",third,
          registry,gateway_sim::SimulatedProducerOpenModeV1::RecoverExisting);
      const auto terminal=gateway_sim::SimulatedTerminalCandidateV1::recover(
          dir/"third.gtt");
      const auto transition=source_retirement::DurableRetirementTransitionV1::
          recover_bound(dir/"third.gtrt",third_transition_cut);
      assert(terminal && transition);
      const std::vector<const execution::ExecutionIngressJournal*> all_sources{
          &old,&next,&third,&fourth,&fifth,&sixth};
      const source_retirement::RetirementHistoryInputsV1 history{
          *fourth_manifest,registry,third,*terminal,producer,all_sources};
      const auto retired=source_retirement::DurableSuccessorManifestV1::
          recover_historical_prefix(dir/"third.gtm4",*transition,history,
                                    third_history_cut);
      assert(retired);
      risk::DurableRiskConsumerCheckpointV1 origin_risk_checkpoint(
          dir/"sixth-origin.grcp",91);
      positions::DurablePositionCheckpointV2 origin_position_checkpoint(
          dir/"sixth-origin.gpc2",92,
        positions::PositionCheckpointOpenModeV2::CreateIfMissing,{},
        verify_old);
      const positions::CorrectionSourceLocationV2 correction_location{
          fourth_stream,corrections.path(),recovery.path()};
      assert(origin_risk_checkpoint.capture(*sixth_manifest,registry,
          *compact_risk,oms,all_sources,{{&corrections,&recovery}}));
      assert(origin_position_checkpoint.capture(1,*sixth_manifest,registry,
          oms,{correction_location},all_sources,
          {{fourth_stream,&corrections,&recovery}}));
      const source_retirement::RetirementReadinessInputsV1 current{
          *sixth_manifest,registry,third,*terminal,producer,oms,*compact_risk,
          origin_risk_checkpoint,origin_position_checkpoint,all_sources,
          {{&corrections,&recovery}},{correction_location}};
      assert(!source_retirement::CumulativeMaterializedBaselineV2::
          publish_refresh({dir/"missing-anchor.gha",
                           dir/"missing-anchor.ghb",
                           dir/"missing-anchor.ghb2"},refreshed_reference,
              *retired,*third_anchor,*transition,history,current));
      assert(!fs::exists(dir/"missing-anchor.gha"));
      if (test_admission) {
        std::puts("prepared");
        std::fflush(stdout);
        assert(std::getchar()=='A');
        source_retirement::BaselineRefreshAdmissionV2 admission{};
        source_retirement::CumulativePublicationHooksV2 pending;
        pending.refresh_admission=&admission;
        const auto denied=source_retirement::CumulativeMaterializedBaselineV2::publish_refresh(
            {dir/"rebased.gha",dir/"rebased.ghb",dir/"rebased.ghb2",
             dir/"rebased.gtm5"},refreshed_reference,*retired,*third_anchor,*transition,
            history,current,pending);
        assert(!denied && admission==source_retirement::BaselineRefreshAdmissionV2::TradingActive);
        for (const auto* name:{"rebased.gha","rebased.ghb","rebased.ghb2","rebased.gtm5"})
          assert(!fs::exists(dir/name));
        std::puts("deferred");
        std::fflush(stdout);
        assert(std::getchar()=='R');
      }
      source_retirement::BaselineRefreshAdmissionV2 admission{};
      source_retirement::CumulativePublicationHooksV2 retry;
      retry.refresh_admission=&admission;
      const auto rebased=source_retirement::
          CumulativeMaterializedBaselineV2::publish_refresh(
              {dir/"rebased.gha",dir/"rebased.ghb",dir/"rebased.ghb2",
               dir/"rebased.gtm5"},refreshed_reference,*retired,
              *third_anchor,*transition,history,current,retry);
      assert(admission==source_retirement::BaselineRefreshAdmissionV2::Admitted);
      assert(rebased && fs::exists(dir/"rebased.gtm5") &&
             rebased->retired_sources().size()==3);
      const auto fresh_anchor=source_retirement::
          DurableCurrentLineageAnchorV1::recover(dir/"rebased.gtm5",
              *transition,history,current);
      const auto rebased_frame=execution_flow::
          MaterializedBaselineFormatV1::inspect_frame(
              rebased->latest_reference().baseline_path,
              rebased->latest_reference().baseline_cut);
      assert(fresh_anchor && rebased_frame &&
             rebased_frame->lineage[2].path==fresh_anchor->path() &&
             rebased_frame->lineage[2].cut==fresh_anchor->bound_cut() &&
             rebased_frame->lineage[2].cut!=third_anchor->bound_cut());
      compact_risk.reset();
      first_forbidden.store(old_path.c_str());
      second_forbidden.store(next_path.c_str());
      third_forbidden.store(third_path.c_str());
      const auto rebased_recovered=execution_flow::
          CumulativeBaselineFormatV2::recover(rebased->reference(),registry,
              *sixth_manifest,{&fourth,&fifth,&sixth});
      assert(rebased_recovered &&
             rebased_recovered->retired_sources().size()==3 &&
             forbidden_opens.load()==0);
      const auto rebased_risk=risk::DurableQuantityRiskLedgerV1::
          recover_from_cumulative_baseline(risk_path,*sixth_manifest,registry,
              oms,rebased->reference(),{&fourth,&fifth,&sixth},
              {{&fourth,&corrections,&recovery,&oms}});
      const auto rebased_position=positions::PositionDeltaProjectionV2::
          rebuild_from_cumulative_baseline(*sixth_manifest,registry,oms,
              rebased->reference(),{&fourth,&fifth,&sixth});
      assert(rebased_risk && rebased_position);
      risk::DurableRiskConsumerCheckpointV1 rebased_risk_checkpoint(
          dir/"rebased.grcp3",93);
      positions::DurablePositionCheckpointV2 rebased_position_checkpoint(
          dir/"rebased.gpc4",94);
      assert(rebased_risk_checkpoint.capture_cumulative_baseline(
          *sixth_manifest,registry,*rebased_risk,oms,rebased->reference(),
          {&fourth,&fifth,&sixth},{{&corrections,&recovery}}));
      assert(rebased_position_checkpoint.capture_cumulative_baseline(
          *sixth_manifest,registry,oms,rebased->reference(),
          {&fourth,&fifth,&sixth}));
      const auto rebased_combined=source_retirement::CurrentRetirementViewV1::
          read_combined(*sixth_manifest,registry,oms,*rebased_risk,
              rebased_risk_checkpoint,rebased_position_checkpoint,
              rebased->reference(),{&fourth,&fifth,&sixth},
              {{&corrections,&recovery}},{1,10,99});
      assert(rebased_combined && rebased_combined->source_states.size()==6 &&
             rebased_combined->combined.risk_reserved_lots==4 &&
             forbidden_opens.load()==0);
      execution::ExecutionCorrectionV2 pending{
          708,1,7,60,1,2,901,700,{1,7,4001,500},1,2,
          execution::CorrectionKindV2::Reverse};
      pending.source_key={1,60,7,1,708};
      pending.target_source_key={1,90,7,42,700};
      assert(fifth.commit_raw_correction(pending).ack==
             execution::AckLevel::DurableCommitted);
      assert(!source_retirement::CurrentRetirementViewV1::read_combined(
          *sixth_manifest,registry,oms,*rebased_risk,rebased_risk_checkpoint,
          rebased_position_checkpoint,rebased->reference(),
          {&fourth,&fifth,&sixth},{{&corrections,&recovery}},
          {1,10,99}));
      assert(!rebased_risk->liabilities_snapshot() &&
             !rebased_position->lots_snapshot() &&
             forbidden_opens.load()==0);
      first_forbidden.store(nullptr);
      second_forbidden.store(nullptr);
      third_forbidden.store(nullptr);
      return;
    }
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
    assert(!compact_risk->liabilities_snapshot() &&
           !compact_position->lots_snapshot() &&
           !source_retirement::CurrentRetirementViewV1::read_combined(
               *sixth_manifest,registry,oms,*compact_risk,risk_checkpoint,
               position_checkpoint,refreshed_reference,
               {&fourth,&fifth,&sixth},{{&corrections,&recovery}},
               {1,10,99}) &&
           !risk_checkpoint.verify_cumulative_baseline(*sixth_manifest,
               registry,*compact_risk,oms,refreshed_reference,
               {&fourth,&fifth,&sixth},{{&corrections,&recovery}}) &&
           !position_checkpoint.verify_cumulative_baseline(*sixth_manifest,
               registry,oms,refreshed_reference,
               {&fourth,&fifth,&sixth}));
    assert(forbidden_opens.load()==0);
    first_forbidden.store(nullptr);
    second_forbidden.store(nullptr);
    third_forbidden.store(nullptr);
  }
}

int main(int argc,char** argv) {
  if (argc==2 && std::string(argv[1])=="--trace-owner-window") {
    trace_owner_window_only=true;
    run_case(4);
    return 0;
  }
  if (argc==2 && std::string(argv[1])=="--late-replacement") {
    run_case(4,true,true);
    return 0;
  }
  if (argc==2 && std::string(argv[1])=="--admission") {
    test_admission=true;
    run_case(4,true);
    return 0;
  }
  if (argc==2 && std::string(argv[1])=="--v9") {
    run_case(4,true);
    return 0;
  }
  assert(argc==1);
  for (int mutation=0;mutation<5;++mutation) run_case(mutation);
}
