#include <gtrader/strategy_sim/durable_rollout_approval_v1.hpp>
#include <gtrader/strategy_sim/durable_rollout_policy_v1.hpp>
#include <gtrader/strategy_sim/durable_plugin_decision_v1.hpp>
#include <gtrader/strategy_sim/promoted_route_evidence_v1.hpp>
#include <gtrader/strategy_sim/strategy_quote_event_loop_v1.hpp>
#ifdef GTRADER_PLUGIN_SHA256_AVAILABLE
#include <gtrader/strategy_sim/detail/quote_signal_sha256_v1.hpp>
#include <fcntl.h>
#endif

#include <cassert>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <thread>
#include <sys/stat.h>
#include <unistd.h>

namespace {
using namespace gtrader;
using namespace gtrader::strategy_sim;
using Mode=DecisionJournalOpenModeV1;
using Status=StrategyQuoteRolloutStatusV1;
using Durability=StrategyQuoteDurabilityV1;
namespace fs=std::filesystem;

constexpr QuoteSourceV1 kSource{1,20,3,7};
constexpr StrategyIntentConfigV1 kConfig{
    kSource,10,300,7,99,contracts::Side::Buy,105,4,1000,10,10};
constexpr RolloutScopeV1 kScope{1,20,3,7,7,99};
constexpr NormalizedTopOfBookV1 kQuote{
    kSource,1,7,99,100,101,{2,1,20241128},100,104,2,3};
constexpr std::size_t kProofBudget=4096;

fs::path schedule(const fs::path& dir,const ArtifactSha256V1& digest,
    bool include_rollback) {
  assert(fs::create_directory(dir));
  DurableRolloutPolicyV1 ledger(dir/"policy.gpr",kScope,
      RolloutLedgerOpenModeV1::CreateNew);
  constexpr RolloutStageV1 stages[]={RolloutStageV1::Shadow,
      RolloutStageV1::OfflineCanaryVetoOnly,RolloutStageV1::BuiltinRollback};
  fs::path approval;
  for (std::uint64_t generation=1;generation<=(include_rollback ? 3U : 2U);
       ++generation) {
    assert(ledger.append({generation,generation,stages[generation-1],{1,3,1},digest}));
    const auto proposed=ledger.confirmation_cut();
    approval=dir/("approval-"+std::to_string(generation)+".gra");
    assert(proposed && DurableRolloutApprovalV1::publish(approval,*proposed));
    const auto observed=DurableRolloutApprovalV1::read(approval);
    assert(observed && observed->generation==generation &&
           ledger.attach_confirmed_cut(*observed));
  }
  return approval;
}

fs::path promotion_schedule(const fs::path& dir,const ArtifactSha256V1& digest) {
  assert(fs::create_directory(dir));
  DurableRolloutPolicyV1 ledger(dir/"policy.gpr",kScope,
      RolloutLedgerOpenModeV1::CreateNew);
  const RolloutStageV1 stages[]{RolloutStageV1::Shadow,
      RolloutStageV1::OfflineCanaryVetoOnly,RolloutStageV1::OfflinePromoted};
  fs::path approval;
  for (std::uint64_t generation=1;generation<=3;++generation) {
    assert(ledger.append({generation,generation,stages[generation-1],
        {1,3,1},digest}));
    const auto proposed=ledger.confirmation_cut();
    approval=dir/("approval-"+std::to_string(generation)+".gra");
    assert(proposed && DurableRolloutApprovalV1::publish(approval,*proposed) &&
        ledger.attach_confirmed_cut(*proposed));
  }
  return approval;
}

StrategyQuoteCompletionV1 submit_quote(StrategyQuoteEventLoopV1& loop,
    const NormalizedTopOfBookV1& quote,std::uint64_t observed_at) {
  assert(loop.try_submit(quote,observed_at)==runtime::PartitionSubmitStatusV1::Accepted);
  const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(5);
  do {
    assert(loop.tick().status!=runtime::EventLoopTickStatusV1::Faulted);
    if (auto completion=loop.try_take()) return *completion;
    std::this_thread::yield();
  } while (std::chrono::steady_clock::now()<deadline);
  std::abort();
}

StrategyQuoteCompletionV1 submit(StrategyQuoteEventLoopV1& loop,
    std::uint64_t sequence,std::uint64_t observed_at) {
  auto quote=kQuote;
  quote.sequence=sequence;
  quote.exchange_time_ns+=sequence-1;
  quote.receive_time_ns+=sequence-1;
  return submit_quote(loop,quote,observed_at);
}

void start(StrategyQuoteEventLoopV1& loop,const StrategyQuoteRolloutConfigV1& rollout) {
  assert(loop.enable_fresh_candidates(kProofBudget) && loop.configure_rollout(rollout));
  assert(loop.start()==StrategyQuoteStartStatusV1::Ready);
  assert(loop.bind_owner() && loop.bind_producer());
}

void check_candidate(const StrategyQuoteCompletionV1& result,std::uint64_t generation,
    Status expected,bool fresh) {
  assert(result.durability==Durability::Recorded &&
         result.decision.status==QuoteDecisionStatusV1::Candidate &&
         result.decision.intent && result.rollout_generation==generation &&
         result.rollout_status==expected && result.fresh_candidate.has_value()==fresh);
}

#ifdef GTRADER_PLUGIN_SHA256_AVAILABLE
ArtifactSha256V1 digest_of(const fs::path& path) {
  const int fd=::open(path.c_str(),O_RDONLY|O_CLOEXEC);
  assert(fd>=0);
  ArtifactSha256V1 digest{};
  assert(detail::quote_signal_sha256_fd_v1(fd,digest));
  assert(::close(fd)==0);
  return digest;
}

PluginDecisionBindingV1 promotion_binding_for(const fs::path& decision_path,
    const fs::path& approval_path,const ArtifactSha256V1& artifact) {
  const int fd=::open(decision_path.c_str(),O_RDONLY|O_CLOEXEC);
  assert(fd>=0);
  struct stat info{};
  std::array<std::uint8_t,276> header{};
  assert(::fstat(fd,&info)==0 &&
         ::pread(fd,header.data(),header.size(),0)==
             static_cast<ssize_t>(header.size()) && ::close(fd)==0);
  const auto approval=DurableRolloutApprovalV1::read(approval_path);
  assert(approval);
  return {kScope,decision_path,static_cast<std::uint64_t>(info.st_dev),
      static_cast<std::uint64_t>(info.st_ino),header,approval_path,*approval,
      artifact};
}

std::string bytes(const fs::path& path) {
  std::ifstream input(path,std::ios::binary);
  assert(input);
  return {std::istreambuf_iterator<char>(input),{}};
}
#endif
}

