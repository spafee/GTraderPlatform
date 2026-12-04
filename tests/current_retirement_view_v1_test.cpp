#include <gtrader/source_retirement/current_retirement_view_v1.hpp>
#include <gtrader/risk/external_correction_reconciler_v1.hpp>
#include <gtrader/risk/external_fill_reconciler_v1.hpp>
#include <gtrader/execution_flow/historical_fact_archive_v1.hpp>
#include <gtrader/execution_flow/retired_lineage_proof_v1.hpp>
#include <gtrader/source_retirement/materialized_baseline_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>
#include "durable_risk_trace_marker.hpp"

#include <algorithm>
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <atomic>
#include <cerrno>
#include <cstdarg>
#include <cstring>
#include <dlfcn.h>
#include <filesystem>
#include <functional>
#include <fcntl.h>
#include <sys/file.h>
#include <string>
#include <unistd.h>

namespace {
std::atomic<const char*> forbidden_retired_wal{nullptr};
std::atomic<unsigned> forbidden_retired_opens{0};
bool trace_owner_window_only{};
}

extern "C" int open(const char* path,int flags,...) {
  const auto* forbidden=forbidden_retired_wal.load();
  if (forbidden && path && std::strcmp(path,forbidden)==0) {
    forbidden_retired_opens.fetch_add(1);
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

int main(int argc,char** argv) {
  trace_owner_window_only=argc==2 &&
      std::string(argv[1])=="--trace-owner-window";
  const bool test_late_replacement=argc==2 && std::string(argv[1])=="--late-replacement";
  assert(argc==1 || test_late_replacement || trace_owner_window_only);
  using namespace gtrader;
  namespace fs=std::filesystem;
  std::string pattern="/tmp/gtrader-current-retirement-XXXXXX";
  assert(::mkdtemp(pattern.data()));
  const fs::path dir(pattern);
  const execution::IngressStreamV1 old_stream{1,90,7,42};
  const execution::IngressStreamV1 next_stream{1,90,7,43};
  // A later registration sorts before the old streams in GTM3, while GTS1
  // still appends it after them.
  const execution::IngressStreamV1 third_stream{1,80,7,1};
  const auto same_stream=[](const execution::IngressStreamV1& a,
                            const execution::IngressStreamV1& b) {
    return a.tenant_id==b.tenant_id &&
           a.producer_id==b.producer_id &&
           a.partition_key==b.partition_key && a.epoch==b.epoch;
  };
  const auto roles_are_complete=[&](
      const source_retirement::CurrentRetirementReadV1& read) {
    if (read.source_states.size()!=3) return false;
    const auto retired_count=std::count_if(read.source_states.begin(),
        read.source_states.end(),[&](const auto& item) {
          return item.state==source_retirement::
              RetirementSourceStateV1::RetiredHistory &&
              same_stream(item.source,old_stream) &&
              item.reason==source_retirement::RetirementSourceReasonV1::None;
        });
    const auto active_count=[&](const execution::IngressStreamV1& expected) {
      return std::count_if(read.source_states.begin(),
          read.source_states.end(),[&](const auto& item) {
          return item.state==source_retirement::
              RetirementSourceStateV1::Active &&
              same_stream(item.source,expected) &&
              item.reason==source_retirement::RetirementSourceReasonV1::None;
        });
    };
    return retired_count==1 && active_count(next_stream)==1 &&
           active_count(third_stream)==1;
  };
  const auto old_path=dir/"old.gtw",next_path=dir/"next.gtw";
  const auto third_path=dir/"third.gtw",registry_path=dir/"sources.gts";
  const auto base_path=dir/"base.gtm",latest_path=dir/"latest.gtm";
  const auto risk_path=dir/"risk.grk",oms_path=dir/"orders.omj";
  const auto correction_path=dir/"late.gtc";
  const auto recovery_path=dir/"late.gtr";
  const execution::TradeReportV1 fill{
      {700,1,7,90,1,800,700,1},500,901,1,10,4001,7,99,
      contracts::Side::Buy,4,90};
  std::uint64_t witnessed_reservation=801;
  std::function<void()> observe_verification;
  const auto verify_old=[&](const execution::TradeReportV1& report,
      const execution::IngressReconciliationWitnessV1& witness) {
    using Verification=execution::IngressReconciliationVerificationV1;
    if (report.execution_id!=fill.execution_id ||
        witness.authority_bytes!=std::vector<std::uint8_t>{1})
      return Verification(false);
    if (observe_verification) observe_verification();
    return Verification::for_external_reservation(witnessed_reservation);
  };
  execution::ExecutionCorrectionV2 reverse{
      703,1,7,80,1,3,900,700,{1,7,4001,500},0,1,
      execution::CorrectionKindV2::Reverse};
  reverse.source_key={1,80,7,1,703};
  reverse.target_source_key={1,90,7,42,700};
  execution::CorrectionFileIdentityV2 correction_identity{};
  std::optional<source_retirement::DurableSuccessorManifestV1> retired;
  std::array<std::uint64_t,4> retired_cut{};
  std::array<std::uint64_t,4> transition_cut{};
  std::array<std::uint64_t,4> anchor_cut{};
  std::optional<execution_flow::HistoricalBaselineReferenceV1>
      saved_baseline,bad_reservation_baseline;
  {
    execution::ExecutionIngressJournal old(old_path,old_stream);
    execution::ExecutionIngressJournal next(next_path,next_stream);
    execution_flow::DurableIngressSourceRegistry registry(registry_path);
    assert(old.healthy() && next.healthy() && registry.register_source(old));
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
    execution::ExecutionIngressJournal next(next_path,next_stream,{},
        execution::IngressOpenMode::RecoverExisting);
    oms::DurableReservationLedger oms(oms_path);
    assert(risk.healthy() && next.healthy() && oms.healthy());
    assert(risk.set_limit({1,10,99},5));
    const contracts::ExecutionIntentV1 intent{
        100,1,10,300,7,99,contracts::Side::Buy,100,4,0};
    assert(risk.admit(1,intent).admission);
    assert(risk.bind_route(1,901,1,801));
    assert(oms.add({1,901,1,10,7,99,4,contracts::Side::Buy})==
           oms::Status::Ok);
    assert(oms.reserve_external(91,1,901,1,801,4)==oms::Status::Ok);
    {
      execution::ExecutionIngressJournal writer(old_path,old_stream,{},
          execution::IngressOpenMode::RecoverExisting,{},
          [](const execution::TradeReportV1&) { return false; });
      assert(writer.commit_raw_trade(fill).status==
             execution::IngressAppendStatus::RawDurable);
    }
    {
      execution::ExecutionIngressJournal pending(old_path,old_stream,{},
          execution::IngressOpenMode::RecoverExisting,{},{},verify_old);
      const auto cut=pending.validated_unclassified_raw_cut();
      assert(cut && pending.reconcile_unclassified_raw({1,*cut,{1}}).status==
             execution::IngressAppendStatus::ReconciliationCommitted);
    }
    execution::ExecutionIngressJournal old(old_path,old_stream,{},
        execution::IngressOpenMode::RecoverExisting,{},{},verify_old);
    assert(old.healthy());
    assert(risk.register_fill(1,92,fill,oms,old));
    assert(oms.apply_external_fill_v2(92,1,7,4001,801,500,4)==
           oms::Status::Ok);
    assert(risk.consume_fill(1,fill,old)==risk::ConsumeStatusV1::Applied);
    gateway_sim::SimulatedProducerEpochV1 producer(dir/"old.gtp",old,registry);
    const auto terminal=gateway_sim::SimulatedTerminalCandidateV1::publish(
        dir/"old.gtt",old,registry,1);
    assert(terminal && producer.close(*terminal));
    risk::DurableRiskConsumerCheckpointV1 risk_checkpoint(dir/"old.grcp",77);
    positions::DurablePositionCheckpointV2 position_checkpoint(
        dir/"old.gpc2",78,
        positions::PositionCheckpointOpenModeV2::CreateIfMissing,{},
        verify_old);
    assert(risk_checkpoint.capture(*base,registry,risk,oms,{&old,&next},{}));
    assert(position_checkpoint.capture(1,*base,registry,oms,{},
        {&old,&next}));
    const source_retirement::RetirementReadinessInputsV1 current{
        *base,registry,old,*terminal,producer,oms,risk,risk_checkpoint,
        position_checkpoint,{&old,&next},{},{}};
    const auto readiness=source_retirement::RetirementReadinessV1::capture(
        current);
    assert(readiness);
    const auto transition=source_retirement::DurableRetirementTransitionV1::
        publish(dir/"old.gtrt",*readiness,current);
    assert(transition);
    transition_cut=transition->bound_cut();
    const source_retirement::RetirementHistoryInputsV1 history{
        *base,registry,old,*terminal,producer,{&old,&next}};
    retired=source_retirement::DurableSuccessorManifestV1::publish(
        dir/"old.gtm4",*transition,history,current);
    assert(retired);
    retired_cut=retired->bound_cut();
  }
  {
    execution_flow::DurableIngressSourceRegistry registry(registry_path,
        execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto first=execution_flow::DurableSourceManifestV1::recover(
        dir/"first.gtm");
    assert(first);
    const auto base=execution_flow::DurableSourceManifestV1::recover_next_prefix(
        base_path,*first,registry);
    assert(base);
    execution::ExecutionIngressJournal old(old_path,old_stream,{},
        execution::IngressOpenMode::RecoverExisting,{},{},verify_old);
    execution::ExecutionIngressJournal next(next_path,next_stream,{},
        execution::IngressOpenMode::RecoverExisting);
    execution::ExecutionIngressJournal third(third_path,third_stream);
    assert(old.healthy() && next.healthy() && third.healthy() &&
           registry.register_source(third));
    assert(third.append_non_economic({701,1,7,80,1,801,701,1}).ack==
           execution::AckLevel::BusinessApplied);
    const auto latest=execution_flow::DurableSourceManifestV1::publish_next(
        latest_path,3,registry,{old_stream,next_stream,third_stream},*base);
    assert(latest && latest->contains_ancestor(*base));
  }
  {
    execution_flow::DurableIngressSourceRegistry registry(registry_path,
        execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto first=execution_flow::DurableSourceManifestV1::recover(
        dir/"first.gtm");
    assert(first);
    const auto base=execution_flow::DurableSourceManifestV1::recover_next_prefix(
        base_path,*first,registry);
    assert(base);
    const auto latest=execution_flow::DurableSourceManifestV1::recover_next(
        latest_path,*base,registry);
    assert(latest && latest->contains_ancestor(*base));
    risk::DurableQuantityRiskLedgerV1 risk(risk_path,*latest,registry,
        risk::RiskJournalOpenModeV1::RecoverExisting,{},verify_old);
    execution::ExecutionIngressJournal old(old_path,old_stream,{},
        execution::IngressOpenMode::RecoverExisting,{},{},verify_old);
    execution::ExecutionIngressJournal next(next_path,next_stream,{},
        execution::IngressOpenMode::RecoverExisting);
    execution::ExecutionIngressJournal third(third_path,third_stream,{},
        execution::IngressOpenMode::RecoverExisting);
    oms::DurableReservationLedger oms(oms_path);
    gateway_sim::SimulatedProducerEpochV1 producer(dir/"old.gtp",old,registry,
        gateway_sim::SimulatedProducerOpenModeV1::RecoverExisting);
    const auto terminal=gateway_sim::SimulatedTerminalCandidateV1::recover(
        dir/"old.gtt");
    const auto transition=source_retirement::DurableRetirementTransitionV1::
        recover_bound(dir/"old.gtrt",transition_cut);
    assert(oms.healthy() && risk.healthy() && old.healthy() &&
           next.healthy() && third.healthy() && terminal && transition);
    risk::DurableRiskConsumerCheckpointV1 risk_checkpoint(dir/"current.grcp",79);
    positions::DurablePositionCheckpointV2 position_checkpoint(
        dir/"current.gpc2",80,
        positions::PositionCheckpointOpenModeV2::CreateIfMissing,{},
        verify_old);
    const std::vector<const execution::ExecutionIngressJournal*> sources{
        &old,&next,&third};
    assert(risk_checkpoint.capture(*latest,registry,risk,oms,sources,{}));
    assert(position_checkpoint.capture(1,*latest,registry,oms,{},sources));
    const source_retirement::RetirementHistoryInputsV1 history{
        *base,registry,old,*terminal,producer,sources};
    const source_retirement::RetirementReadinessInputsV1 current{
        *latest,registry,old,*terminal,producer,oms,risk,risk_checkpoint,
        position_checkpoint,sources,{},{}};
    assert(!source_retirement::DurableCurrentLineageAnchorV1::publish(
        dir/"prepared-fault.gtm5",*retired,*transition,history,current,
        [](int,bool sealing) { return sealing ? 0 : -1; }));
    assert(!source_retirement::DurableCurrentLineageAnchorV1::recover(
        dir/"prepared-fault.gtm5",*transition,history,current));
    assert(!source_retirement::DurableCurrentLineageAnchorV1::publish(
        dir/"seal-fault.gtm5",*retired,*transition,history,current,
        [](int,bool sealing) { return sealing ? -1 : 0; }));
    if (const auto sealed_after_fault=source_retirement::
            DurableCurrentLineageAnchorV1::recover(
                dir/"seal-fault.gtm5",*transition,history,current)) {
      assert(sealed_after_fault->read_combined(*transition,history,current,
                                               {1,10,99}));
    }
    assert(!source_retirement::DurableSuccessorManifestV1::recover(
        dir/"old.gtm4",*transition,history));
    retired.reset();
    retired=source_retirement::DurableSuccessorManifestV1::
        recover_historical_prefix(dir/"old.gtm4",*transition,history,
                                  retired_cut);
    assert(retired);
    assert(retired->validates_historical_prefix(*transition,history));
    assert(source_retirement::CurrentRetirementViewV1::inspect(
        *retired,*transition,history,current,old_stream).state==
        source_retirement::RetirementSourceStateV1::RetiredHistory);
    assert(source_retirement::CurrentRetirementViewV1::inspect(
        *retired,*transition,history,current,third_stream).state==
        source_retirement::RetirementSourceStateV1::Active);
    const auto combined=source_retirement::CurrentRetirementViewV1::
        read_combined(*retired,*transition,history,current,{1,10,99});
    assert(combined && combined->combined.position.delta_lots(1,10,99)==4 &&
           combined->combined.risk_reserved_lots==0 &&
           !combined->current_readiness_evidence.empty() &&
           roles_are_complete(*combined));
    assert(!source_retirement::CurrentRetirementViewV1::read_combined(
        *retired,*transition,history,current,{0,10,99}));
    const auto anchor=source_retirement::DurableCurrentLineageAnchorV1::
        publish(dir/"current.gtm5",*retired,*transition,history,current);
    assert(anchor);
    anchor_cut=anchor->bound_cut();
    assert(anchor->retired_cut()==retired_cut);
    assert(anchor->read_combined(*transition,history,current,{1,10,99}));
    const auto archive=execution_flow::HistoricalFactArchiveV1::publish(
        dir/"history.gha",registry,*latest,
        {{&old,nullptr},{&next,nullptr},{&third,nullptr}});
    assert(archive);
    const auto proof=execution_flow::RetiredLineageProofV1::recover(
        transition->path(),retired->path(),dir/"current.gtm5",
        *archive,registry,*latest);
    assert(proof && proof->retired_stream().epoch==old_stream.epoch &&
           proof->terminal_sequence()==old.last_classified_sequence() &&
           proof->archive_cut()==archive->bound_cut());
    assert(execution_flow::RetiredLineageProofV1::recover(
        transition->path(),retired->path(),dir/"current.gtm5",
        *archive,registry,*latest,anchor_cut));
    const auto hidden_candidate=dir/"candidate-hidden.gtt";
    bool swapped_candidate=false;
    assert(!execution_flow::RetiredLineageProofV1::recover(
        transition->path(),retired->path(),dir/"current.gtm5",
        *archive,registry,*latest,anchor_cut,[&] {
          fs::rename(terminal->path(),hidden_candidate);
          fs::copy_file(hidden_candidate,terminal->path());
          swapped_candidate=true;
        }));
    assert(swapped_candidate);
    fs::remove(terminal->path());
    fs::rename(hidden_candidate,terminal->path());
    const auto hidden_anchor=dir/"current-hidden.gtm5";
    fs::rename(dir/"current.gtm5",hidden_anchor);
    fs::copy_file(hidden_anchor,dir/"current.gtm5");
    assert(!execution_flow::RetiredLineageProofV1::recover(
        transition->path(),retired->path(),dir/"current.gtm5",
        *archive,registry,*latest,anchor_cut));
    fs::remove(dir/"current.gtm5");
    fs::rename(hidden_anchor,dir/"current.gtm5");
    const auto terminal_size=fs::file_size(old_path);
    {
      const int old_fd=::open(old_path.c_str(),O_WRONLY|O_APPEND);
      assert(old_fd>=0);
      const std::uint8_t extra_byte{0x42};
      assert(::write(old_fd,&extra_byte,1)==1 && ::fsync(old_fd)==0 &&
             ::close(old_fd)==0);
      assert(!execution_flow::RetiredLineageProofV1::recover(
          transition->path(),retired->path(),dir/"current.gtm5",
          *archive,registry,*latest));
      fs::resize_file(old_path,terminal_size);
    }
    assert(execution_flow::RetiredLineageProofV1::recover(
        transition->path(),retired->path(),dir/"current.gtm5",
        *archive,registry,*latest));
    for (const auto& evidence_path:{transition->path(),retired->path(),
                                    fs::path(dir/"current.gtm5")}) {
      const int evidence_fd=::open(evidence_path.c_str(),O_RDWR);
      assert(evidence_fd>=0);
      std::uint8_t saved_byte{};
      assert(::pread(evidence_fd,&saved_byte,1,20)==1);
      const auto changed_byte=static_cast<std::uint8_t>(saved_byte^1);
      assert(::pwrite(evidence_fd,&changed_byte,1,20)==1 &&
             ::fsync(evidence_fd)==0);
      assert(!execution_flow::RetiredLineageProofV1::recover(
          transition->path(),retired->path(),dir/"current.gtm5",
          *archive,registry,*latest));
      assert(::pwrite(evidence_fd,&saved_byte,1,20)==1 &&
             ::fsync(evidence_fd)==0 && ::close(evidence_fd)==0);
    }
    const auto hidden_old=dir/"old-hidden.gtw";
    fs::rename(old_path,hidden_old);
    assert(!execution_flow::RetiredLineageProofV1::recover(
        transition->path(),retired->path(),dir/"current.gtm5",
        *archive,registry,*latest));
    fs::copy_file(hidden_old,old_path);
    assert(!execution_flow::RetiredLineageProofV1::recover(
        transition->path(),retired->path(),dir/"current.gtm5",
        *archive,registry,*latest));
    fs::remove(old_path);
    fs::rename(hidden_old,old_path);
    assert(execution_flow::RetiredLineageProofV1::recover(
        transition->path(),retired->path(),dir/"current.gtm5",
        *archive,registry,*latest));
    const contracts::ExecutionIntentV1 active_intent{
        101,1,10,300,7,99,contracts::Side::Buy,100,1,0};
    const auto active_admission=risk.admit(2,active_intent).admission;
    assert(active_admission && risk.bind_route(
        active_admission->token,902,1,802));
    assert(oms.add({1,902,1,10,7,99,1,contracts::Side::Buy})==
           oms::Status::Ok);
    assert(oms.reserve_external(94,1,902,1,802,1)==oms::Status::Ok);
    assert(!anchor->read_combined(*transition,history,current,{1,10,99}));
    const execution::TradeReportV1 active_fill{
        {704,1,7,90,1,801,704,1},501,902,1,10,4002,7,99,
        contracts::Side::Buy,1,100};
    assert(next.append(active_fill).ack==execution::AckLevel::BusinessApplied);
    assert(risk.register_fill(active_admission->token,95,active_fill,oms,next));
    assert(oms.apply_external_fill_v2(95,1,7,4002,802,501,1)==
           oms::Status::Ok);
    assert(risk.consume_fill(active_admission->token,active_fill,next)==
           risk::ConsumeStatusV1::Applied);
    assert(execution_flow::RetiredLineageProofV1::recover(
        transition->path(),retired->path(),dir/"current.gtm5",
        *archive,registry,*latest));
    assert(risk.oms_consistent(oms));
    assert(!anchor->read_combined(*transition,history,current,{1,10,99}));
    assert(risk_checkpoint.capture(*latest,registry,risk,oms,sources,{}));
    assert(position_checkpoint.capture(1,*latest,registry,oms,{},sources));
    const auto with_active_fill=anchor->read_combined(
        *transition,history,current,{1,10,99});
    assert(with_active_fill &&
           with_active_fill->combined.position.delta_lots(1,10,99)==5 &&
           with_active_fill->combined.risk_reserved_lots==0 &&
           roles_are_complete(*with_active_fill));
    const auto liabilities=risk.liabilities_snapshot();
    assert(liabilities && liabilities->scopes.size()==1 &&
           liabilities->scopes[0].scope==
               (risk::QuantityRiskScopeV1{1,10,99}) &&
           liabilities->scopes[0].maximum_lots==5 &&
           liabilities->scopes[0].reserved_lots==0 &&
           liabilities->tokens.size()==2);
    const auto replayed_liabilities=risk.replay_liabilities_snapshot(
        oms,sources,{});
    assert(replayed_liabilities &&
           replayed_liabilities->scopes.size()==liabilities->scopes.size() &&
           replayed_liabilities->tokens.size()==liabilities->tokens.size() &&
           replayed_liabilities->scopes[0].reserved_lots==0);
    const auto risk_before_external_append=risk.journal_position();
    assert(risk_before_external_append);
    const int risk_append_fd=::open(risk_path.c_str(),O_WRONLY|O_APPEND);
    assert(risk_append_fd>=0);
    const std::uint8_t rogue_byte=0x7fU;
    assert(::write(risk_append_fd,&rogue_byte,1)==1 &&
           ::fsync(risk_append_fd)==0 && ::close(risk_append_fd)==0);
    assert(!risk.liabilities_snapshot());
    fs::resize_file(risk_path,(*risk_before_external_append)[2]);
    assert(risk.liabilities_snapshot());
    const int risk_tamper_fd=::open(risk_path.c_str(),O_RDWR);
    assert(risk_tamper_fd>=0);
    std::uint8_t risk_byte{};
    assert(::pread(risk_tamper_fd,&risk_byte,1,20)==1);
    const std::uint8_t changed_risk_byte=risk_byte^1U;
    assert(::pwrite(risk_tamper_fd,&changed_risk_byte,1,20)==1 &&
           ::fsync(risk_tamper_fd)==0);
    assert(!risk.liabilities_snapshot());
    assert(::pwrite(risk_tamper_fd,&risk_byte,1,20)==1 &&
           ::fsync(risk_tamper_fd)==0 && ::close(risk_tamper_fd)==0);
    assert(risk.liabilities_snapshot());
    assert(!source_retirement::MaterializedBaselineV1::publish(
        dir/"stale-baseline.ghb",*retired,*anchor,*transition,history,
        current,*archive));
    const auto covered=execution_flow::HistoricalFactArchiveV1::publish(
        dir/"baseline-history.gha",registry,*latest,
        {{&old,nullptr},{&next,nullptr},{&third,nullptr}});
    assert(covered);
    const auto old_cut_before_baseline=old.validated_wal_cut();
    const auto old_identity_before_baseline=old.file_identity();
    assert(old_cut_before_baseline && old_identity_before_baseline);
    assert(!source_retirement::MaterializedBaselineV1::publish(
        dir/"failed-baseline.ghb",*retired,*anchor,*transition,history,
        current,*covered,[](int) { return -1; }));
    const auto baseline=source_retirement::MaterializedBaselineV1::publish(
        dir/"baseline.ghb",*retired,*anchor,*transition,history,current,
        *covered);
    assert(baseline && baseline->reference().archive_cut==
                           covered->bound_cut() &&
           baseline->reference().archive_version==3 &&
           baseline->reference().baseline_version==1);
    saved_baseline=baseline->reference();
    forbidden_retired_opens.store(0);
    forbidden_retired_wal.store(old_path.c_str());
    const auto static_frame=execution_flow::MaterializedBaselineFormatV1::
        inspect_frame(baseline->reference().baseline_path,
                      baseline->reference().baseline_cut);
    assert(static_frame &&
           static_frame->lineage[0].path==transition->path() &&
           static_frame->lineage[1].path==retired->path() &&
           static_frame->lineage[2].path==anchor->path() &&
           static_frame->lineage[3].path==covered->path() &&
           static_frame->payload.lots.size()==1 &&
           static_frame->payload.lots[0].lots==5 &&
           forbidden_retired_opens.load()==0);
    const std::array<execution_flow::BoundLineageFileV1,3> frames{{
        {static_frame->lineage[0].path,static_frame->lineage[0].cut},
        {static_frame->lineage[1].path,static_frame->lineage[1].cut},
        {static_frame->lineage[2].path,static_frame->lineage[2].cut}}};
    const auto static_role=execution_flow::RetiredLineageProofV1::
        inspect_immutable(frames,static_frame->covered);
    assert(static_role &&
           static_role->retired_stream.epoch==old_stream.epoch &&
           static_role->terminal_sequence==1 &&
           static_role->source_index==0 &&
           static_role->path==old_path &&
           forbidden_retired_opens.load()==0);
    forbidden_retired_wal.store(nullptr);
    // Exercise the metadata-only Risk guard with a self-consistent seal
    // deliberately prepared from a wrongly configured publication verifier.
    witnessed_reservation=802;
    const auto wrong_archive=execution_flow::HistoricalFactArchiveV1::publish(
        dir/"wrong-reservation.gha",registry,*latest,
        {{&old,nullptr},{&next,nullptr},{&third,nullptr}});
    assert(wrong_archive);
    assert(!source_retirement::MaterializedBaselineV1::publish(
        dir/"wrong-origin.ghb",*retired,*anchor,*transition,history,current,
        *wrong_archive));
    witnessed_reservation=801;
    const auto wrong_proof=execution_flow::RetiredLineageProofV1::recover(
        transition->path(),retired->path(),anchor->path(),*wrong_archive,
        registry,*latest,anchor_cut);
    assert(wrong_proof);
    const auto wrong_format=execution_flow::MaterializedBaselineFormatV1::
        publish(dir/"wrong-reservation.ghb",*wrong_proof,static_frame->payload,
                *wrong_archive,registry,*latest);
    assert(wrong_format);
    assert(!source_retirement::MaterializedBaselineV1::recover(
        dir/"wrong-reservation.ghb",wrong_format->bound_cut(),*wrong_proof,
        *wrong_archive,current));
    bad_reservation_baseline=wrong_format->reference();
    const auto old_identity_after_baseline=old.file_identity();
    assert(old.validated_wal_cut()==old_cut_before_baseline &&
           old_identity_after_baseline &&
           old_identity_after_baseline->device==
               old_identity_before_baseline->device &&
           old_identity_after_baseline->inode==
               old_identity_before_baseline->inode);
    const auto baseline_proof=execution_flow::RetiredLineageProofV1::recover(
        transition->path(),retired->path(),anchor->path(),*covered,registry,
        *latest,anchor_cut);
    assert(baseline_proof);
    {
      unsigned verifications{};
      observe_verification=[&] { ++verifications; };
      const auto read_origin=[&] {
        return source_retirement::MaterializedBaselineV1::recover(
            dir/"baseline.ghb",baseline->reference().baseline_cut,
            *baseline_proof,*covered,current);
      };
      assert(read_origin());
      const auto last_verification=verifications;
      assert(last_verification>0);
      verifications=0;
      bool replaced=false;
      observe_verification=[&] {
        if (++verifications!=last_verification) return;
        fs::rename(dir/"baseline.ghb",dir/"detached.ghb");
        fs::copy_file(dir/"detached.ghb",dir/"baseline.ghb");
        replaced=true;
      };
      assert(!read_origin() && replaced);
      observe_verification={};
      fs::rename(dir/"detached.ghb",dir/"baseline.ghb");
      assert(read_origin());
    }
    int sync_calls{};
    assert(!source_retirement::MaterializedBaselineV1::publish(
        dir/"uncertain-seal.ghb",*retired,*anchor,*transition,history,
        current,*covered,[&](int) { return ++sync_calls==2 ? -1 : 0; }));
    assert(sync_calls==2);
    assert(!execution_flow::MaterializedBaselineFormatV1::recover(
        dir/"uncertain-seal.ghb",{},*baseline_proof,*covered,registry,
        *latest));
    const auto decoded=execution_flow::MaterializedBaselineFormatV1::recover(
        baseline->reference().baseline_path,
        baseline->reference().baseline_cut,*baseline_proof,*covered,registry,
        *latest);
    assert(decoded && decoded->payload().lots.size()==1 &&
           decoded->payload().lots[0].lots==5 &&
           decoded->payload().risk_scopes.size()==1 &&
           decoded->payload().risk_scopes[0].reserved_lots==0 &&
           decoded->payload().risk_tokens.size()==2 &&
           decoded->payload().execution_identities.size()==2 &&
           decoded->payload().execution_identities[0]==
               (execution_flow::MaterializedFactIdentityV1{1,7,4001,500}) &&
           decoded->payload().execution_identities[1]==
               (execution_flow::MaterializedFactIdentityV1{1,7,4002,501}) &&
           decoded->payload().correction_identities.empty());
    {
      int checkpoint_sync_calls{};
      positions::DurablePositionCheckpointV2 failed_position(
          dir/"failed.gpc3",80,
          positions::PositionCheckpointOpenModeV2::CreateIfMissing,
          [&](int) { ++checkpoint_sync_calls; return -1; });
      assert(failed_position.healthy() &&
             !failed_position.capture_baseline(*latest,registry,oms,*covered,
                 decoded->reference(),*baseline_proof,{&next,&third}) &&
             checkpoint_sync_calls==1);
    }
    {
      positions::DurablePositionCheckpointV2 uncertain_position(
          dir/"failed.gpc3",80,
          positions::PositionCheckpointOpenModeV2::RecoverExisting);
      assert(!uncertain_position.verify_baseline(*latest,registry,oms,
          *covered,decoded->reference(),*baseline_proof,{&next,&third}));
    }
    {
      positions::DurablePositionCheckpointV2 initial_position(
          dir/"current.gpc3",80);
      assert(initial_position.healthy() &&
             initial_position.capture_baseline(*latest,registry,oms,*covered,
                 decoded->reference(),*baseline_proof,{&next,&third}) &&
             initial_position.verify_baseline(*latest,registry,oms,*covered,
                 decoded->reference(),*baseline_proof,{&next,&third}));
    }
    auto forged_payload=decoded->payload();
    forged_payload.lots[0].lots=123;
    const auto forged_format=execution_flow::MaterializedBaselineFormatV1::
        publish(dir/"forged-economics.ghb",*baseline_proof,forged_payload,
                *covered,registry,*latest);
    assert(forged_format);
    assert(!positions::PositionDeltaProjectionV2::rebuild_from_baseline(
        *latest,registry,oms,*covered,forged_format->reference(),
        *baseline_proof,{&next,&third}));
    assert(!source_retirement::MaterializedBaselineV1::recover(
        forged_format->reference().baseline_path,forged_format->bound_cut(),
        *baseline_proof,*covered,current));
    const auto restored_baseline=source_retirement::MaterializedBaselineV1::
        recover(baseline->reference().baseline_path,
                baseline->reference().baseline_cut,*baseline_proof,*covered,
                current);
    assert(restored_baseline &&
           restored_baseline->reference().archive_cut==covered->bound_cut());
    const auto copied_baseline=dir/"copied-baseline.ghb";
    fs::copy_file(baseline->reference().baseline_path,copied_baseline);
    assert(!execution_flow::MaterializedBaselineFormatV1::recover(
        copied_baseline,baseline->reference().baseline_cut,*baseline_proof,
        *covered,registry,*latest));
    fs::resize_file(copied_baseline,fs::file_size(copied_baseline)-1);
    assert(!execution_flow::MaterializedBaselineFormatV1::recover(
        copied_baseline,{},*baseline_proof,*covered,registry,*latest));
    fs::remove(copied_baseline);
    fs::copy_file(baseline->reference().baseline_path,copied_baseline);
    {
      const int baseline_fd=::open(copied_baseline.c_str(),O_RDWR);
      assert(baseline_fd>=0);
      std::uint8_t value{};
      assert(::pread(baseline_fd,&value,1,35)==1);
      value^=1;
      assert(::pwrite(baseline_fd,&value,1,35)==1 &&
             ::fsync(baseline_fd)==0 && ::close(baseline_fd)==0);
    }
    assert(!execution_flow::MaterializedBaselineFormatV1::recover(
        copied_baseline,{},*baseline_proof,*covered,registry,*latest));
    const int archive_fd=::open(covered->path().c_str(),O_RDWR);
    assert(archive_fd>=0);
    std::uint8_t archive_byte{};
    assert(::pread(archive_fd,&archive_byte,1,35)==1);
    const std::uint8_t damaged_archive_byte=archive_byte^1U;
    assert(::pwrite(archive_fd,&damaged_archive_byte,1,35)==1 &&
           ::fsync(archive_fd)==0);
    assert(!source_retirement::MaterializedBaselineV1::recover(
        baseline->reference().baseline_path,
        baseline->reference().baseline_cut,*baseline_proof,*covered,
        current));
    assert(::pwrite(archive_fd,&archive_byte,1,35)==1 &&
           ::fsync(archive_fd)==0 && ::close(archive_fd)==0);
    assert(source_retirement::MaterializedBaselineV1::recover(
        baseline->reference().baseline_path,
        baseline->reference().baseline_cut,*baseline_proof,*covered,
        current));
    const auto alien=execution_flow::DurableSourceManifestV1::publish(
        dir/"alien.gtm",1,registry,
        {old_stream,next_stream,third_stream});
    assert(alien && !alien->contains_ancestor(*base));
    const source_retirement::RetirementReadinessInputsV1 alien_current{
        *alien,registry,old,*terminal,producer,oms,risk,risk_checkpoint,
        position_checkpoint,sources,{},{}};
    assert(!source_retirement::CurrentRetirementViewV1::read_combined(
        *retired,*transition,history,alien_current,{1,10,99}));
    const int oms_fd=::open(oms_path.c_str(),O_RDWR);
    assert(oms_fd>=0);
    std::uint8_t original_byte{};
    assert(::pread(oms_fd,&original_byte,1,0)==1);
    const std::uint8_t changed=original_byte^0x7fU;
    assert(::pwrite(oms_fd,&changed,1,0)==1 && ::fsync(oms_fd)==0);
    assert(!retired->validates_historical_prefix(*transition,history));
    assert(!source_retirement::CurrentRetirementViewV1::read_combined(
        *retired,*transition,history,current,{1,10,99}));
    assert(::pwrite(oms_fd,&original_byte,1,0)==1 &&
           ::fsync(oms_fd)==0 && ::close(oms_fd)==0);
    assert(source_retirement::CurrentRetirementViewV1::read_combined(
        *retired,*transition,history,current,{1,10,99}));
    fs::rename(dir/"old.gtm4",dir/"old.gtm4.saved");
    assert(fs::copy_file(dir/"old.gtm4.saved",dir/"old.gtm4"));
    assert(!source_retirement::DurableSuccessorManifestV1::
        recover_historical_prefix(dir/"old.gtm4",*transition,history,
                                  retired_cut));
    assert(!source_retirement::CurrentRetirementViewV1::read_combined(
        *retired,*transition,history,current,{1,10,99}));
    fs::remove(dir/"old.gtm4");
    fs::rename(dir/"old.gtm4.saved",dir/"old.gtm4");
    assert(source_retirement::CurrentRetirementViewV1::read_combined(
        *retired,*transition,history,current,{1,10,99}));
    assert(third.append_non_economic({702,1,7,80,2,802,702,1}).ack==
           execution::AckLevel::BusinessApplied);
    assert(!source_retirement::CurrentRetirementViewV1::read_combined(
        *retired,*transition,history,current,{1,10,99}));
    assert(risk_checkpoint.capture(*latest,registry,risk,oms,sources,{}));
    assert(position_checkpoint.capture(1,*latest,registry,oms,{},sources));
    assert(execution_flow::MaterializedBaselineFormatV1::recover(
        baseline->reference().baseline_path,
        baseline->reference().baseline_cut,*baseline_proof,*covered,registry,
        *latest));
    assert(!source_retirement::MaterializedBaselineV1::recover(
        baseline->reference().baseline_path,
        baseline->reference().baseline_cut,*baseline_proof,*covered,
        current));
    assert(source_retirement::CurrentRetirementViewV1::read_combined(
        *retired,*transition,history,current,{1,10,99}));
    auto invalid=current;
    invalid.sources.pop_back();
    assert(!source_retirement::CurrentRetirementViewV1::read_combined(
        *retired,*transition,history,invalid,{1,10,99}));
    fs::rename(third_path,dir/"third.saved");
    assert(!source_retirement::CurrentRetirementViewV1::read_combined(
        *retired,*transition,history,current,{1,10,99}));
    fs::rename(dir/"third.saved",third_path);
    const auto advanced_archive=execution_flow::HistoricalFactArchiveV1::
        publish(dir/"advanced-history.gha",registry,*latest,
                {{&old,nullptr},{&next,nullptr},{&third,nullptr}});
    assert(advanced_archive);
    const auto advanced_baseline=source_retirement::MaterializedBaselineV1::
        publish(dir/"advanced.ghb",*retired,*anchor,*transition,history,
                current,*advanced_archive);
    assert(advanced_baseline);
    saved_baseline=advanced_baseline->reference();
  }
  {
    assert(saved_baseline);
    const int old_blocker=::open(old_path.c_str(),O_RDONLY|O_CLOEXEC);
    assert(old_blocker>=0 && ::flock(old_blocker,LOCK_EX|LOCK_NB)==0);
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
    const auto archive=execution_flow::HistoricalFactArchiveV1::recover(
        saved_baseline->archive_path,saved_baseline->archive_cut);
    assert(latest && archive);
    const auto proof=execution_flow::RetiredLineageProofV1::recover(
        dir/"old.gtrt",dir/"old.gtm4",dir/"current.gtm5",*archive,
        registry,*latest,anchor_cut);
    assert(proof);
    const auto format=execution_flow::MaterializedBaselineFormatV1::recover(
        saved_baseline->baseline_path,saved_baseline->baseline_cut,*proof,
        *archive,registry,*latest);
    assert(format && !format->payload().risk_scopes.empty());
    execution::ExecutionIngressJournal next(next_path,next_stream,{},
        execution::IngressOpenMode::RecoverExisting);
    execution::ExecutionIngressJournal third(third_path,third_stream,{},
        execution::IngressOpenMode::RecoverExisting);
    oms::DurableReservationLedger oms(oms_path);
    assert(next.healthy() && third.healthy() && oms.healthy());
    auto forged_payload=format->payload();
    ++forged_payload.risk_scopes[0].reserved_lots;
    const auto forged=execution_flow::MaterializedBaselineFormatV1::publish(
        dir/"forged-risk.ghb",*proof,forged_payload,*archive,registry,*latest);
    assert(forged);
    assert(!risk::DurableQuantityRiskLedgerV1::recover_from_baseline(
        risk_path,*latest,registry,oms,*archive,forged->reference(),*proof,
        {&next,&third}));
    assert(bad_reservation_baseline);
    const auto wrong_archive=execution_flow::HistoricalFactArchiveV1::recover(
        bad_reservation_baseline->archive_path,
        bad_reservation_baseline->archive_cut);
    assert(wrong_archive &&
           wrong_archive->facts().front().reconciled_reservation_id==802);
    const auto wrong_proof=execution_flow::RetiredLineageProofV1::recover(
        dir/"old.gtrt",dir/"old.gtm4",dir/"current.gtm5",*wrong_archive,
        registry,*latest,anchor_cut,{},
        execution_flow::RetiredWalAccessV1::MetadataOnly);
    assert(wrong_proof);
    assert(!risk::DurableQuantityRiskLedgerV1::recover_from_baseline(
        risk_path,*latest,registry,oms,*wrong_archive,*bad_reservation_baseline,
        *wrong_proof,{&next,&third}));
    trace_durable_risk_owner_window("baseline_v1_factory",true);
    {
      runtime::HotPathIoScopeV1 owner_scope;
      auto blocked=risk::DurableQuantityRiskLedgerV1::recover_from_baseline(
          risk_path,*latest,registry,oms,*archive,*saved_baseline,*proof,
          {&next,&third});
      assert(!blocked);
    }
    trace_durable_risk_owner_window("baseline_v1_factory",false);
    auto restored=risk::DurableQuantityRiskLedgerV1::recover_from_baseline(
        risk_path,*latest,registry,oms,*archive,*saved_baseline,*proof,
        {&next,&third});
    assert(restored && restored->healthy() &&
           restored->reserved_lots({1,10,99})==0);
    if (trace_owner_window_only) {
      restored.reset();
      forbidden_retired_wal.store(nullptr);
      assert(::flock(old_blocker,LOCK_UN)==0 && ::close(old_blocker)==0);
      fs::remove_all(dir);
      return 0;
    }
    {
      risk::DurableRiskConsumerCheckpointV1 initial_risk(
          dir/"current.grcp2",79);
      assert(initial_risk.healthy() &&
             initial_risk.capture_baseline(*latest,registry,*restored,oms,
                 *saved_baseline,{&next,&third},{}) &&
             initial_risk.verify_baseline(*latest,registry,*restored,oms,
                 *saved_baseline,{&next,&third},{}));
    }
    {
      positions::DurablePositionCheckpointV2 initial_position(
          dir/"current.gpc3",80,
          positions::PositionCheckpointOpenModeV2::RecoverExisting);
      assert(initial_position.healthy() &&
             !initial_position.verify_baseline(*latest,registry,oms,
                 *archive,*saved_baseline,*proof,{&next,&third}) &&
             initial_position.capture_baseline(*latest,registry,oms,
                 *archive,*saved_baseline,*proof,{&next,&third}) &&
             initial_position.verify_baseline(*latest,registry,oms,
                 *archive,*saved_baseline,*proof,{&next,&third}));
    }
    const auto projected=positions::PositionDeltaProjectionV2::
        rebuild_from_baseline(*latest,registry,oms,*archive,*saved_baseline,
                              *proof,{&next,&third});
    assert(projected && projected->delta_lots(1,10,99)==5 &&
           projected->execution_identities() &&
           projected->execution_identities()->size()==2);
    fs::rename(saved_baseline->baseline_path,dir/"baseline.saved");
    assert(fs::copy_file(dir/"baseline.saved",
                         saved_baseline->baseline_path));
    assert(!restored->reserved_lots({1,10,99}));
    assert(!restored->liabilities_snapshot());
    assert(!projected->delta_lots(1,10,99));
    assert(!projected->lots_snapshot() &&
           !projected->execution_identities() &&
           !projected->correction_identities() &&
           !projected->correction_revisions() &&
           !projected->snapshot_token());
    fs::remove(saved_baseline->baseline_path);
    fs::rename(dir/"baseline.saved",saved_baseline->baseline_path);
    assert(restored->reserved_lots({1,10,99})==0);
    assert(projected->delta_lots(1,10,99)==5);
    assert(::flock(old_blocker,LOCK_UN)==0 && ::close(old_blocker)==0);
  }
  retired.reset();
  retired_cut={};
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
    const auto archive=execution_flow::HistoricalFactArchiveV1::recover(
        saved_baseline->archive_path,saved_baseline->archive_cut);
    assert(latest && archive);
    const auto proof=execution_flow::RetiredLineageProofV1::recover(
        dir/"old.gtrt",dir/"old.gtm4",dir/"current.gtm5",*archive,
        registry,*latest,anchor_cut,{},
        execution_flow::RetiredWalAccessV1::MetadataOnly);
    assert(proof);
    execution::ExecutionIngressJournal next(next_path,next_stream,{},
        execution::IngressOpenMode::RecoverExisting);
    execution::ExecutionIngressJournal third(third_path,third_stream,{},
        execution::IngressOpenMode::RecoverExisting);
    oms::DurableReservationLedger oms(oms_path);
    assert(next.healthy() && third.healthy() && oms.healthy());
    if (test_late_replacement) {
      const execution::IngressStreamV1 fourth_stream{1,70,7,1};
      const auto fourth_path=dir/"fourth-v9.gtw";
      const execution::TradeReportV1 active_fill{
          {900,1,7,70,1,800,700,1},600,1001,1,10,5001,7,99,
          contracts::Side::Buy,1,100};
      {
        execution::ExecutionIngressJournal raw(fourth_path,fourth_stream,{},
            execution::IngressOpenMode::CreateIfMissing,{},
            [](const execution::TradeReportV1&) { return false; });
        assert(registry.register_source(raw));
        assert(raw.commit_raw_trade(active_fill).status==
               execution::IngressAppendStatus::RawDurable);
      }
      const auto extended=execution_flow::DurableSourceManifestV1::publish_next(
          dir/"extended.gtm",4,registry,
          {old_stream,next_stream,third_stream,fourth_stream},*latest);
      assert(extended);
      unsigned calls{};
      unsigned replace_at{};
      std::function<void()> replace_artifact;
      const auto verify_fourth=[&](const execution::TradeReportV1& report,
          const execution::IngressReconciliationWitnessV1& witness) {
        using Verification=execution::IngressReconciliationVerificationV1;
        if (++calls==replace_at && replace_artifact) replace_artifact();
        if (report.execution_id!=active_fill.execution_id ||
            witness.authority_bytes!=std::vector<std::uint8_t>{2})
          return Verification(false);
        return Verification::for_external_reservation(901);
      };
      {
        execution::ExecutionIngressJournal pending(fourth_path,fourth_stream,
            {},execution::IngressOpenMode::RecoverExisting,{},{},verify_fourth);
        const auto cut=pending.validated_unclassified_raw_cut();
        assert(cut && pending.reconcile_unclassified_raw({1,*cut,{2}}).status==
               execution::IngressAppendStatus::ReconciliationCommitted);
      }
      execution::ExecutionIngressJournal fourth(fourth_path,fourth_stream,{},
          execution::IngressOpenMode::RecoverExisting,{},{},verify_fourth);
      const auto extended_proof=execution_flow::RetiredLineageProofV1::recover(
          dir/"old.gtrt",dir/"old.gtm4",dir/"current.gtm5",*archive,
          registry,*extended,anchor_cut,{},
          execution_flow::RetiredWalAccessV1::MetadataOnly);
      assert(fourth.healthy() && extended_proof);
      forbidden_retired_opens.store(0);
      forbidden_retired_wal.store(old_path.c_str());
      const auto projection=positions::PositionDeltaProjectionV2::
          rebuild_from_baseline(*extended,registry,oms,*archive,
              *saved_baseline,*extended_proof,{&next,&third,&fourth});
      assert(projection && projection->delta_lots(1,10,99)==6);
      for (const auto& path:{saved_baseline->baseline_path,
                             saved_baseline->archive_path}) {
        calls=0;
        assert(projection->snapshot_token() && calls>0);
        replace_at=calls;
        calls=0;
        bool replaced=false;
        const auto detached=dir/"detached-evidence";
        replace_artifact=[&] {
          fs::rename(path,detached);
          assert(fs::copy_file(detached,path));
          replaced=true;
        };
        assert(!projection->snapshot_token() && replaced);
        replace_artifact={};
        fs::rename(detached,path);
        assert(projection->snapshot_token());
      }
      assert(forbidden_retired_opens.load()==0);
      forbidden_retired_wal.store(nullptr);
      fs::remove_all(dir);
      return 0;
    }
    auto risk=risk::DurableQuantityRiskLedgerV1::recover_from_baseline(
        risk_path,*latest,registry,oms,*archive,*saved_baseline,*proof,
        {&next,&third});
    risk::DurableRiskConsumerCheckpointV1 grcp2(
        dir/"current.grcp2",79,
        risk::RiskConsumerCheckpointOpenModeV1::RecoverExisting);
    positions::DurablePositionCheckpointV2 gpc3(
        dir/"current.gpc3",80,
        positions::PositionCheckpointOpenModeV2::RecoverExisting);
    assert(risk && risk->healthy() && grcp2.healthy() && gpc3.healthy());
    const std::vector<const execution::ExecutionIngressJournal*> active{
        &next,&third};
    forbidden_retired_opens.store(0);
    forbidden_retired_wal.store(old_path.c_str());
    errno=0;
    assert(::open(old_path.c_str(),O_RDONLY|O_CLOEXEC)==-1 &&
           errno==EACCES && forbidden_retired_opens.load()==1);
    forbidden_retired_opens.store(0);
    const auto before=source_retirement::CurrentRetirementViewV1::
        read_combined(*latest,registry,oms,*risk,grcp2,gpc3,
            *archive,*saved_baseline,*proof,active,{}, {1,10,99});
    assert(before && before->combined.position.delta_lots(1,10,99)==5 &&
           before->combined.risk_reserved_lots==0 &&
           roles_are_complete(*before));
    assert(third.commit_raw_correction(reverse).ack==
           execution::AckLevel::DurableCommitted);
    assert(!source_retirement::CurrentRetirementViewV1::
        read_combined(*latest,registry,oms,*risk,grcp2,gpc3,
            *archive,*saved_baseline,*proof,active,{}, {1,10,99}));
    {
      execution::DurableCorrectionJournalV2 initial(correction_path);
      assert(initial.healthy() && initial.commit(reverse)==
             execution::CorrectionStatusV2::DurableCommitted &&
             initial.file_identity());
      correction_identity=*initial.file_identity();
    }
    assert(!source_retirement::CurrentRetirementViewV1::
        read_combined(*latest,registry,oms,*risk,grcp2,gpc3,
            *archive,*saved_baseline,*proof,active,{}, {1,10,99}));
    forbidden_retired_wal.store(nullptr);
    assert(forbidden_retired_opens.load()==0);
  }
  {
    execution_flow::DurableIngressSourceRegistry registry(registry_path,
        execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto first=execution_flow::DurableSourceManifestV1::recover(
        dir/"first.gtm");
    assert(first);
    const auto base=execution_flow::DurableSourceManifestV1::recover_next_prefix(
        base_path,*first,registry);
    assert(base);
    const auto latest=execution_flow::DurableSourceManifestV1::recover_next(
        latest_path,*base,registry);
    assert(latest);
    risk::DurableQuantityRiskLedgerV1 risk(risk_path,*latest,registry,
        risk::RiskJournalOpenModeV1::RecoverExisting,{},verify_old);
    execution::ExecutionIngressJournal old(old_path,old_stream,{},
        execution::IngressOpenMode::RecoverExisting,{},{},verify_old);
    execution::ExecutionIngressJournal next(next_path,next_stream,{},
        execution::IngressOpenMode::RecoverExisting);
    execution::ExecutionIngressJournal third(third_path,third_stream,{},
        execution::IngressOpenMode::RecoverExisting);
    oms::DurableReservationLedger oms(oms_path);
    gateway_sim::SimulatedProducerEpochV1 producer(dir/"old.gtp",old,registry,
        gateway_sim::SimulatedProducerOpenModeV1::RecoverExisting);
    const auto terminal=gateway_sim::SimulatedTerminalCandidateV1::recover(
        dir/"old.gtt");
    const auto transition=source_retirement::DurableRetirementTransitionV1::
        recover_bound(dir/"old.gtrt",transition_cut);
    risk::DurableRiskConsumerCheckpointV1 risk_checkpoint(
        dir/"current.grcp",79,
        risk::RiskConsumerCheckpointOpenModeV1::RecoverExisting);
    positions::DurablePositionCheckpointV2 position_checkpoint(
        dir/"current.gpc2",80,
        positions::PositionCheckpointOpenModeV2::RecoverExisting,{},
        verify_old);
    assert(risk.healthy() && old.healthy() && next.healthy() &&
           third.healthy() && oms.healthy() && terminal && transition &&
           risk_checkpoint.healthy() && position_checkpoint.healthy());
    const std::vector<const execution::ExecutionIngressJournal*> sources{
        &old,&next,&third};
    const source_retirement::RetirementHistoryInputsV1 history{
        *base,registry,old,*terminal,producer,sources};
    const source_retirement::RetirementReadinessInputsV1 current{
        *latest,registry,old,*terminal,producer,oms,risk,risk_checkpoint,
        position_checkpoint,sources,{},{}};
    const auto anchor=source_retirement::DurableCurrentLineageAnchorV1::
        recover(dir/"current.gtm5",*transition,history,current);
    assert(anchor && anchor->bound_cut()==anchor_cut);
    const auto combined=anchor->read_combined(*transition,history,current,
                                             {1,10,99});
    assert(!combined);
    fs::rename(dir/"old.gtm4",dir/"old.gtm4.saved");
    assert(fs::copy_file(dir/"old.gtm4.saved",dir/"old.gtm4"));
    assert(!anchor->read_combined(*transition,history,current,{1,10,99}));
    fs::remove(dir/"old.gtm4");
    fs::rename(dir/"old.gtm4.saved",dir/"old.gtm4");
    assert(!anchor->read_combined(*transition,history,current,{1,10,99}));
    execution::DurableCorrectionJournalV2 corrections(
        correction_path,execution::CorrectionJournalOpenModeV2::RecoverExisting,
        correction_identity);
    assert(corrections.healthy());
    const execution_flow::CorrectionBindingV2 logical{
        reverse.target,reverse.target_source_key,reverse.source_key,900,93};
    const auto binding=execution_flow::bind_correction_file(logical,corrections);
    assert(binding);
    execution_flow::DurableCorrectionRecoveryV2 recovery(
        recovery_path,*binding);
    assert(risk.register_pending_correction(1,fill,third,reverse,
        corrections,recovery));
    assert(recovery.reconcile(old,third,corrections,oms)==
           execution_flow::CorrectionFlowStatusV2::Applied);
    assert(risk::ExternalCorrectionReconcilerV1::reconcile(
        risk,oms,old,third,corrections,recovery,1,fill,reverse)==
        risk::CorrectionReconcileStatusV1::Applied);
    assert(third.classify_raw_correction(reverse,corrections)==
           execution::RawCorrectionClassificationStatusV1::Classified);
    const positions::CorrectionSourceLocationV2 location{
        third_stream,correction_path,recovery_path};
    const std::vector<positions::OpenedCorrectionSourceV2> opened_correction{
        {third_stream,&corrections,&recovery}};
    auto corrected=current;
    corrected.risk_corrections={{&corrections,&recovery}};
    corrected.position_corrections={location};
    assert(!anchor->read_combined(*transition,history,corrected,
                                  {1,10,99},opened_correction));
    assert(risk_checkpoint.capture(*latest,registry,risk,oms,sources,
        {{&corrections,&recovery}}));
    assert(position_checkpoint.capture(1,*latest,registry,oms,{location},
        sources,opened_correction));
    const auto adjusted=anchor->read_combined(*transition,history,corrected,
                                              {1,10,99},opened_correction);
    assert(adjusted && adjusted->combined.position.delta_lots(1,10,99)==1 &&
           adjusted->combined.risk_reserved_lots==4 &&
           roles_are_complete(*adjusted) &&
           oms.snapshot(1,901)->executed==0);
    const auto corrected_liabilities=risk.liabilities_snapshot();
    assert(corrected_liabilities &&
           corrected_liabilities->scopes.size()==1 &&
           corrected_liabilities->scopes[0].reserved_lots==4 &&
           corrected_liabilities->tokens.size()==2);
    const auto replayed_corrected=risk.replay_liabilities_snapshot(
        oms,sources,{{&third,&corrections,&recovery,&oms}});
    assert(replayed_corrected && replayed_corrected->scopes.size()==1 &&
           replayed_corrected->scopes[0].reserved_lots==4 &&
           replayed_corrected->tokens.size()==2);
  }
  {
    execution_flow::DurableIngressSourceRegistry registry(registry_path,
        execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto first=execution_flow::DurableSourceManifestV1::recover(
        dir/"first.gtm");
    assert(first);
    const auto base=execution_flow::DurableSourceManifestV1::recover_next_prefix(
        base_path,*first,registry);
    assert(base);
    const auto latest=execution_flow::DurableSourceManifestV1::recover_next(
        latest_path,*base,registry);
    assert(latest);
    oms::DurableReservationLedger oms(oms_path);
    execution::DurableCorrectionJournalV2 corrections(
        correction_path,execution::CorrectionJournalOpenModeV2::RecoverExisting,
        correction_identity);
    execution_flow::DurableCorrectionRecoveryV2 recovery(recovery_path);
    const risk::RiskCorrectionEvidenceV1 correction_evidence{
        nullptr,&corrections,&recovery,&oms};
    risk::DurableQuantityRiskLedgerV1 risk(risk_path,*latest,registry,
        risk::RiskJournalOpenModeV1::RecoverExisting,{correction_evidence},
        verify_old);
    execution::ExecutionIngressJournal old(old_path,old_stream,{},
        execution::IngressOpenMode::RecoverExisting,{},{},verify_old);
    execution::ExecutionIngressJournal next(next_path,next_stream,{},
        execution::IngressOpenMode::RecoverExisting);
    execution::ExecutionIngressJournal third(third_path,third_stream,{},
        execution::IngressOpenMode::RecoverExisting);
    gateway_sim::SimulatedProducerEpochV1 producer(dir/"old.gtp",old,registry,
        gateway_sim::SimulatedProducerOpenModeV1::RecoverExisting);
    const auto terminal=gateway_sim::SimulatedTerminalCandidateV1::recover(
        dir/"old.gtt");
    const auto transition=source_retirement::DurableRetirementTransitionV1::
        recover_bound(dir/"old.gtrt",transition_cut);
    risk::DurableRiskConsumerCheckpointV1 risk_checkpoint(
        dir/"current.grcp",79,
        risk::RiskConsumerCheckpointOpenModeV1::RecoverExisting);
    positions::DurablePositionCheckpointV2 position_checkpoint(
        dir/"current.gpc2",80,
        positions::PositionCheckpointOpenModeV2::RecoverExisting,{},
        verify_old);
    assert(oms.healthy() && corrections.healthy() && recovery.healthy() &&
           risk.healthy() && old.healthy() && next.healthy() &&
           third.healthy() && terminal && transition &&
           risk_checkpoint.healthy() && position_checkpoint.healthy());
    const std::vector<const execution::ExecutionIngressJournal*> sources{
        &old,&next,&third};
    const positions::CorrectionSourceLocationV2 location{
        third_stream,correction_path,recovery_path};
    const std::vector<positions::OpenedCorrectionSourceV2> opened_correction{
        {third_stream,&corrections,&recovery}};
    assert(risk_checkpoint.verify(*latest,registry,risk,oms,sources,
        {{&corrections,&recovery}}));
    assert(position_checkpoint.verify(*latest,registry,oms,{location},
        sources,opened_correction));
    const source_retirement::RetirementHistoryInputsV1 history{
        *base,registry,old,*terminal,producer,sources};
    const source_retirement::RetirementReadinessInputsV1 current{
        *latest,registry,old,*terminal,producer,oms,risk,risk_checkpoint,
        position_checkpoint,sources,{{&corrections,&recovery}},{location}};
    const auto anchor=source_retirement::DurableCurrentLineageAnchorV1::
        recover(dir/"current.gtm5",*transition,history,current,anchor_cut);
    assert(anchor);
    const auto combined=anchor->read_combined(*transition,history,current,
                                              {1,10,99},opened_correction);
    assert(combined && combined->combined.position.delta_lots(1,10,99)==1 &&
           combined->combined.risk_reserved_lots==4 &&
           roles_are_complete(*combined) &&
           oms.snapshot(1,901)->executed==0);
    assert(risk::ExternalCorrectionReconcilerV1::reconcile(
        risk,oms,old,third,corrections,recovery,1,fill,reverse)==
        risk::CorrectionReconcileStatusV1::Replay);
    assert(oms.snapshot(1,901)->executed==0 &&
           risk.reserved_lots({1,10,99})==4);
    const auto retired_history=source_retirement::
        DurableSuccessorManifestV1::recover_historical_prefix(
            dir/"old.gtm4",*transition,history,anchor->retired_cut());
    assert(retired_history);
    const auto corrected_archive=execution_flow::HistoricalFactArchiveV1::
        publish(dir/"corrected-history.gha",registry,*latest,
                {{&old,nullptr},{&next,nullptr},{&third,&corrections}});
    assert(corrected_archive);
    const auto corrected_baseline=source_retirement::MaterializedBaselineV1::
        publish(dir/"corrected.ghb",*retired_history,*anchor,*transition,
                history,current,*corrected_archive);
    assert(corrected_baseline);
    const auto corrected_proof=execution_flow::RetiredLineageProofV1::recover(
        transition->path(),retired_history->path(),anchor->path(),
        *corrected_archive,registry,*latest,anchor_cut);
    assert(corrected_proof);
    const auto corrected_frame=execution_flow::MaterializedBaselineFormatV1::
        recover(corrected_baseline->reference().baseline_path,
                corrected_baseline->reference().baseline_cut,*corrected_proof,
                *corrected_archive,registry,*latest);
    assert(corrected_frame && corrected_frame->payload().lots.size()==1 &&
           corrected_frame->payload().lots[0].lots==1 &&
           corrected_frame->payload().risk_scopes.size()==1 &&
           corrected_frame->payload().risk_scopes[0].reserved_lots==4 &&
           corrected_frame->payload().correction_identities.size()==1 &&
           corrected_frame->payload().correction_revisions.size()==1 &&
           corrected_frame->payload().correction_revisions[0]==
               (execution_flow::MaterializedCorrectionRevisionV1{
                   1,7,4001,500,900,0,1}));
  }
  {
    const int old_blocker=::open(old_path.c_str(),O_RDONLY|O_CLOEXEC);
    assert(old_blocker>=0 && ::flock(old_blocker,LOCK_EX|LOCK_NB)==0);
    execution_flow::DurableIngressSourceRegistry registry(registry_path,
        execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto first=execution_flow::DurableSourceManifestV1::recover(
        dir/"first.gtm");
    assert(first);
    const auto base=execution_flow::DurableSourceManifestV1::recover_next_prefix(
        base_path,*first,registry);
    assert(base);
    const auto latest=execution_flow::DurableSourceManifestV1::recover_next(
        latest_path,*base,registry);
    const auto archive=execution_flow::HistoricalFactArchiveV1::recover(
        dir/"corrected-history.gha");
    assert(latest && archive);
    const auto proof=execution_flow::RetiredLineageProofV1::recover(
        dir/"old.gtrt",dir/"old.gtm4",dir/"current.gtm5",*archive,
        registry,*latest,anchor_cut);
    assert(proof);
    const auto format=execution_flow::MaterializedBaselineFormatV1::recover(
        dir/"corrected.ghb",{},*proof,*archive,registry,*latest);
    assert(format);
    execution::ExecutionIngressJournal next(next_path,next_stream,{},
        execution::IngressOpenMode::RecoverExisting);
    execution::ExecutionIngressJournal third(third_path,third_stream,{},
        execution::IngressOpenMode::RecoverExisting);
    oms::DurableReservationLedger oms(oms_path);
    execution::DurableCorrectionJournalV2 corrections(
        correction_path,execution::CorrectionJournalOpenModeV2::RecoverExisting,
        correction_identity);
    execution_flow::DurableCorrectionRecoveryV2 recovery(recovery_path);
    assert(next.healthy() && third.healthy() && oms.healthy() &&
           corrections.healthy() && recovery.healthy());
    forbidden_retired_opens.store(0);
    forbidden_retired_wal.store(old_path.c_str());
    errno=0;
    assert(::open(old_path.c_str(),O_RDONLY|O_CLOEXEC)==-1 &&
           errno==EACCES && forbidden_retired_opens.load()==1);
    forbidden_retired_opens.store(0);
    auto restored=risk::DurableQuantityRiskLedgerV1::recover_from_baseline(
        risk_path,*latest,registry,oms,*archive,format->reference(),*proof,
        {&next,&third},{{&third,&corrections,&recovery,&oms}},verify_old);
    assert(restored && restored->healthy() &&
           restored->reserved_lots({1,10,99})==4);
    const auto projected=positions::PositionDeltaProjectionV2::
        rebuild_from_baseline(*latest,registry,oms,*archive,
                              format->reference(),*proof,{&next,&third});
    assert(projected && projected->delta_lots(1,10,99)==1 &&
           projected->snapshot_token() &&
           projected->snapshot_token()->sources.size()==2 &&
           projected->correction_identities() &&
           projected->correction_identities()->size()==1 &&
           projected->correction_revisions() &&
           projected->correction_revisions()->size()==1);
    {
      positions::DurablePositionCheckpointV2 successor_position(
          dir/"current.gpc3",80,
          positions::PositionCheckpointOpenModeV2::RecoverExisting);
      assert(successor_position.healthy() &&
             !successor_position.verify_baseline(*latest,registry,oms,
                 *archive,format->reference(),*proof,{&next,&third}) &&
             successor_position.capture_baseline(*latest,registry,oms,
                 *archive,format->reference(),*proof,{&next,&third}) &&
             successor_position.verify_baseline(*latest,registry,oms,
                 *archive,format->reference(),*proof,{&next,&third}));
    }
    positions::DurablePositionCheckpointV2 successor_position(
        dir/"current.gpc3",80,
        positions::PositionCheckpointOpenModeV2::RecoverExisting);
    assert(successor_position.healthy() &&
           successor_position.verify_baseline(*latest,registry,oms,*archive,
               format->reference(),*proof,{&next,&third}));
    fs::rename(dir/"current.gpc3",dir/"current.gpc3.saved");
    assert(fs::copy_file(dir/"current.gpc3.saved",dir/"current.gpc3"));
    assert(!successor_position.verify_baseline(*latest,registry,oms,*archive,
        format->reference(),*proof,{&next,&third}));
    fs::remove(dir/"current.gpc3");
    fs::rename(dir/"current.gpc3.saved",dir/"current.gpc3");
    assert(successor_position.verify_baseline(*latest,registry,oms,*archive,
        format->reference(),*proof,{&next,&third}));
    {
      risk::DurableRiskConsumerCheckpointV1 stale_risk(
          dir/"current.grcp2",79,
          risk::RiskConsumerCheckpointOpenModeV1::RecoverExisting);
      assert(stale_risk.healthy() &&
             !source_retirement::CurrentRetirementViewV1::
                 read_combined(*latest,registry,oms,*restored,
                     stale_risk,successor_position,*archive,
                     format->reference(),*proof,{&next,&third},
                     {{&corrections,&recovery}},{1,10,99}));
    }
    assert(restored->route_matches(1,901,1,801));
    const std::vector<const execution::ExecutionIngressJournal*> active{
        &next,&third};
    const risk::RiskCorrectionCheckpointInputsV1 correction_inputs{
        {&corrections,&recovery}};
    {
      risk::DurableRiskConsumerCheckpointV1 successor(
          dir/"current.grcp2",79,
          risk::RiskConsumerCheckpointOpenModeV1::RecoverExisting);
      assert(successor.healthy() &&
             !successor.verify_baseline(*latest,registry,*restored,oms,
                 format->reference(),active,correction_inputs) &&
             successor.capture_baseline(*latest,registry,*restored,oms,
                 format->reference(),active,correction_inputs) &&
             successor.verify_baseline(*latest,registry,*restored,oms,
                 format->reference(),active,correction_inputs));
    }
    risk::DurableRiskConsumerCheckpointV1 successor(
        dir/"current.grcp2",79,
        risk::RiskConsumerCheckpointOpenModeV1::RecoverExisting);
    assert(successor.healthy() &&
           successor.verify_baseline(*latest,registry,*restored,oms,
               format->reference(),active,correction_inputs));
    const auto baseline_read=source_retirement::CurrentRetirementViewV1::
        read_combined(*latest,registry,oms,*restored,successor,
            successor_position,*archive,format->reference(),*proof,active,
            correction_inputs,{1,10,99});
    assert(baseline_read &&
           baseline_read->combined.position.delta_lots(1,10,99)==1 &&
           baseline_read->combined.risk_reserved_lots==4 &&
           baseline_read->evidence_kind==
               source_retirement::CurrentRetirementEvidenceKindV1::
                   MaterializedBaseline &&
           baseline_read->current_readiness_evidence.size()>5 &&
           baseline_read->current_readiness_evidence[0]=='G' &&
           roles_are_complete(*baseline_read));
    const auto baseline_anchor=source_retirement::
        DurableCurrentLineageAnchorV1::recover_baseline(
            dir/"current.gtm5",*proof,*archive,registry,*latest,anchor_cut);
    assert(baseline_anchor);
    const auto anchored_read=baseline_anchor->read_combined(
        *latest,registry,oms,*restored,successor,successor_position,*archive,
        format->reference(),*proof,active,correction_inputs,{1,10,99});
    assert(anchored_read &&
           anchored_read->combined.position.delta_lots(1,10,99)==1 &&
           roles_are_complete(*anchored_read));
    const int active_writer=::open(third_path.c_str(),O_RDWR|O_CLOEXEC);
    assert(active_writer>=0);
    std::uint8_t active_byte{};
    assert(::pread(active_writer,&active_byte,1,20)==1);
    const auto changed_active=static_cast<std::uint8_t>(active_byte^1U);
    assert(::pwrite(active_writer,&changed_active,1,20)==1 &&
           ::fsync(active_writer)==0);
    assert(!baseline_anchor->read_combined(*latest,registry,oms,
        *restored,successor,successor_position,*archive,format->reference(),
        *proof,active,correction_inputs,{1,10,99}));
    assert(::pwrite(active_writer,&active_byte,1,20)==1 &&
           ::fsync(active_writer)==0 && ::close(active_writer)==0);
    assert(baseline_anchor->read_combined(*latest,registry,oms,
        *restored,successor,successor_position,*archive,format->reference(),
        *proof,active,correction_inputs,{1,10,99}));
    fs::rename(dir/"current.gtm5",dir/"current.gtm5.saved");
    assert(fs::copy_file(dir/"current.gtm5.saved",dir/"current.gtm5"));
    assert(!baseline_anchor->read_combined(*latest,registry,oms,
        *restored,successor,successor_position,*archive,format->reference(),
        *proof,active,correction_inputs,{1,10,99}));
    fs::remove(dir/"current.gtm5");
    fs::rename(dir/"current.gtm5.saved",dir/"current.gtm5");
    assert(baseline_anchor->read_combined(*latest,registry,oms,
        *restored,successor,successor_position,*archive,format->reference(),
        *proof,active,correction_inputs,{1,10,99}));
    fs::rename(dir/"current.grcp2",dir/"current.grcp2.saved");
    assert(fs::copy_file(dir/"current.grcp2.saved",dir/"current.grcp2"));
    assert(!successor.verify_baseline(*latest,registry,*restored,oms,
        format->reference(),active,correction_inputs));
    fs::remove(dir/"current.grcp2");
    fs::rename(dir/"current.grcp2.saved",dir/"current.grcp2");
    assert(successor.verify_baseline(*latest,registry,*restored,oms,
        format->reference(),active,correction_inputs));
    assert(third.append_non_economic({704,1,7,80,4,804,704,1}).ack==
           execution::AckLevel::BusinessApplied);
    assert(!successor.verify_baseline(*latest,registry,*restored,oms,
        format->reference(),active,correction_inputs));
    assert(successor.capture_baseline(*latest,registry,*restored,oms,
        format->reference(),active,correction_inputs));
    assert(successor.verify_baseline(*latest,registry,*restored,oms,
        format->reference(),active,correction_inputs));
    const contracts::ExecutionIntentV1 later_intent{
        102,1,10,300,7,99,contracts::Side::Buy,100,1,0};
    const auto later=restored->admit(3,later_intent).admission;
    assert(later && restored->bind_route(later->token,903,1,803));
    assert(oms.add({1,903,1,10,7,99,1,contracts::Side::Buy})==
           oms::Status::Ok);
    assert(oms.reserve_external(96,1,903,1,803,1)==oms::Status::Ok);
    const execution::TradeReportV1 later_fill{
        {705,1,7,90,2,805,705,1},502,903,1,10,4003,7,99,
        contracts::Side::Buy,1,100};
    assert(next.append(later_fill).ack==execution::AckLevel::BusinessApplied);
    assert(!restored->reserved_lots({1,10,99}));
    assert(!successor_position.verify_baseline(*latest,registry,oms,*archive,
        format->reference(),*proof,active));
    assert(!source_retirement::CurrentRetirementViewV1::
        read_combined(*latest,registry,oms,*restored,successor,
            successor_position,*archive,format->reference(),*proof,active,
            correction_inputs,{1,10,99}));
    assert(!successor.verify_baseline(*latest,registry,*restored,oms,
        format->reference(),active,correction_inputs));
    assert(risk::ExternalFillReconcilerV1::apply(*restored,oms,next,
        later->token,803,97,later_fill)==
           risk::FillReconcileStatusV1::Applied);
    assert(restored->reserved_lots({1,10,99})==4);
    assert(!projected->delta_lots(1,10,99));
    assert(!projected->lots_snapshot() &&
           !projected->execution_identities() &&
           !projected->correction_identities() &&
           !projected->correction_revisions() &&
           !projected->snapshot_token());
    const auto advanced=positions::PositionDeltaProjectionV2::
        rebuild_from_baseline(*latest,registry,oms,*archive,
                              format->reference(),*proof,active);
    assert(advanced && advanced->delta_lots(1,10,99)==2 &&
           advanced->execution_identities() &&
           advanced->execution_identities()->size()==3);
    assert(successor_position.capture_baseline(*latest,registry,oms,*archive,
        format->reference(),*proof,active));
    assert(successor_position.verify_baseline(*latest,registry,oms,*archive,
        format->reference(),*proof,active));
    assert(!source_retirement::CurrentRetirementViewV1::
        read_combined(*latest,registry,oms,*restored,successor,
            successor_position,*archive,format->reference(),*proof,active,
            correction_inputs,{1,10,99}));
    assert(successor.capture_baseline(*latest,registry,*restored,oms,
        format->reference(),active,correction_inputs));
    assert(successor.verify_baseline(*latest,registry,*restored,oms,
        format->reference(),active,correction_inputs));
    const auto advanced_read=source_retirement::CurrentRetirementViewV1::
        read_combined(*latest,registry,oms,*restored,successor,
            successor_position,*archive,format->reference(),*proof,active,
            correction_inputs,{1,10,99});
    assert(advanced_read &&
           advanced_read->combined.position.delta_lots(1,10,99)==2 &&
           advanced_read->combined.risk_reserved_lots==4 &&
           roles_are_complete(*advanced_read));
    forbidden_retired_wal.store(nullptr);
    assert(forbidden_retired_opens.load()==0);
    assert(::flock(old_blocker,LOCK_UN)==0);
    {
      execution::ExecutionIngressJournal old(old_path,old_stream,{},
          execution::IngressOpenMode::RecoverExisting,{},{},verify_old);
      assert(old.healthy());
      const auto origin_position=positions::PositionDeltaProjectionV2::
          rebuild_opened(*latest,registry,oms,
              {{third_stream,correction_path,recovery_path}},
              {&old,&next,&third},
              {{third_stream,&corrections,&recovery}});
      assert(origin_position && origin_position->lots_snapshot() &&
             advanced_read->combined.position.lots_snapshot() &&
             origin_position->lots_snapshot()==
                 advanced_read->combined.position.lots_snapshot() &&
             origin_position->execution_identities()==
                 advanced_read->combined.position.execution_identities() &&
             origin_position->correction_identities()==
                 advanced_read->combined.position.correction_identities());
      const auto origin_liabilities=restored->replay_liabilities_snapshot(
          oms,{&old,&next,&third},
          {{&third,&corrections,&recovery,&oms}});
      const auto baseline_liabilities=restored->liabilities_snapshot();
      assert(origin_liabilities && baseline_liabilities &&
             origin_liabilities->scopes.size()==
                 baseline_liabilities->scopes.size() &&
             origin_liabilities->tokens.size()==
                 baseline_liabilities->tokens.size() &&
             origin_liabilities->scopes[0].reserved_lots==
                 baseline_liabilities->scopes[0].reserved_lots &&
             origin_liabilities->scopes[0].reserved_lots==
                 advanced_read->combined.risk_reserved_lots);
    }
    assert(::flock(old_blocker,LOCK_EX|LOCK_NB)==0);
    forbidden_retired_wal.store(old_path.c_str());
    restored.reset();
    restored=risk::DurableQuantityRiskLedgerV1::recover_from_baseline(
        risk_path,*latest,registry,oms,*archive,format->reference(),*proof,
        active,{{&third,&corrections,&recovery,&oms}});
    assert(restored && restored->healthy() &&
           restored->reserved_lots({1,10,99})==4 &&
           successor.verify_baseline(*latest,registry,*restored,oms,
               format->reference(),active,correction_inputs));
    auto duplicate=fill;
    duplicate.envelope.event_id=705;
    duplicate.envelope.producer_id=80;
    duplicate.envelope.producer_sequence=5;
    assert(third.append(duplicate).ack==execution::AckLevel::BusinessApplied);
    assert(!source_retirement::CurrentRetirementViewV1::
        read_combined(*latest,registry,oms,*restored,successor,
            successor_position,*archive,format->reference(),*proof,active,
            correction_inputs,{1,10,99}));
    assert(!successor_position.verify_baseline(*latest,registry,oms,*archive,
        format->reference(),*proof,active));
    assert(!advanced->delta_lots(1,10,99));
    assert(!positions::PositionDeltaProjectionV2::rebuild_from_baseline(
        *latest,registry,oms,*archive,format->reference(),*proof,active));
    assert(!restored->reserved_lots({1,10,99}));
    assert(!restored->liabilities_snapshot());
    assert(!restored->route_matches(1,901,1,801));
    assert(!restored->fill_match(1,1,7,4001,500,4));
    assert(!successor.verify_baseline(*latest,registry,*restored,oms,
        format->reference(),active,correction_inputs));
    auto late=reverse;
    late.source_event_id=706;
    late.source_key.event_id=706;
    late.producer_sequence=6;
    late.correction_id=901;
    late.predecessor_revision=1;
    late.revision=2;
    assert(third.commit_raw_correction(late).ack==
           execution::AckLevel::DurableCommitted);
    assert(!source_retirement::CurrentRetirementViewV1::
        read_combined(*latest,registry,oms,*restored,successor,
            successor_position,*archive,format->reference(),*proof,active,
            correction_inputs,{1,10,99}));
    assert(!restored->reserved_lots({1,10,99}));
    assert(!restored->liabilities_snapshot());
    assert(!restored->route_matches(1,901,1,801));
    assert(!restored->bind_route(1,901,1,801));
    forbidden_retired_wal.store(nullptr);
    assert(forbidden_retired_opens.load()==0);
    assert(::flock(old_blocker,LOCK_UN)==0 && ::close(old_blocker)==0);
  }
  {
    execution_flow::DurableIngressSourceRegistry registry(registry_path,
        execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto first=execution_flow::DurableSourceManifestV1::recover(
        dir/"first.gtm");
    assert(first);
    const auto base=execution_flow::DurableSourceManifestV1::recover_next_prefix(
        base_path,*first,registry);
    assert(base);
    const auto latest=execution_flow::DurableSourceManifestV1::recover_next(
        latest_path,*base,registry);
    const auto archive=execution_flow::HistoricalFactArchiveV1::recover(
        dir/"baseline-history.gha");
    assert(latest && archive);
    const execution::IngressStreamV1 fourth_stream{1,70,7,1};
    execution::ExecutionIngressJournal fourth(dir/"fourth.gtw",fourth_stream);
    assert(fourth.healthy() && registry.register_source(fourth));
    const auto fourth_manifest=execution_flow::DurableSourceManifestV1::
        publish_next(dir/"fourth.gtm",4,registry,
            {old_stream,next_stream,third_stream,fourth_stream},*latest);
    assert(fourth_manifest && fourth_manifest->matches(registry));
    const auto proof=execution_flow::RetiredLineageProofV1::recover(
        dir/"old.gtrt",dir/"old.gtm4",dir/"current.gtm5",
        *archive,registry,*fourth_manifest,anchor_cut);
    assert(proof && proof->retired_stream().epoch==old_stream.epoch &&
           proof->archive_source_index()==0);
    assert(execution_flow::RetiredLineageProofV1::recover(
        dir/"old.gtrt",dir/"old.gtm4",dir/"current.gtm5",*archive,
        registry,*fourth_manifest,anchor_cut,{},
        execution_flow::RetiredWalAccessV1::MetadataOnly));
    const int old_writer=::open(old_path.c_str(),O_RDWR|O_CLOEXEC);
    assert(old_writer>=0);
    std::uint8_t changed{};
    assert(::pread(old_writer,&changed,1,20)==1);
    changed^=1;
    assert(::pwrite(old_writer,&changed,1,20)==1 &&
           ::fsync(old_writer)==0 && ::close(old_writer)==0);
    assert(!execution_flow::RetiredLineageProofV1::recover(
        dir/"old.gtrt",dir/"old.gtm4",dir/"current.gtm5",*archive,
        registry,*fourth_manifest,anchor_cut,{},
        execution_flow::RetiredWalAccessV1::MetadataOnly));
  }
  fs::remove_all(dir);
}
