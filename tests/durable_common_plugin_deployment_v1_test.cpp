#include <gtrader/execution_projection/memory_business_group_v1.hpp>
#include <gtrader/execution_projection/simulated_counter_v1.hpp>
#include <gtrader/strategy_sim/durable_common_plugin_decision_v1.hpp>
#include <gtrader/strategy_sim/common_plugin_route_evidence_v1.hpp>
#include <gtrader/strategy_sim/common_plugin_rollback_fence_v1.hpp>
#include <gtrader/strategy_sim/strategy_quote_event_loop_v1.hpp>
#include <gtrader/strategy_sim/quote_signal_plugin.h>
#include <gtrader/runtime/plugin_sha256_v1.hpp>

#include <array>
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <filesystem>
#include <fcntl.h>
#include <grp.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>
#include <string>
#include <thread>

namespace {
namespace fs=std::filesystem;
using namespace gtrader;
using namespace gtrader::strategy_sim;
using namespace gtrader::runtime;
constexpr QuoteSourceV1 kSource{1,20,3,7};
constexpr StrategyIntentConfigV1 kConfig{
    kSource,10,300,7,99,contracts::Side::Buy,105,4,1000,10,10};
constexpr PluginCapabilityV1 kCapability{
    0x51554f54455f5631ULL,0x5349474e414c5f31ULL};

std::array<std::uint8_t,32> digest(const fs::path& path) {
  std::array<std::uint8_t,32> result{};
  const int fd=::open(path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  const bool okay=fd>=0 && plugin_sha256_fd_v1(fd,result);
  if (fd>=0) ::close(fd);
  if (!okay) throw 1;
  return result;
}

std::vector<fs::path> approval_paths(const fs::path& dir) {
  return {dir/"one.gpa2",dir/"two.gpa2",dir/"three.gpa2"};
}

bool publish(const fs::path& dir,const fs::path& helper,
             const fs::path& module,std::uint64_t stride=1) {
  PluginApprovalRecordV1 record;
  auto& m=record.manifest;
  m.generation=1;
  m.effective_sequence=1;
  m.stage=PluginRolloutStageV1::Shadow;
  m.capability=kCapability;
  m.abi_version=GTRADER_PLUGIN_ABI_V1;
  m.input_schema_version=1;
  m.output_schema_version=1;
  m.input_bytes=sizeof(gtrader_quote_signal_input_v1);
  m.output_bytes=1;
  if (!common_quote_plugin_digests_v1(kConfig,m.scope_digest,
          m.configuration_digest)) return false;
  m.module_digest=digest(module);
  m.helper_digest=digest(helper);
  m.first_sequence=1;
  m.last_sequence=10;
  m.every_nth=stride;
  const auto paths=approval_paths(dir);
  for (std::size_t i=0;i<paths.size();++i) {
    if (i) {
      const auto prior=DurablePluginApprovalV1::recover(
          std::span(paths.data(),i),m.scope_digest,kCapability);
      if (!prior) return false;
      record.prior_approval_digest=prior->approval_digest;
      m.generation=i+1;
      m.effective_sequence=i+1;
      m.stage=i==1 ? PluginRolloutStageV1::CanaryVetoOnly :
          PluginRolloutStageV1::PromotionCandidate;
    }
    if (!DurablePluginApprovalV1::publish(paths[i],record,
            std::span(paths.data(),i)) || ::chmod(paths[i].c_str(),0444)!=0)
      return false;
  }
  return true;
}

// Evaluate the approved module outside the owner. No quote journal,
// promoted-decision journal or storage receipt exists for this flow.
bool memory_delivery(const fs::path& dir,CommonQuoteSignalPluginV1& plugin,
                     const PluginApprovalTipV1& tip,const contracts::MarketReferenceV1& reference) {
  using namespace execution_projection;
  using Step=BusinessStepV1;
  using Group=MemoryBusinessGroupV1;
  BusinessPartitionV1 lane{{1,10,7,99,31,90,7,42,20241128,300,20,3,7},
      kConfig,reference,902,1,802,86,4,91,43,4,tip};
  BusinessGroupConfigV1 config{{1,99,7,11},{lane},{},{},0,0,0};
  NormalizedTopOfBookV1 q{kSource,1,7,99,101,102,{2,1,20241128},100,104,2,3};
  auto owner=Group::start(config,dir/"group");
  if (!owner) return false;
  for (;q.sequence<3;++q.sequence) {
    if (owner->quote(0,q,104+q.sequence,104+q.sequence)!=Step::Observed) return false;
    ++q.exchange_time_ns;
    ++q.receive_time_ns;
  }
  std::optional<CommonQuoteSignalEvidenceV1> witness;
  std::thread worker([&] { witness=plugin.evaluate_approved_with_evidence(q,kConfig,107); });
  worker.join();
  if (!witness || !witness->signal_value()) return false;
  auto changed=q;
  ++changed.ask_lots;
  MemoryRouteFactV1 out{};
  if (owner->quote(0,q,107,107)!=Step::Refused ||
      owner->quote(0,changed,107,107,&*witness)!=Step::Refused ||
      owner->quote(0,q,107,107,&*witness)!=Step::Reserved) return false;
  if (owner->submit(0,108,out)!=Step::Submitted ||
      out.plan.intent_id!=1003 || out.lots!=4) return false;
  SimulatedCounterV1 venue(lane.scope,4,1,8);
  if (!venue.record(lane.scope,out)) return false;
  const auto p=out.plan;
  if (owner->revoke(0,109)!=Step::Revoked || owner->submit(0,109,out)!=Step::Refused ||
      out!=MemoryRouteFactV1{}) return false;
  const MemoryRouteFactV1 fill{0,MemoryRouteKindV1::Fill,p,3,2,702,501,0,2,104};
  if (!venue.record(lane.scope,fill) || venue.facts().size()!=2 ||
      owner->report(0,lane.scope,venue.facts().back(),110)!=Step::Reported) return false;
  const auto b=owner->balance(0);
  const auto seal=owner->finish();
  if (!b || b->position!=2 || b->reserved!=2 || !seal) return false;
  owner.reset();
  owner=Group::reopen(config,dir/"group",*seal,dir/"resumed");
  return owner && owner->balance(0)==b &&
      owner->submit(0,111,out)==Step::Refused && out==MemoryRouteFactV1{} &&
      owner->finish().has_value();
}

bool sparse_delivery(const fs::path& dir,const fs::path& helper,const fs::path& module,
                     const contracts::MarketReferenceV1& reference) {
  using namespace execution_projection;
  using Step=BusinessStepV1;
  auto paths=approval_paths(dir/"sparse");
  auto plugin=CommonQuoteSignalPluginV1::load_approved(module,helper,paths,kConfig);
  std::array<std::uint8_t,32> scope{},configuration{};
  if (!plugin || !common_quote_plugin_digests_v1(kConfig,scope,configuration)) return false;
  auto tip=DurablePluginApprovalV1::recover(paths,scope,kCapability);
  if (!tip) return false;
  BusinessPartitionV1 lane{{1,10,7,99,31,90,7,42,20241128,300,20,3,7},
      kConfig,reference,902,1,802,86,4,91,43,4,tip};
  BusinessGroupConfigV1 config{{1,99,8,11},{lane},{},{},0,0,0};
  auto owner=MemoryBusinessGroupV1::start(config,dir/"data"/"sparse");
  if (!owner) return false;
  for (std::uint64_t i=1;i<=5;++i) {
    NormalizedTopOfBookV1 q{kSource,i,7,99,100+i,101+i,{2,1,20241128},100,i==3 ? 106 : 104,2,3};
    std::optional<CommonQuoteSignalEvidenceV1> proof;
    if (i==3 || i==5) {
      proof=plugin->evaluate_approved_with_evidence(q,kConfig,104+i);
      if (!proof) return false;
    }
    if (owner->quote(0,q,104+i,104+i,proof ? &*proof : nullptr)!=
        (i==5 ? Step::Reserved : Step::Observed)) return false;
  }
  MemoryRouteFactV1 out{};
  return owner->revoke(0,110)==Step::Revoked && owner->submit(0,110,out)==Step::Refused &&
      out==MemoryRouteFactV1{} && owner->finish().has_value();
}

bool exercise(uid_t user,gid_t group,const fs::path& dir,
              const fs::path& helper,const fs::path& module) {
  const auto fail=[](int line) {
    std::fprintf(stderr,"GQP2 deployment child failed at line %d\n",line);
    return false;
  };
  if (::setgroups(0,nullptr)!=0 || ::setgid(group)!=0 ||
      ::setuid(user)!=0 || ::geteuid()!=user || !user) return fail(__LINE__);
  const auto paths=approval_paths(dir);
  std::array<std::uint8_t,32> scope{},configuration{};
  if (!common_quote_plugin_digests_v1(kConfig,scope,configuration))
    return fail(__LINE__);
  const auto tip=DurablePluginApprovalV1::recover(paths,scope,kCapability);
  auto plugin=CommonQuoteSignalPluginV1::load_approved(
      module,helper,paths,kConfig);
  if (!tip || !plugin) return fail(__LINE__);
  const auto data=dir/"data";
  const auto reference_path=data/"reference.grf";
  const contracts::MarketReferenceV1 reference{
      {1,1,"USD",2},{2,1,"America/New_York"},
      {1,10,300,1},{7,99,1,1,2,{1,2},{1,0},{100,0}}};
  if (!memory_delivery(data,*plugin,*tip,reference) || !sparse_delivery(dir,helper,module,reference)) return fail(__LINE__);
  market_reference::DurableMarketReferenceV1 catalog(reference_path);
  if (catalog.publish(1,reference)!=
      market_reference::ReferencePublishStatusV1::Published) return fail(__LINE__);
  const auto cut=catalog.current();
  if (!cut) return fail(__LINE__);
  const auto qd_path=data/"quote.gqd";
  DurableQuoteDecisionV1 qd(qd_path,kConfig,reference_path,
      DecisionJournalOpenModeV1::CreateNew,cut);
  if (!qd.healthy()) return fail(__LINE__);
  NormalizedTopOfBookV1 quote{
      kSource,1,7,99,100,101,{2,1,20241128},100,104,2,3};
  for (std::uint64_t sequence=1;sequence<=3;++sequence) {
    quote.sequence=sequence;
    quote.exchange_time_ns=100+sequence;
    quote.receive_time_ns=101+sequence;
    const auto decision=qd.evaluate(quote,104+sequence);
    if (decision.status!=QuoteDecisionStatusV1::Candidate) return fail(__LINE__);
  }
  const auto raw=qd.trusted_quote_record_receipt(2,4096);
  const auto evidence=plugin->evaluate_approved_with_evidence(
      quote,kConfig,107);
  if (!raw || !evidence) return fail(__LINE__);
  const int fd=::open(qd_path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  struct stat info{};
  CommonPluginDecisionHeaderV1 header;
  header.qd_path=qd_path;
  const bool read=fd>=0 && ::fstat(fd,&info)==0 &&
      ::pread(fd,header.qd_header.data(),header.qd_header.size(),0)==
          static_cast<ssize_t>(header.qd_header.size());
  if (fd>=0) ::close(fd);
  if (!read) return fail(__LINE__);
  header.qd_device=static_cast<std::uint64_t>(info.st_dev);
  header.qd_inode=static_cast<std::uint64_t>(info.st_ino);
  header.scope_digest=scope;
  header.configuration_digest=configuration;
  header.selected=*tip;
  const auto prior=DurablePluginApprovalV1::recover(
      std::span(paths.data(),2),scope,kCapability);
  if (!prior) return fail(__LINE__);
  header.prior_approval_digest=prior->approval_digest;
  const auto gqp_path=data/"decision.gqp2";
  std::uint64_t candidate_fingerprint{};
  {
    DurableCommonPluginDecisionV1 journal(gqp_path,header,kConfig,
        reference_path,paths,CommonPluginDecisionOpenModeV1::CreateNew);
    const auto initial=journal.status();
    const auto first=initial==CommonPluginDecisionStatusV1::Ready ?
        journal.append(*raw,*evidence) : CommonPluginDecisionAppendV1::Unavailable;
    const auto replay=first==CommonPluginDecisionAppendV1::Applied ?
        journal.append(*raw,*evidence) : CommonPluginDecisionAppendV1::Unavailable;
    if (initial!=CommonPluginDecisionStatusV1::Ready ||
        first!=CommonPluginDecisionAppendV1::Applied ||
        replay!=CommonPluginDecisionAppendV1::Replay) {
      std::fprintf(stderr,"GQP2 create=%u append=%u replay=%u final=%u\n",
          static_cast<unsigned>(initial),static_cast<unsigned>(first),
          static_cast<unsigned>(replay),static_cast<unsigned>(journal.status()));
      return fail(__LINE__);
    }
    const auto record=journal.record(3);
    if (!record || !record->signal || !record->intent ||
        record->intent->intent_id!=1003) return fail(__LINE__);
    const auto receipt=journal.mint_candidate_receipt(3,4096);
    if (!receipt || !receipt->fingerprint() ||
        !receipt->matches_candidate(3,*record->intent)) return fail(__LINE__);
    candidate_fingerprint=receipt->fingerprint();
    const auto reread=DurableCommonPluginDecisionV1::read_candidate_prefix(
        gqp_path,header,kConfig,reference_path,paths,*receipt,*raw);
    if (!reread || !reread->intent ||
        reread->intent->intent_id!=1003) return fail(__LINE__);
    const auto route=read_common_plugin_route_evidence_v1(
        gqp_path,header,kConfig,reference_path,paths,module,helper,
        *receipt,*raw);
    if (!route || route->common_plugin_fingerprint!=receipt->fingerprint() ||
        route->decision.intent.intent_id!=1003 ||
        read_common_plugin_route_evidence_v1(gqp_path,header,kConfig,
            reference_path,paths,module,data/"missing-helper",*receipt,*raw))
      return fail(__LINE__);
  }
  {
    DurableCommonPluginDecisionV1 recovered(gqp_path,header,kConfig,
        reference_path,paths,CommonPluginDecisionOpenModeV1::RecoverExisting);
    const auto record=recovered.record(3);
    if (recovered.status()!=CommonPluginDecisionStatusV1::Ready ||
        !record || !record->intent || record->intent->intent_id!=1003)
      return fail(__LINE__);
    const auto proof=recovered.recovered_history_proof(4096);
    const auto view=proof ?
        DurableCommonPluginDecisionV1::read_recovered_history_prefix(
            gqp_path,header,kConfig,paths,*proof) :
        std::optional<RecoveredCommonPluginDecisionHistoryViewV1>{};
    if (!view || !view->outcome(3) ||
        view->fingerprint(3)!=candidate_fingerprint ||
        view->outcome(4) || !proof->writer_active()) return fail(__LINE__);
  }
  {
    int sync_calls=0;
    const auto fault_sync=[&](int descriptor) {
      return ++sync_calls==1 ? ::fsync(descriptor) : -1;
    };
    DurableCommonPluginDecisionV1 fault(data/"sync-fault.gqp2",header,
        kConfig,reference_path,paths,
        CommonPluginDecisionOpenModeV1::CreateNew,fault_sync);
    if (fault.status()!=CommonPluginDecisionStatusV1::Ready ||
        fault.append(*raw,*evidence)!=CommonPluginDecisionAppendV1::Unavailable ||
        fault.status()!=CommonPluginDecisionStatusV1::IoError ||
        fault.mint_candidate_receipt(3,4096)) return fail(__LINE__);
  }
  quote.sequence=4;
  quote.exchange_time_ns=104;
  quote.receive_time_ns=105;
  if (qd.evaluate(quote,108).status!=QuoteDecisionStatusV1::Candidate)
    return fail(__LINE__);
  {
    DurableCommonPluginDecisionV1 recovered(gqp_path,header,kConfig,
        reference_path,paths,CommonPluginDecisionOpenModeV1::RecoverExisting);
    if (recovered.status()!=CommonPluginDecisionStatusV1::Ready ||
        recovered.record(4) || recovered.mint_candidate_receipt(3,4096))
      return fail(__LINE__);
  }
  const auto worker_qd=data/"worker.gqd";
  const auto worker_gqp=data/"worker.gqp2";
  {
    StrategyQuoteEventLoopV1 loop(worker_qd,kConfig,reference_path,
        DecisionJournalOpenModeV1::CreateNew,cut,2);
    if (!loop.enable_fresh_candidates(4096) ||
        !loop.configure_common_plugin({paths,module,helper,worker_gqp,{}}) ||
        loop.start()!=StrategyQuoteStartStatusV1::Ready ||
        !loop.bind_owner() || !loop.bind_producer()) return fail(__LINE__);
    for (std::uint64_t sequence=1;sequence<=4;++sequence) {
      quote.sequence=sequence;
      quote.exchange_time_ns=100+sequence;
      quote.receive_time_ns=101+sequence;
      quote.ask_ticks=sequence==4 ? 106 : 104;
      if (loop.try_submit(quote,104+sequence)!=
          runtime::PartitionSubmitStatusV1::Accepted)
        return fail(__LINE__);
      const auto deadline=std::chrono::steady_clock::now()+
          std::chrono::seconds(5);
      std::optional<StrategyQuoteCompletionV1> result;
      do {
        if (loop.tick().status==runtime::EventLoopTickStatusV1::Faulted)
          return fail(__LINE__);
        result=loop.try_take();
        if (result) break;
        std::this_thread::yield();
      } while (std::chrono::steady_clock::now()<deadline);
      if (!result || result->durability!=StrategyQuoteDurabilityV1::Recorded)
        return fail(__LINE__);
      if (sequence<3 &&
          (result->common_status!=StrategyCommonPluginStatusV1::Builtin ||
           !result->fresh_candidate)) return fail(__LINE__);
      if (sequence==3 &&
          (result->common_status!=
               StrategyCommonPluginStatusV1::PromotionRecorded ||
           !result->common_candidate || result->fresh_candidate ||
           !result->common_candidate->receipt.fingerprint()))
        return fail(__LINE__);
      if (sequence==4 &&
          (result->common_status!=
               StrategyCommonPluginStatusV1::PromotionRecorded ||
           result->common_candidate ||
           result->decision.status!=QuoteDecisionStatusV1::NoSignal))
        return fail(__LINE__);
    }
    if (loop.stop()) return fail(__LINE__);
  }
  {
    StrategyQuoteEventLoopV1 recovered(worker_qd,kConfig,reference_path,
        DecisionJournalOpenModeV1::RecoverExisting,cut,2);
    if (!recovered.enable_fresh_candidates(4096) ||
        !recovered.enable_recovered_history(4096) ||
        !recovered.configure_common_plugin(
            {paths,module,helper,worker_gqp,{}}) ||
        recovered.start()!=StrategyQuoteStartStatusV1::Ready)
      return fail(__LINE__);
    const auto raw_proof=recovered.recovered_history_proof();
    const auto common_proof=recovered.recovered_common_history_proof();
    const auto raw_view=raw_proof ?
        DurableQuoteDecisionV1::read_recovered_history_prefix(
            worker_qd,kConfig,cut->evidence(),*raw_proof) :
        std::optional<RecoveredQuoteHistoryViewV1>{};
    const int journal=::open(worker_gqp.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
    std::array<std::uint8_t,8> first{};
    const bool header_start=journal>=0 &&
        ::pread(journal,first.data(),first.size(),0)==
            static_cast<ssize_t>(first.size());
    const auto size=header_start ?
        (static_cast<std::uint32_t>(first[4])<<24U)|
        (static_cast<std::uint32_t>(first[5])<<16U)|
        (static_cast<std::uint32_t>(first[6])<<8U)|first[7] : 0;
    std::vector<std::uint8_t> header_bytes(size && size<=8192 ? size : 0);
    const bool header_read=!header_bytes.empty() &&
        ::pread(journal,header_bytes.data(),header_bytes.size(),0)==
            static_cast<ssize_t>(header_bytes.size());
    if (journal>=0) ::close(journal);
    const auto binding=header_read ?
        decode_common_plugin_header_v1(header_bytes) :
        std::optional<CommonPluginDecisionHeaderV1>{};
    const auto common_view=common_proof && binding ?
        DurableCommonPluginDecisionV1::read_recovered_history_prefix(
            worker_gqp,*binding,kConfig,paths,*common_proof) :
        std::optional<RecoveredCommonPluginDecisionHistoryViewV1>{};
    const auto route=raw_view && common_view ?
        read_recovered_common_plugin_route_evidence_v1(
            *raw_view,*common_view,kConfig,paths,module,helper,3) :
        std::optional<CommonPluginRouteEvidenceV1>{};
    if (!route || route->decision.intent.intent_id!=1003 ||
        !common_view->outcome(4) ||
        read_recovered_common_plugin_route_evidence_v1(
            *raw_view,*common_view,kConfig,paths,module,helper,4) ||
        recovered.stop()) return fail(__LINE__);
  }
  return true;
}

bool publish_rollback_and_fence(const fs::path& dir) {
  const auto paths=approval_paths(dir);
  std::array<std::uint8_t,32> scope{},configuration{};
  if (!common_quote_plugin_digests_v1(kConfig,scope,configuration))
    return false;
  const auto prior=DurablePluginApprovalV1::recover(paths,scope,kCapability);
  if (!prior) return false;
  PluginApprovalRecordV1 rollback;
  rollback.manifest=prior->manifest;
  rollback.manifest.generation=4;
  rollback.manifest.effective_sequence=5;
  rollback.manifest.stage=PluginRolloutStageV1::Rollback;
  rollback.prior_approval_digest=prior->approval_digest;
  const auto rollback_path=dir/"four.gpa2";
  if (!DurablePluginApprovalV1::publish(rollback_path,rollback,paths) ||
      ::chmod(rollback_path.c_str(),0444)!=0) return false;
  auto current=paths;
  current.push_back(rollback_path);
  const auto tip=DurablePluginApprovalV1::recover(current,scope,kCapability);
  return tip && CommonPluginRollbackFenceV1::publish(
      dir/"fence.gqf2",dir/"data"/"decision.gqp2",
      prior->approval_digest,tip->approval_digest) &&
      CommonPluginRollbackFenceV1::publish(
          dir/"worker-fence.gqf2",dir/"data"/"worker.gqp2",
          prior->approval_digest,tip->approval_digest);
}

bool verify_rollback_worker(uid_t user,gid_t group,const fs::path& dir,
    const fs::path& helper,const fs::path& module,bool unresolved) {
  if (::setgroups(0,nullptr)!=0 || ::setgid(group)!=0 ||
      ::setuid(user)!=0 || ::geteuid()!=user || !user) return false;
  auto paths=approval_paths(dir);
  paths.push_back(dir/"four.gpa2");
  const auto data=dir/"data";
  const auto reference=data/"reference.grf";
  const auto cut=market_reference::DurableMarketReferenceV1::recover_trusted(
      reference);
  if (!cut) return false;
  StrategyQuoteEventLoopV1 recovered(data/"worker.gqd",kConfig,reference,
      DecisionJournalOpenModeV1::RecoverExisting,*cut,2);
  const auto gqp=unresolved ? data/"worker-unresolved.gqp2" :
      data/"worker.gqp2";
  const auto fence=unresolved ? dir/"worker-unresolved-fence.gqf2" :
      dir/"worker-fence.gqf2";
  const bool configured=recovered.enable_fresh_candidates(4096) &&
      recovered.enable_recovered_history(4096) &&
      recovered.configure_common_plugin({paths,module,helper,gqp,fence});
  const auto started=configured ? recovered.start() :
      StrategyQuoteStartStatusV1::InvalidConfig;
  const auto count=recovered.recovered_prefix().size();
  const auto stopped=recovered.stop();
  const bool okay=configured && started==(unresolved ?
      StrategyQuoteStartStatusV1::HistoryOnly :
      StrategyQuoteStartStatusV1::Ready) && count==4 && !stopped;
  if (!okay)
    std::fprintf(stderr,
        "GQP2 rollback worker unresolved=%d configured=%d start=%u records=%zu stop=%d\n",
        unresolved,configured,static_cast<unsigned>(started),count,
        stopped.has_value());
  return okay;
}

bool publish_unresolved_worker_fence(const fs::path& dir) {
  const auto data=dir/"data";
  const auto source=data/"worker.gqp2";
  const auto incomplete=data/"worker-unresolved.gqp2";
  if (!fs::copy_file(source,incomplete)) return false;
  const int fd=::open(incomplete.c_str(),O_RDWR|O_NOFOLLOW|O_CLOEXEC);
  if (fd<0) return false;
  std::array<std::uint8_t,8> frame{};
  std::size_t end{};
  bool valid=true;
  for (int index=0;index<2;++index) {
    if (::pread(fd,frame.data(),frame.size(),static_cast<off_t>(end))!=
        static_cast<ssize_t>(frame.size())) { valid=false; break; }
    const auto length=(static_cast<std::uint32_t>(frame[4])<<24U)|
        (static_cast<std::uint32_t>(frame[5])<<16U)|
        (static_cast<std::uint32_t>(frame[6])<<8U)|frame[7];
    if (length<20 || length>8192) { valid=false; break; }
    end+=length;
  }
  valid=valid && ::ftruncate(fd,static_cast<off_t>(end))==0 &&
      ::fsync(fd)==0;
  ::close(fd);
  if (!valid || ::chmod(incomplete.c_str(),0444)!=0) return false;
  const auto paths=approval_paths(dir);
  std::array<std::uint8_t,32> scope{},configuration{};
  if (!common_quote_plugin_digests_v1(kConfig,scope,configuration))
    return false;
  const auto prior=DurablePluginApprovalV1::recover(paths,scope,kCapability);
  auto current=paths;
  current.push_back(dir/"four.gpa2");
  const auto tip=DurablePluginApprovalV1::recover(current,scope,kCapability);
  return prior && tip && CommonPluginRollbackFenceV1::publish(
      dir/"worker-unresolved-fence.gqf2",incomplete,
      prior->approval_digest,tip->approval_digest);
}

bool publish_new_cycle(const fs::path& dir) {
  auto paths=approval_paths(dir);
  paths.push_back(dir/"four.gpa2");
  std::array<std::uint8_t,32> scope{},configuration{};
  if (!common_quote_plugin_digests_v1(kConfig,scope,configuration))
    return false;
  const auto rollback=DurablePluginApprovalV1::recover(paths,scope,kCapability);
  if (!rollback || rollback->manifest.stage!=PluginRolloutStageV1::Rollback)
    return false;
  PluginApprovalRecordV1 next;
  next.manifest=rollback->manifest;
  next.manifest.generation=5;
  next.manifest.effective_sequence=6;
  next.manifest.stage=PluginRolloutStageV1::Shadow;
  next.prior_approval_digest=rollback->approval_digest;
  const auto fifth=dir/"five.gpa2";
  return DurablePluginApprovalV1::publish(fifth,next,paths) &&
      ::chmod(fifth.c_str(),0444)==0;
}

bool verify_fence(uid_t user,gid_t group,const fs::path& dir) {
  if (::setgroups(0,nullptr)!=0 || ::setgid(group)!=0 ||
      ::setuid(user)!=0 || ::geteuid()!=user || !user) return false;
  auto paths=approval_paths(dir);
  paths.push_back(dir/"four.gpa2");
  std::array<std::uint8_t,32> scope{},configuration{};
  if (!common_quote_plugin_digests_v1(kConfig,scope,configuration))
    return false;
  const auto rollback=DurablePluginApprovalV1::recover(paths,scope,kCapability);
  paths.push_back(dir/"five.gpa2");
  const auto selected=DurablePluginApprovalV1::select_promotion_history(
      paths,scope,kCapability,3);
  if (!selected || !rollback ||
      selected->current.manifest.stage!=PluginRolloutStageV1::Shadow)
    return false;
  const auto gqp_path=dir/"data"/"decision.gqp2";
  const auto fence_path=dir/"fence.gqf2";
  const auto length=fs::file_size(gqp_path);
  const auto qd_path=dir/"data"/"quote.gqd";
  const auto reference_path=dir/"data"/"reference.grf";
  const auto reference=market_reference::DurableMarketReferenceV1::
      recover_current(reference_path);
  DurableQuoteDecisionV1 qd(qd_path,kConfig,reference_path,
      DecisionJournalOpenModeV1::RecoverExisting);
  const auto history=qd.recovered_history_proof(4096);
  const auto raw=reference && history ?
      DurableQuoteDecisionV1::read_recovered_history_prefix(
          qd_path,kConfig,*reference,*history) :
      std::optional<RecoveredQuoteHistoryViewV1>{};
  const auto route=raw ? read_fenced_common_plugin_route_evidence_v1(
      *raw,gqp_path,fence_path,kConfig,paths,dir/"module",dir/"helper",3) :
      std::optional<CommonPluginRouteEvidenceV1>{};
  if (!route || route->decision.intent.intent_id!=1003 ||
      read_fenced_common_plugin_route_evidence_v1(*raw,gqp_path,
          dir/"missing.gqf2",kConfig,paths,dir/"module",dir/"helper",3) ||
      read_fenced_common_plugin_route_evidence_v1(*raw,gqp_path,
          fence_path,kConfig,paths,dir/"module",dir/"helper",2)) return false;
  if (!CommonPluginRollbackFenceV1::verify(fence_path,gqp_path,
          selected->selected.approval_digest,
          rollback->approval_digest,length) ||
      CommonPluginRollbackFenceV1::verify(fence_path,gqp_path,
          selected->selected.approval_digest,
          rollback->approval_digest,length+1) ||
      CommonPluginRollbackFenceV1::verify(dir/"missing.gqf2",gqp_path,
          selected->selected.approval_digest,
          rollback->approval_digest,length)) return false;
  const auto replacement=dir/"data"/"replacement.gqp2";
  const auto original=dir/"data"/"original.gqp2";
  if (!fs::copy_file(gqp_path,replacement)) return false;
  fs::rename(gqp_path,original);
  fs::rename(replacement,gqp_path);
  const bool rejects_replaced=!CommonPluginRollbackFenceV1::verify(
      fence_path,gqp_path,selected->selected.approval_digest,
      rollback->approval_digest,length);
  fs::rename(gqp_path,replacement);
  fs::rename(original,gqp_path);
  if (!rejects_replaced) return false;
  const int fd=::open(gqp_path.c_str(),O_WRONLY|O_NOFOLLOW|O_CLOEXEC);
  if (fd<0) return false;
  const std::uint8_t bad='X';
  const bool changed=::pwrite(fd,&bad,1,0)==1 && ::fsync(fd)==0;
  ::close(fd);
  return changed && !CommonPluginRollbackFenceV1::verify(fence_path,gqp_path,
      selected->selected.approval_digest,
      rollback->approval_digest,length);
}
}

int main(int argc,char** argv) {
  if (argc!=5 || ::geteuid()!=0) return 2;
  try {
    const auto user=static_cast<uid_t>(std::stoul(argv[1]));
    const auto group=static_cast<gid_t>(std::stoul(argv[2]));
#ifdef __APPLE__
    constexpr char pattern[]="/private/var/db/gtrader-gqp2-XXXXXX";
#else
    constexpr char pattern[]="/var/lib/gtrader-gqp2-XXXXXX";
#endif
    std::array<char,sizeof(pattern)> folder{};
    std::copy_n(pattern,sizeof(pattern),folder.begin());
    if (!::mkdtemp(folder.data())) return 3;
    const fs::path dir(folder.data());
    const auto cleanup=[&] { std::error_code error; fs::remove_all(dir,error); };
    const auto helper=dir/"helper",module=dir/"module";
    const auto data=dir/"data";
    const bool ready=::chmod(dir.c_str(),0755)==0 &&
        fs::create_directory(data) && ::chmod(data.c_str(),0777)==0 &&
        fs::copy_file(argv[3],helper) && fs::copy_file(argv[4],module) &&
        ::chmod(helper.c_str(),0555)==0 && ::chmod(module.c_str(),0444)==0 &&
        publish(dir,helper,module) && fs::create_directory(dir/"sparse") &&
        ::chmod((dir/"sparse").c_str(),0755)==0 && publish(dir/"sparse",helper,module,2);
    if (!ready) { cleanup(); return 4; }
    const pid_t child=::fork();
    if (child==0) _exit(exercise(user,group,dir,helper,module) ? 0 : 5);
    int status{};
    const bool okay=child>0 && ::waitpid(child,&status,0)==child &&
        WIFEXITED(status) && WEXITSTATUS(status)==0;
    if (!okay) { cleanup(); return 6; }
    if (!publish_rollback_and_fence(dir)) {
      cleanup(); return 8;
    }
    const pid_t worker_child=::fork();
    if (worker_child==0)
      _exit(verify_rollback_worker(user,group,dir,helper,module,false) ? 0 : 15);
    const bool worker_okay=worker_child>0 &&
        ::waitpid(worker_child,&status,0)==worker_child &&
        WIFEXITED(status) && WEXITSTATUS(status)==0;
    if (!worker_okay) { cleanup(); return 15; }
    if (!publish_unresolved_worker_fence(dir)) { cleanup(); return 16; }
    const pid_t unresolved_child=::fork();
    if (unresolved_child==0)
      _exit(verify_rollback_worker(user,group,dir,helper,module,true) ? 0 : 17);
    const bool unresolved_okay=unresolved_child>0 &&
        ::waitpid(unresolved_child,&status,0)==unresolved_child &&
        WIFEXITED(status) && WEXITSTATUS(status)==0;
    if (!unresolved_okay) { cleanup(); return 17; }
    if (!publish_new_cycle(dir)) { cleanup(); return 18; }
    const pid_t fence_child=::fork();
    if (fence_child==0)
      _exit(verify_fence(user,group,dir) ? 0 : 9);
    const bool fenced=fence_child>0 &&
        ::waitpid(fence_child,&status,0)==fence_child &&
        WIFEXITED(status) && WEXITSTATUS(status)==0;
    cleanup();
    return fenced ? 0 : 10;
  } catch (...) { return 7; }
}