int main(int argc,char** argv) {
  assert(argc==5);
  const fs::path inverted=argv[1],helper=argv[2];
  char pattern[]="/tmp/gtrader-owner-rollout-XXXXXX";
  assert(::mkdtemp(pattern));
  const fs::path dir(pattern);
  const auto reference_path=dir/"reference.grf";
  const contracts::MarketReferenceV1 reference{
      {1,1,"USD",2},{2,1,"America/New_York"},
      {1,10,300,1},{7,99,1,1,2,{1,2},{1,0},{100,0}}};
  market_reference::DurableMarketReferenceV1 catalog(reference_path);
  assert(catalog.publish(1,reference)==market_reference::ReferencePublishStatusV1::Published);
  const auto cut=catalog.current();
  assert(cut);
  const auto verify_unavailable=[&](const fs::path& scenario,const fs::path& plugin,
                                    const ArtifactSha256V1& digest) {
    const StrategyQuoteRolloutConfigV1 rollout{schedule(scenario,digest,false),plugin,helper};
    StrategyQuoteEventLoopV1 loop(scenario/"decision.gqd",kConfig,reference_path,
        Mode::CreateNew,cut,2);
    start(loop,rollout);
    assert(submit(loop,1,105).durability==Durability::Recorded);
    check_candidate(submit(loop,2,106),2,Status::Unavailable,false);
    assert(!loop.stop());
  };
#ifdef GTRADER_PLUGIN_SHA256_AVAILABLE
  const fs::path matching=argv[3],bad_signal=argv[4];
  const auto digest=digest_of(inverted);
  const StrategyQuoteRolloutConfigV1 rollout{schedule(dir/"timeline",digest,true),
      inverted,helper};
  const auto decision_path=dir/"decision.gqd";
  const auto approved=DurableRolloutApprovalV1::read(rollout.approval_path);
  assert(approved);
  {
    auto wrong_config=kConfig;
    ++wrong_config.source.epoch;
    const auto wrong_path=dir/"wrong-approval-scope.gqd";
    StrategyQuoteEventLoopV1 rejected(wrong_path,wrong_config,reference_path,
        Mode::CreateNew,cut,2);
    assert(rejected.enable_fresh_candidates(kProofBudget) &&
           rejected.configure_rollout(rollout));
    assert(rejected.start()==StrategyQuoteStartStatusV1::Unavailable &&
           !fs::exists(wrong_path));
  }
  {
    StrategyQuoteEventLoopV1 loop(decision_path,kConfig,reference_path,Mode::CreateNew,cut,2);
    start(loop,rollout);
    const auto shadow=submit(loop,1,105);
    check_candidate(shadow,1,Status::Shadow,true);
    assert(shadow.shadow_status==StrategyQuoteShadowStatusV1::Disagreement);
    assert(shadow.fresh_candidate->receipt.matches_rollout(&*approved) &&
           !shadow.fresh_candidate->receipt.matches_rollout(nullptr));
    check_candidate(submit(loop,2,106),2,Status::CanaryVetoed,false);
    check_candidate(submit(loop,3,107),3,Status::Builtin,true);
    assert(!loop.stop());
  }
  const auto committed=bytes(decision_path);
  {
    StrategyQuoteEventLoopV1 historical(decision_path,kConfig,reference_path,
        Mode::RecoverExisting,cut,2);
    assert(historical.enable_fresh_candidates(kProofBudget));
    assert(historical.enable_recovered_history(kProofBudget));
    assert(historical.start()==StrategyQuoteStartStatusV1::HistoryOnly &&
           historical.recovered_prefix().size()==3 &&
           !historical.recovered_history_proof() &&
           !historical.bind_owner());
    assert(!historical.stop() && bytes(decision_path)==committed);
  }
  {
    DurableQuoteDecisionV1 historical(decision_path,kConfig,reference_path,
        Mode::RecoverExisting);
    assert(historical.healthy() && historical.requires_rollout() &&
           historical.candidate_receipt(1) &&
           !historical.trusted_candidate_receipt(1));
    const auto audit=historical.recovered_history_proof(kProofBudget);
    assert(audit && !audit->matches_active_rollout(nullptr) &&
           !audit->matches_active_rollout(&*approved));
    const auto history=DurableQuoteDecisionV1::read_recovered_history_prefix(
        decision_path,kConfig,cut->evidence(),*audit);
    assert(history && history->record_count()==3);
  }
  {
    StrategyQuoteEventLoopV1 loop(decision_path,kConfig,reference_path,
        Mode::RecoverExisting,cut,2);
    start(loop,rollout);
    const auto history=loop.recovered_prefix();
    assert(history.size()==3 && history[1].quote.sequence==2 && history[1].decision.intent &&
           history[1].decision.status==QuoteDecisionStatusV1::Candidate && !loop.try_take());
    const auto replay=submit(loop,2,250);
    assert(replay.durability==Durability::Replay &&
           replay.decision.status==QuoteDecisionStatusV1::ReplayCandidate &&
           replay.evaluation_time_ns==106 && replay.rollout_status==Status::NotEvaluated &&
           !replay.fresh_candidate);
    assert(!loop.stop() && bytes(decision_path)==committed);
  }
  const auto mismatched=digest_of(matching);
  assert(digest!=mismatched);
  verify_unavailable(dir/"wrong-digest",inverted,mismatched);
  verify_unavailable(dir/"invalid-plugin-result",bad_signal,digest_of(bad_signal));
  {
    const auto artifact=digest_of(matching);
    const StrategyQuoteRolloutConfigV1 allowed{
        schedule(dir/"allow",artifact,false),matching,helper};
    const auto approved=DurableRolloutApprovalV1::read(allowed.approval_path);
    const auto canary_journal=dir/"allow.gqd";
    assert(approved && approved->generation==2);
    std::optional<TrustedDurableCandidateReceiptV1> original;
    {
      StrategyQuoteEventLoopV1 loop(canary_journal,kConfig,reference_path,
          Mode::CreateNew,cut,2);
      start(loop,allowed);
      assert(submit(loop,1,105).durability==Durability::Recorded);
      const auto canary=submit(loop,2,106);
      check_candidate(canary,2,Status::CanaryAllowed,true);
      original=canary.fresh_candidate->receipt;
      assert(original->matches_rollout(&*approved) && !loop.stop());
    }
    const auto rollback_path=dir/"allow"/"approved-rollback.gra";
    {
      DurableRolloutPolicyV1 ledger(approved->path,kScope,
          RolloutLedgerOpenModeV1::RecoverExisting,approved);
      assert(ledger.status()==RolloutLedgerStatusV1::Ready &&
             ledger.append({3,3,RolloutStageV1::BuiltinRollback,{1,3,1},artifact}));
      const auto proposed=ledger.confirmation_cut();
      assert(proposed && DurableRolloutApprovalV1::publish(rollback_path,*proposed));
    }
    const auto rollback=DurableRolloutApprovalV1::read(rollback_path);
    assert(rollback && rollback->generation==3 &&
           !DurableRolloutPolicyV1::verifies_cut(*approved));
    StrategyQuoteEventLoopV1 resumed(canary_journal,kConfig,reference_path,
        Mode::RecoverExisting,cut,2);
    assert(resumed.enable_recovered_history(kProofBudget));
    start(resumed,{rollback_path,matching,helper});
    const auto proof=resumed.recovered_history_proof();
    assert(proof && proof->writer_active() &&
           proof->matches_active_rollout(&*rollback) &&
           !proof->matches_active_rollout(&*approved) &&
           !proof->matches_active_rollout(nullptr));
    const auto observer=[&] {
      return DurableQuoteDecisionV1::read_recovered_history_prefix(
          canary_journal,kConfig,cut->evidence(),*proof);
    };
    const auto view=observer();
    assert(view && view->record_count()==2 && view->candidate(1) &&
           view->candidate(1)->intent.intent_id==1002 &&
           !original->matches_recovered_writer(*proof));
    const auto replay=submit(resumed,2,250);
    assert(replay.durability==Durability::Replay && !replay.fresh_candidate);
    const auto fresh=submit(resumed,3,107);
    check_candidate(fresh,3,Status::Builtin,true);
    const auto& receipt=fresh.fresh_candidate->receipt;
    assert(receipt.matches_recovered_writer(*proof) &&
           receipt.matches_rollout(&*rollback) && !receipt.matches_rollout(&*approved));
    const auto later=observer();
    assert(later && later->record_count()==2 && !later->candidate(2));
    assert(!resumed.stop() && !proof->writer_active());
  }
  {
    const auto promoted_dir=dir/"promoted-stage";
    const auto artifact=digest_of(matching);
    const auto approval=promotion_schedule(promoted_dir,artifact);
    StrategyQuoteEventLoopV1 loop(promoted_dir/"decision.gqd",kConfig,
        reference_path,Mode::CreateNew,cut,2);
    const auto promoted_journal=promoted_dir/"plugin.gqp";
    start(loop,{approval,matching,helper,promoted_journal});
    assert(submit(loop,1,105).durability==Durability::Recorded);
    assert(submit(loop,2,106).durability==Durability::Recorded);
    const auto promoted=submit(loop,3,107);
    assert(promoted.durability==Durability::Recorded &&
           promoted.rollout_status==Status::PromotedRecorded &&
           promoted.decision.status==QuoteDecisionStatusV1::Candidate &&
           promoted.decision.intent &&
           promoted.promoted_candidate &&
           promoted.promoted_candidate->raw_record &&
           promoted.promoted_candidate->receipt.matches_candidate(
               3,*promoted.decision.intent) &&
           !promoted.fresh_candidate);
    const auto raw=strategy_sim::DurableQuoteDecisionV1::read_quote_record_prefix(
        promoted_dir/"decision.gqd",kConfig,reference_path,
        *promoted.promoted_candidate->raw_record);
    assert(raw && raw->record_index==3 &&
           raw->record.decision.status==QuoteDecisionStatusV1::Candidate);
    const auto binding=promotion_binding_for(promoted_dir/"decision.gqd",
        approval,artifact);
    const auto prior_policy=DurableRolloutPolicyV1::approved_policy_for(
        kScope,binding.approval,2);
    const auto promoted_policy=DurableRolloutPolicyV1::approved_policy_for(
        kScope,binding.approval,3);
    assert(prior_policy &&
           prior_policy->stage==RolloutStageV1::OfflineCanaryVetoOnly &&
           promoted_policy &&
           promoted_policy->stage==RolloutStageV1::OfflinePromoted &&
           !DurableRolloutPolicyV1::approved_policy_for(
               RolloutScopeV1{2,20,3,7,7,99},binding.approval,3));
    const auto pair=read_promoted_candidate_pair_v1(promoted_journal,binding,
        kConfig,reference_path,promoted.promoted_candidate->receipt,
        *promoted.promoted_candidate->raw_record);
    assert(pair && pair->qd_index==3 && pair->intent &&
           pair->intent->intent_id==promoted.decision.intent->intent_id);
    const auto route_evidence=read_promoted_route_evidence_v1(
        promoted_journal,binding,kConfig,reference_path,
        promoted.promoted_candidate->receipt,
        *promoted.promoted_candidate->raw_record);
    assert(route_evidence && route_evidence->decision.record_index==3 &&
           route_evidence->decision.intent.intent_id==
               promoted.decision.intent->intent_id &&
           route_evidence->promotion_fingerprint==
               promoted.promoted_candidate->receipt.fingerprint());
    auto wrong_config=kConfig;
    ++wrong_config.lots;
    assert(!read_promoted_candidate_pair_v1(promoted_journal,binding,
        wrong_config,reference_path,promoted.promoted_candidate->receipt,
        *promoted.promoted_candidate->raw_record));
    assert(!loop.stop() && fs::exists(promoted_journal));
    assert(!strategy_sim::DurableQuoteDecisionV1::read_quote_record_prefix(
        promoted_dir/"decision.gqd",kConfig,reference_path,
        *promoted.promoted_candidate->raw_record));
    auto recovered_raw=std::unique_ptr<DurableQuoteDecisionV1>(new DurableQuoteDecisionV1(
        promoted_dir/"decision.gqd",kConfig,
        reference_path,Mode::RecoverExisting,cut,{}, {}, {},true));
    assert(recovered_raw->healthy());
    const auto raw_history_proof=recovered_raw->recovered_history_proof(
        fs::file_size(promoted_dir/"decision.gqd"));
    assert(raw_history_proof);
    const auto raw_history=DurableQuoteDecisionV1::read_recovered_history_prefix(
        promoted_dir/"decision.gqd",kConfig,cut->evidence(),*raw_history_proof);
    assert(raw_history);
    auto recovered_plugin=std::make_unique<DurablePluginDecisionV1>(
        promoted_journal,binding,PluginDecisionOpenModeV1::RecoverExisting);
    assert(recovered_plugin->status()==PluginDecisionStatusV1::Ready);
    const auto plugin_history_proof=recovered_plugin->recovered_history_proof(
        fs::file_size(promoted_journal));
    assert(plugin_history_proof);
    const auto plugin_history=DurablePluginDecisionV1::read_recovered_history_prefix(
        promoted_journal,binding,*plugin_history_proof);
    assert(plugin_history);
    const auto historical=read_recovered_promoted_pair_v1(
        *raw_history,*plugin_history,kConfig,3);
    const auto historical_route=read_recovered_route_evidence_v1(
        *raw_history,*plugin_history,kConfig,3);
    assert(historical && historical->intent &&
           historical->intent->intent_id==promoted.decision.intent->intent_id &&
           historical_route && historical_route->promotion_fingerprint==
               route_evidence->promotion_fingerprint &&
           historical_route->decision.record_index==3 &&
           !read_recovered_promoted_pair_v1(
               *raw_history,*plugin_history,kConfig,4));
    std::optional<RolloutConfirmationCutV1> rollback_cut;
    {
      DurableRolloutPolicyV1 ledger(binding.approval.path,kScope,
          RolloutLedgerOpenModeV1::RecoverExisting,binding.approval);
      assert(ledger.status()==RolloutLedgerStatusV1::Ready &&
             ledger.append({4,4,RolloutStageV1::BuiltinRollback,
                 {1,3,1},artifact}));
      rollback_cut=ledger.confirmation_cut();
      assert(rollback_cut && DurableRolloutApprovalV1::publish(
          promoted_dir/"rollback.gra",*rollback_cut));
    }
    assert(!DurableRolloutPolicyV1::verifies_cut(binding.approval) &&
           !DurableRolloutPolicyV1::approved_policy_for(
               kScope,binding.approval,3) &&
           read_recovered_promoted_pair_v1(
               *raw_history,*plugin_history,kConfig,3));
    recovered_plugin.reset();
    recovered_raw.reset();
    assert(rollback_cut);
    StrategyQuoteEventLoopV1 after_rollback(promoted_dir/"decision.gqd",kConfig,
        reference_path,Mode::RecoverExisting,cut,2);
    assert(after_rollback.enable_recovered_history(kProofBudget) &&
           after_rollback.enable_fresh_candidates(kProofBudget) &&
           after_rollback.configure_rollout(
               {promoted_dir/"rollback.gra",matching,helper,promoted_journal}));
    const auto rollback_start=after_rollback.start();
    assert(rollback_start==StrategyQuoteStartStatusV1::Ready &&
           after_rollback.recovered_promotion_history_proof() &&
           after_rollback.bind_owner() && after_rollback.bind_producer());
    const auto post_rollback=submit(after_rollback,4,108);
    assert(post_rollback.durability==Durability::Recorded &&
           post_rollback.rollout_status==Status::Builtin &&
           !post_rollback.promoted_candidate);
    assert(!after_rollback.stop());
    std::optional<RolloutConfirmationCutV1> next_promotion_cut;
    {
      DurableRolloutPolicyV1 ledger(binding.approval.path,kScope,
          RolloutLedgerOpenModeV1::RecoverExisting,*rollback_cut);
      assert(ledger.status()==RolloutLedgerStatusV1::Ready);
      for (const auto& [generation,stage] :
          {std::pair{5ULL,RolloutStageV1::Shadow},
           std::pair{6ULL,RolloutStageV1::OfflineCanaryVetoOnly},
           std::pair{7ULL,RolloutStageV1::OfflinePromoted}}) {
        assert(ledger.append({generation,generation,stage,{1,3,1},artifact}));
        const auto proposed=ledger.confirmation_cut();
        const auto approval_path=promoted_dir/
            ("next-approval-"+std::to_string(generation)+".gra");
        assert(proposed && DurableRolloutApprovalV1::publish(
            approval_path,*proposed) && ledger.attach_confirmed_cut(*proposed));
        next_promotion_cut=*proposed;
      }
    }
    StrategyQuoteEventLoopV1 recovery_only(promoted_dir/"decision.gqd",kConfig,
        reference_path,Mode::RecoverExisting,cut,2);
    assert(recovery_only.enable_recovered_history(kProofBudget) &&
           recovery_only.enable_fresh_candidates(kProofBudget) &&
           recovery_only.configure_rollout(
               {promoted_dir/"next-approval-7.gra",matching,helper,
                promoted_journal}) &&
           recovery_only.start()==StrategyQuoteStartStatusV1::RecoveryOnly &&
           recovery_only.recovered_history_proof() &&
           recovery_only.recovered_promotion_history_proof() &&
           !recovery_only.bind_owner() && !recovery_only.bind_producer());
    const auto recovered_qd=DurableQuoteDecisionV1::read_recovered_history_prefix(
        promoted_dir/"decision.gqd",kConfig,cut->evidence(),
        *recovery_only.recovered_history_proof());
    const auto recovered_gqp=DurablePluginDecisionV1::read_recovered_history_prefix(
        promoted_journal,binding,
        *recovery_only.recovered_promotion_history_proof());
    assert(recovered_qd && recovered_gqp &&
           read_recovered_route_evidence_v1(
               *recovered_qd,*recovered_gqp,kConfig,3));
    assert(!recovery_only.stop() && next_promotion_cut);
  }
  {
    const auto promoted_dir=dir/"promoted-veto";
    const auto approval=promotion_schedule(promoted_dir,digest);
    const auto gqp=promoted_dir/"plugin.gqp";
    StrategyQuoteEventLoopV1 loop(promoted_dir/"decision.gqd",kConfig,
        reference_path,Mode::CreateNew,cut,2);
    start(loop,{approval,inverted,helper,gqp});
    assert(submit(loop,1,105).durability==Durability::Recorded);
    assert(submit(loop,2,106).durability==Durability::Recorded);
    const auto veto=submit(loop,3,107);
    assert(veto.durability==Durability::Recorded &&
        veto.rollout_status==Status::PromotedRecorded &&
        veto.decision.status==QuoteDecisionStatusV1::NoSignal &&
        !veto.decision.intent && !veto.fresh_candidate &&
        !veto.promoted_candidate);
    assert(!loop.stop());
  }
  {
    const auto promoted_dir=dir/"promoted-no-journal";
    const auto artifact=digest_of(matching);
    const auto approval=promotion_schedule(promoted_dir,artifact);
    StrategyQuoteEventLoopV1 loop(promoted_dir/"decision.gqd",kConfig,
        reference_path,Mode::CreateNew,cut,2);
    start(loop,{approval,matching,helper});
    assert(submit(loop,1,105).durability==Durability::Recorded);
    assert(submit(loop,2,106).durability==Durability::Recorded);
    const auto refused=submit(loop,3,107);
    assert(refused.durability==Durability::Recorded &&
        refused.rollout_status==Status::Unavailable &&
        !refused.fresh_candidate);
    assert(!loop.stop());
  }
  {
    const auto promoted_dir=dir/"promoted-create";
    const auto approval=promotion_schedule(promoted_dir,digest);
    const auto gqp=promoted_dir/"plugin.gqp";
    auto no_builtin_signal=kConfig;
    no_builtin_signal.threshold_ticks=103;
    {
      StrategyQuoteEventLoopV1 loop(promoted_dir/"decision.gqd",
          no_builtin_signal,reference_path,Mode::CreateNew,cut,2);
      start(loop,{approval,inverted,helper,gqp});
      assert(submit(loop,1,105).durability==Durability::Recorded);
      assert(submit(loop,2,106).durability==Durability::Recorded);
      const auto created=submit(loop,3,107);
      assert(created.durability==Durability::Recorded &&
          created.rollout_status==Status::PromotedRecorded &&
          created.decision.status==QuoteDecisionStatusV1::Candidate &&
          created.decision.intent &&
          created.decision.intent->limit_price_ticks==103 &&
          created.promoted_candidate &&
          created.promoted_candidate->raw_record &&
          !created.fresh_candidate);
      const auto raw=strategy_sim::DurableQuoteDecisionV1::read_quote_record_prefix(
          promoted_dir/"decision.gqd",no_builtin_signal,reference_path,
          *created.promoted_candidate->raw_record);
      assert(raw && raw->record_index==3 &&
             raw->record.decision.status==QuoteDecisionStatusV1::NoSignal);
      const auto binding=promotion_binding_for(promoted_dir/"decision.gqd",
          approval,digest);
      const auto pair=read_promoted_candidate_pair_v1(gqp,binding,
          no_builtin_signal,reference_path,created.promoted_candidate->receipt,
          *created.promoted_candidate->raw_record);
      assert(pair && pair->qd_index==3 && pair->intent &&
             pair->intent->intent_id==created.decision.intent->intent_id);
      const auto route_evidence=read_promoted_route_evidence_v1(gqp,binding,
          no_builtin_signal,reference_path,created.promoted_candidate->receipt,
          *created.promoted_candidate->raw_record);
      assert(route_evidence && route_evidence->decision.record_index==3 &&
             route_evidence->promotion_fingerprint);
      assert(!loop.stop());
      DurableQuoteDecisionV1 recovered_raw(promoted_dir/"decision.gqd",
          no_builtin_signal,reference_path,Mode::RecoverExisting,cut,
          {}, {}, {},true);
      assert(recovered_raw.healthy());
      const auto raw_proof=recovered_raw.recovered_history_proof(
          fs::file_size(promoted_dir/"decision.gqd"));
      assert(raw_proof);
      const auto raw_history=DurableQuoteDecisionV1::read_recovered_history_prefix(
          promoted_dir/"decision.gqd",no_builtin_signal,cut->evidence(),
          *raw_proof);
      assert(raw_history && raw_history->decision(2) &&
             raw_history->decision(2)->record.decision.status==
                 QuoteDecisionStatusV1::NoSignal);
      DurablePluginDecisionV1 recovered_plugin(gqp,binding,
          PluginDecisionOpenModeV1::RecoverExisting);
      assert(recovered_plugin.status()==PluginDecisionStatusV1::Ready);
      const auto plugin_proof=recovered_plugin.recovered_history_proof(
          fs::file_size(gqp));
      assert(plugin_proof);
      const auto plugin_history=DurablePluginDecisionV1::read_recovered_history_prefix(
          gqp,binding,*plugin_proof);
      assert(plugin_history && read_recovered_promoted_pair_v1(
          *raw_history,*plugin_history,no_builtin_signal,3));
      const auto historical_route=read_recovered_route_evidence_v1(
          *raw_history,*plugin_history,no_builtin_signal,3);
      assert(historical_route && historical_route->promotion_fingerprint==
          route_evidence->promotion_fingerprint &&
          historical_route->decision.intent.intent_id==
              created.decision.intent->intent_id);
    }
    {
      StrategyQuoteEventLoopV1 recovered(promoted_dir/"decision.gqd",
          no_builtin_signal,reference_path,Mode::RecoverExisting,cut,2);
      assert(recovered.enable_recovered_history(kProofBudget));
      start(recovered,{approval,inverted,helper,gqp});
      assert(recovered.recovered_prefix().size()==3 &&
          !recovered.recovered_prefix()[2].decision.intent);
      const auto raw_proof=recovered.recovered_history_proof();
      const auto plugin_proof=recovered.recovered_promotion_history_proof();
      assert(plugin_proof && plugin_proof->writer_active());
      const auto binding=promotion_binding_for(promoted_dir/"decision.gqd",
          approval,digest);
      const auto raw_history=raw_proof ?
          DurableQuoteDecisionV1::read_recovered_history_prefix(
              promoted_dir/"decision.gqd",no_builtin_signal,cut->evidence(),
              *raw_proof) : std::nullopt;
      const auto plugin_history=plugin_proof ?
          DurablePluginDecisionV1::read_recovered_history_prefix(
              gqp,binding,*plugin_proof) : std::nullopt;
      assert(raw_history && plugin_history &&
             read_recovered_route_evidence_v1(*raw_history,*plugin_history,
                 no_builtin_signal,3));
      const auto replay=submit(recovered,3,250);
      assert(replay.durability==Durability::Replay &&
          replay.rollout_status==Status::PromotedReplay &&
          replay.decision.status==QuoteDecisionStatusV1::ReplayCandidate &&
          replay.decision.intent &&
          !replay.fresh_candidate && !replay.promoted_candidate);
      assert(!recovered.stop());
      assert(!plugin_proof->writer_active() &&
             !recovered.recovered_promotion_history_proof());
      assert(!DurablePluginDecisionV1::read_recovered_history_prefix(
          gqp,binding,*plugin_proof));
    }
  }
  {
    const auto promoted_dir=dir/"promoted-pending";
    const auto artifact=digest_of(matching);
    const auto approval=promotion_schedule(promoted_dir,artifact);
    const auto gqp=promoted_dir/"plugin.gqp";
    {
      StrategyQuoteEventLoopV1 interrupted(promoted_dir/"decision.gqd",kConfig,
          reference_path,Mode::CreateNew,cut,2);
      start(interrupted,{approval,inverted,helper,gqp});
      assert(submit(interrupted,1,105).durability==Durability::Recorded);
      assert(submit(interrupted,2,106).durability==Durability::Recorded);
      const auto pending=submit(interrupted,3,107);
      assert(pending.durability==Durability::Recorded &&
          pending.rollout_status==Status::Unavailable &&
          !pending.fresh_candidate);
      assert(!interrupted.stop());
    }
    {
      StrategyQuoteEventLoopV1 unavailable(promoted_dir/"decision.gqd",kConfig,
          reference_path,Mode::RecoverExisting,cut,2);
      assert(unavailable.enable_fresh_candidates(kProofBudget) &&
          unavailable.configure_rollout({approval,inverted,helper,gqp}) &&
          unavailable.start()==StrategyQuoteStartStatusV1::HistoryOnly);
      assert(!unavailable.stop());
    }
    {
      StrategyQuoteEventLoopV1 recovered(promoted_dir/"decision.gqd",kConfig,
          reference_path,Mode::RecoverExisting,cut,2);
      start(recovered,{approval,matching,helper,gqp});
      assert(recovered.recovered_prefix().size()==3);
      const auto replay=submit(recovered,3,250);
      assert(replay.durability==Durability::Replay &&
          !replay.fresh_candidate);
      assert(!recovered.stop());
    }
  }
  {
    const auto promoted_dir=dir/"promoted-invalid-book";
    const auto approval=promotion_schedule(promoted_dir,digest);
    const auto gqp=promoted_dir/"plugin.gqp";
    StrategyQuoteEventLoopV1 loop(promoted_dir/"decision.gqd",kConfig,
        reference_path,Mode::CreateNew,cut,2);
    start(loop,{approval,inverted,helper,gqp});
    assert(submit(loop,1,105).durability==Durability::Recorded);
    assert(submit(loop,2,106).durability==Durability::Recorded);
    auto bad=kQuote;
    bad.sequence=3;
    bad.exchange_time_ns=102;
    bad.receive_time_ns=103;
    bad.bid_ticks=0;
    const auto invalid=submit_quote(loop,bad,107);
    assert(invalid.decision.status==QuoteDecisionStatusV1::Unavailable &&
        invalid.decision.reason==QuoteDecisionReasonV1::InvalidBook &&
        invalid.rollout_status==Status::NotEvaluated &&
        !invalid.fresh_candidate);
    assert(!loop.stop());
  }
#else
  ArtifactSha256V1 unavailable{};
  unavailable.fill(1);
  verify_unavailable(dir/"no-sha256",inverted,unavailable);
#endif
  fs::remove_all(dir);
}
