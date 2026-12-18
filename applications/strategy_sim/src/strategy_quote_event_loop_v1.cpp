#include <gtrader/strategy_sim/strategy_quote_event_loop_v1.hpp>
#include <gtrader/strategy_sim/quote_message_v1.hpp>
#include <gtrader/strategy_sim/durable_rollout_approval_v1.hpp>
#include <gtrader/strategy_sim/durable_plugin_decision_v1.hpp>
#include <gtrader/strategy_sim/quote_signal_plugin_v1.hpp>
#include <gtrader/strategy_sim/common_quote_signal_plugin_v1.hpp>
#include <gtrader/strategy_sim/common_plugin_rollback_fence_v1.hpp>
#include <gtrader/runtime/journal_file_io_v1.hpp>

#include <fcntl.h>
#include <limits>
#include <map>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace gtrader::strategy_sim {
namespace {
using runtime::QueueStatusV1;
constexpr runtime::PluginCapabilityV1 kCommonQuoteCapability{
    0x51554f54455f5631ULL,0x5349474e414c5f31ULL};

enum class PluginSignal { Unavailable,NoSignal,Signal };

PluginSignal evaluate_signal(QuoteSignalPluginV1* plugin,
    const StrategyIntentConfigV1& config,const NormalizedTopOfBookV1& quote,
    std::uint64_t evaluation_time_ns) {
  if (!plugin) return PluginSignal::Unavailable;
  const auto answer=plugin->evaluate(quote,config,evaluation_time_ns);
  if (!answer.has_value()) return PluginSignal::Unavailable;
  return answer.value() ? PluginSignal::Signal : PluginSignal::NoSignal;
}

StrategyQuoteShadowStatusV1 shadow_comparison(
    PluginSignal signal,bool candidate) noexcept {
  using Status=StrategyQuoteShadowStatusV1;
  if (signal==PluginSignal::Unavailable) return Status::Unavailable;
  return (signal==PluginSignal::Signal)==candidate ? Status::Agreement : Status::Disagreement;
}

StrategyQuoteShadowStatusV1 compare_shadow(
    const StrategyQuoteShadowConfigV1& cohort,QuoteSignalPluginV1* plugin,
    const StrategyIntentConfigV1& config,const NormalizedTopOfBookV1& quote,
    const StrategyQuoteCompletionV1& result) {
  using Status=StrategyQuoteShadowStatusV1;
  const bool recorded_decision=result.durability==StrategyQuoteDurabilityV1::Recorded &&
      (result.decision.status==QuoteDecisionStatusV1::Candidate ||
       result.decision.status==QuoteDecisionStatusV1::NoSignal);
  if (!recorded_decision || quote.sequence<cohort.first_sequence ||
      quote.sequence>cohort.last_sequence ||
      (quote.sequence-cohort.first_sequence)%cohort.every_nth!=0)
    return Status::Skipped;
  const auto signal=evaluate_signal(plugin,config,quote,result.evaluation_time_ns);
  return shadow_comparison(signal,result.decision.intent.has_value());
}

std::optional<PluginDecisionBindingV1> promotion_binding(
    const std::filesystem::path& qd_path,
    const StrategyIntentConfigV1& strategy,
    const StrategyQuoteRolloutConfigV1& rollout,
    const RolloutConfirmationCutV1& approval,
    const ArtifactSha256V1& artifact) {
  const int fd=::open(qd_path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  if (fd<0) return {};
  struct stat info{};
  std::array<std::uint8_t,276> header{};
  const bool ok=::fstat(fd,&info)==0 && S_ISREG(info.st_mode) &&
      runtime::journal_read_exact_v1(fd,0,header.data(),header.size());
  ::close(fd);
  if (!ok) return {};
  const auto& source=strategy.source;
  return PluginDecisionBindingV1{
      {source.tenant,source.feed,source.partition,source.epoch,
          strategy.venue,strategy.instrument},qd_path,
      static_cast<std::uint64_t>(info.st_dev),
      static_cast<std::uint64_t>(info.st_ino),header,rollout.approval_path,
      approval,artifact};
}

std::optional<CommonPluginDecisionHeaderV1> common_promotion_header(
    const std::filesystem::path& qd_path,
    const StrategyIntentConfigV1& strategy,
    std::span<const std::filesystem::path> approval_paths,
    const runtime::PluginApprovalTipV1& selected) {
  if (approval_paths.size()<2) return {};
  CommonPluginDecisionHeaderV1 header;
  if (!common_quote_plugin_digests_v1(strategy,header.scope_digest,
          header.configuration_digest)) return {};
  const auto prior=runtime::DurablePluginApprovalV1::recover(
      approval_paths.first(approval_paths.size()-1),
      header.scope_digest,kCommonQuoteCapability);
  if (!prior) return {};
  header.prior_approval_digest=prior->approval_digest;
  header.selected=selected;
  header.qd_path=qd_path;
  const int fd=::open(qd_path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  if (fd<0) return {};
  struct stat opened{},named{};
  const bool valid=::fstat(fd,&opened)==0 &&
      ::lstat(qd_path.c_str(),&named)==0 &&
      S_ISREG(opened.st_mode) && S_ISREG(named.st_mode) &&
      opened.st_dev==named.st_dev && opened.st_ino==named.st_ino &&
      runtime::journal_read_exact_v1(fd,0,header.qd_header.data(),
          header.qd_header.size());
  ::close(fd);
  if (!valid) return {};
  header.qd_device=static_cast<std::uint64_t>(opened.st_dev);
  header.qd_inode=static_cast<std::uint64_t>(opened.st_ino);
  return header;
}

bool same_common_intent(const contracts::ExecutionIntentV1& left,
    const contracts::ExecutionIntentV1& right) noexcept {
  return left.intent_id==right.intent_id &&
      left.tenant_id==right.tenant_id &&
      left.account_id==right.account_id &&
      left.book_id==right.book_id &&
      left.venue_id==right.venue_id &&
      left.instrument_id==right.instrument_id &&
      left.side==right.side &&
      left.limit_price_ticks==right.limit_price_ticks &&
      left.open_quantity_lots==right.open_quantity_lots &&
      left.risk_admission_token==right.risk_admission_token;
}

bool verify_fenced_common_history(
    const std::filesystem::path& gqp_path,
    const std::filesystem::path& fence_path,
    const CommonPluginDecisionHeaderV1& expected,
    const runtime::PluginApprovalTipV1& rollback,
    const StrategyIntentConfigV1& config,
    const DurableQuoteDecisionV1& journal,
    std::span<const DurableQuoteDecisionRecordV1> recovered) {
  const auto fence=CommonPluginRollbackFenceV1::verify(fence_path,gqp_path,
      expected.selected.approval_digest,rollback.approval_digest,1);
  if (!fence || fence->gqp_bytes>8192+4096*129) return false;
  const int fd=::open(gqp_path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  if (fd<0) return false;
  struct stat opened{},named{};
  const auto identity=[&] {
    return ::fstat(fd,&opened)==0 && ::lstat(gqp_path.c_str(),&named)==0 &&
        S_ISREG(opened.st_mode) && S_ISREG(named.st_mode) &&
        opened.st_dev==named.st_dev && opened.st_ino==named.st_ino &&
        static_cast<std::uint64_t>(opened.st_dev)==fence->gqp_device &&
        static_cast<std::uint64_t>(opened.st_ino)==fence->gqp_inode &&
        opened.st_size>=static_cast<off_t>(fence->gqp_bytes);
  };
  std::vector<std::uint8_t> bytes(static_cast<std::size_t>(fence->gqp_bytes));
  bool valid=identity() && runtime::journal_read_exact_v1(
      fd,0,bytes.data(),bytes.size());
  std::map<std::uint64_t,CommonPluginDecisionOutcomeV1> outcomes;
  std::uint64_t last_index{},last_sequence{};
  for (std::size_t at=0;valid && at<bytes.size();) {
    if (bytes.size()-at<8) { valid=false; break; }
    const auto size=(static_cast<std::uint32_t>(bytes[at+4])<<24U)|
        (static_cast<std::uint32_t>(bytes[at+5])<<16U)|
        (static_cast<std::uint32_t>(bytes[at+6])<<8U)|bytes[at+7];
    if (size<20 || size>bytes.size()-at) { valid=false; break; }
    const auto frame=std::span(bytes).subspan(at,size);
    if (!at) {
      const auto header=decode_common_plugin_header_v1(frame);
      valid=header && *header==expected;
    } else {
      const auto outcome=decode_common_plugin_outcome_v1(frame);
      valid=outcome && outcome->qd_index>last_index &&
          outcome->quote_sequence>last_sequence &&
          outcome->quote_sequence<rollback.manifest.effective_sequence &&
          runtime::plugin_rollout_selects_v1(
              expected.selected.manifest,outcome->quote_sequence);
      if (valid) {
        last_index=outcome->qd_index;
        last_sequence=outcome->quote_sequence;
        outcomes.emplace(outcome->qd_index,*outcome);
      }
    }
    at+=size;
  }
  std::vector<std::uint8_t> rechecked(bytes.size());
  valid=valid && runtime::journal_read_exact_v1(
      fd,0,rechecked.data(),rechecked.size()) &&
      bytes==rechecked && identity();
  ::close(fd);
  if (!valid || !CommonPluginRollbackFenceV1::verify(fence_path,gqp_path,
          expected.selected.approval_digest,rollback.approval_digest,
          bytes.size())) return false;
  std::size_t selected_count{};
  for (std::size_t index=0;index<recovered.size();++index) {
    const auto& record=recovered[index];
    if (record.quote.sequence>=rollback.manifest.effective_sequence ||
        !runtime::plugin_rollout_selects_v1(expected.selected.manifest,
            record.quote.sequence)) continue;
    ++selected_count;
    const auto found=outcomes.find(index+1);
    const auto crc=journal.record_frame_crc(index);
    if (found==outcomes.end() || !crc) return false;
    const auto& saved=found->second;
    const auto derived=derive_promoted_quote_decision_v1(config,
        record.quote,record.decision,saved.signal);
    if (saved.qd_frame_crc!=*crc ||
        saved.quote_sequence!=record.quote.sequence ||
        saved.evaluation_time_ns!=record.evaluation_time_ns ||
        derived.status==QuoteDecisionStatusV1::Unavailable ||
        saved.intent.has_value()!=derived.intent.has_value() ||
        (saved.intent && derived.intent &&
         !same_common_intent(*saved.intent,*derived.intent))) return false;
  }
  return selected_count==outcomes.size();
}

class ApprovedQuoteRollout {
  std::optional<DurableRolloutPolicyV1> ledger_;
  std::shared_ptr<const RolloutConfirmationCutV1> confirmation_;
  std::unique_ptr<QuoteSignalPluginV1> plugin_;
  std::optional<ArtifactSha256V1> artifact_;
public:
  bool open(const StrategyQuoteRolloutConfigV1& config,
            const StrategyIntentConfigV1& strategy) {
    auto observed=DurableRolloutApprovalV1::read(config.approval_path);
    if (!observed) return false;
    const auto& source=strategy.source;
    ledger_.emplace(observed->path,RolloutScopeV1{source.tenant,source.feed,
        source.partition,source.epoch,strategy.venue,strategy.instrument},
        RolloutLedgerOpenModeV1::RecoverExisting,observed);
    if (ledger_->status()!=RolloutLedgerStatusV1::Ready) return false;
    confirmation_=std::make_shared<const RolloutConfirmationCutV1>(std::move(*observed));
    return true;
  }

  const auto& confirmation() const noexcept { return confirmation_; }

  std::optional<RolloutPolicyV1> policy_for(std::uint64_t sequence) const {
    return ledger_ ? ledger_->policy_for(sequence) : std::nullopt;
  }

  bool allows_candidate(const StrategyQuoteRolloutConfigV1& config,
      const StrategyIntentConfigV1& strategy,const NormalizedTopOfBookV1& quote,
      StrategyQuoteCompletionV1& result,DurablePluginDecisionV1* promotion,
      std::uint64_t qd_index,std::optional<std::uint32_t> qd_crc,
      std::size_t promotion_budget) {
    using Status=StrategyQuoteRolloutStatusV1;
    if (result.durability==StrategyQuoteDurabilityV1::Replay && promotion) {
      const auto replay_policy=ledger_->policy_for(quote.sequence);
      if (replay_policy && replay_policy->stage==RolloutStageV1::OfflinePromoted &&
          cohort_selects(*replay_policy,quote.sequence)) {
        const auto saved=promotion->record(quote.sequence);
        if (!saved || saved->rollout_generation!=replay_policy->generation ||
            saved->quote_sequence!=quote.sequence ||
            saved->evaluation_time_ns!=result.evaluation_time_ns) {
          result.rollout_status=Status::Unavailable;
          result.decision={QuoteDecisionStatusV1::Unavailable,
              QuoteDecisionReasonV1::JournalUnavailable,{}};
          return false;
        }
        result.rollout_generation=saved->rollout_generation;
        result.rollout_status=Status::PromotedReplay;
        result.decision={saved->signal ? QuoteDecisionStatusV1::ReplayCandidate :
            QuoteDecisionStatusV1::ReplayNoSignal,
            QuoteDecisionReasonV1::None,saved->intent};
      }
      return false;
    }
    if (result.durability!=StrategyQuoteDurabilityV1::Recorded ||
        (result.decision.status!=QuoteDecisionStatusV1::Candidate &&
         result.decision.status!=QuoteDecisionStatusV1::NoSignal))
      return false;
    const auto policy=ledger_->policy_for(quote.sequence);
    if (!policy) {
      result.rollout_status=Status::Unavailable;
      return false;
    }
    result.rollout_generation=policy->generation;
    if (policy->stage==RolloutStageV1::OfflinePromoted) {
      if (!cohort_selects(*policy,quote.sequence)) {
        result.rollout_status=Status::Builtin;
        return result.decision.intent.has_value();
      }
      if (!promotion || !qd_crc || !qd_index) {
        result.rollout_status=Status::Unavailable;
        return false;
      }
      const auto& digest=policy->expected_artifact_sha256;
      if (!plugin_ || artifact_!=digest) {
        plugin_=QuoteSignalPluginV1::load(config.trusted_plugin_path,
            config.trusted_helper_path,{true,digest});
        artifact_=digest;
      }
      const auto selected=evaluate_signal(plugin_.get(),strategy,quote,
          result.evaluation_time_ns);
      if (selected==PluginSignal::Unavailable ||
          ledger_->policy_for(quote.sequence)!=policy) {
        result.rollout_status=Status::Unavailable;
        return false;
      }
      auto derived=derive_promoted_quote_decision_v1(strategy,quote,
          result.decision,selected==PluginSignal::Signal);
      if (derived.status==QuoteDecisionStatusV1::Unavailable) {
        result.rollout_status=Status::Unavailable;
        return false;
      }
      const PluginDecisionOutcomeV1 outcome{qd_index,*qd_crc,quote.sequence,
          result.evaluation_time_ns,policy->generation,
          selected==PluginSignal::Signal,derived.intent};
      if (promotion->append(outcome)!=PluginDecisionAppendV1::Applied) {
        result.rollout_status=Status::Unavailable;
        return false;
      }
      if (derived.intent && promotion_budget) {
        auto receipt=promotion->mint_candidate_receipt(qd_index,
            promotion_budget);
        if (!receipt) {
          result.rollout_status=Status::Unavailable;
          return false;
        }
        result.promoted_candidate.emplace(
            StrategyPromotedCandidateV1{qd_index,std::move(*receipt),{}});
      }
      result.decision=std::move(derived);
      result.rollout_status=Status::PromotedRecorded;
      // A separate downstream proof is required before fresh routing.
      return false;
    }
    const bool candidate=result.decision.intent.has_value();
    const bool shadow=policy->stage==RolloutStageV1::Shadow;
    if (!cohort_selects(*policy,quote.sequence) || (!candidate && !shadow)) {
      result.rollout_status=Status::Builtin;
      return candidate;
    }
    const auto& digest=policy->expected_artifact_sha256;
    if (!plugin_ || artifact_!=digest) {
      plugin_=QuoteSignalPluginV1::load(config.trusted_plugin_path,
          config.trusted_helper_path,{true,digest});
      artifact_=digest;
    }
    const auto selected=evaluate_signal(
        plugin_.get(),strategy,quote,result.evaluation_time_ns);
    if (ledger_->policy_for(quote.sequence)!=policy) {
      result.rollout_status=Status::Unavailable;
      return false;
    }
    if (shadow) {
      result.rollout_status=Status::Shadow;
      result.shadow_status=shadow_comparison(selected,candidate);
      return candidate;
    }
    if (selected==PluginSignal::Unavailable) {
      result.rollout_status=Status::Unavailable;
      return false;
    }
    const bool allowed=selected==PluginSignal::Signal;
    result.rollout_status=allowed ? Status::CanaryAllowed : Status::CanaryVetoed;
    return allowed;
  }
};

StrategyQuoteCompletionV1 decide(DurableQuoteDecisionV1& journal,
    std::uint64_t submission_id,const NormalizedTopOfBookV1& quote,
    std::uint64_t evaluation_time_ns) {
  const auto start=std::chrono::steady_clock::now();
  const auto before=journal.size();
  StrategyQuoteCompletionV1 result{submission_id,quote.sequence,
      evaluation_time_ns,journal.evaluate(quote,evaluation_time_ns)};
  const bool replay=result.decision.status==QuoteDecisionStatusV1::ReplayCandidate ||
      result.decision.status==QuoteDecisionStatusV1::ReplayNoSignal;
  if (replay && quote.sequence>0 && quote.sequence<=before) {
    const auto saved=journal.record(static_cast<std::size_t>(quote.sequence-1));
    const auto original=result.decision.intent ? QuoteDecisionStatusV1::Candidate
                                              : QuoteDecisionStatusV1::NoSignal;
    if (saved && saved->quote==quote && saved->decision.status==original) {
      result.evaluation_time_ns=saved->evaluation_time_ns;
      result.durability=StrategyQuoteDurabilityV1::Replay;
    }
  } else if (!replay && journal.size()==before+1) {
    const auto saved=journal.record(before);
    if (saved && saved->quote==quote &&
        saved->evaluation_time_ns==evaluation_time_ns &&
        saved->decision.status==result.decision.status &&
        saved->decision.reason==result.decision.reason) {
      result.durability=StrategyQuoteDurabilityV1::Recorded;
    }
  }
  if (result.durability==StrategyQuoteDurabilityV1::Unresolved &&
      result.decision.status!=QuoteDecisionStatusV1::Unavailable) {
    result.decision={QuoteDecisionStatusV1::Unavailable,
        QuoteDecisionReasonV1::JournalUnavailable,{}};
  }
  result.worker_elapsed=std::chrono::steady_clock::now()-start;
  return result;
}

bool apply_common_plugin(const StrategyIntentConfigV1& config,
    const runtime::PluginApprovalTipV1& tip,
    CommonQuoteSignalPluginV1* plugin,
    DurableCommonPluginDecisionV1* decisions,
    DurableQuoteDecisionV1& qd,
    const NormalizedTopOfBookV1& quote,
    std::uint64_t qd_index,std::size_t proof_budget,
    StrategyQuoteCompletionV1& result) {
  using Stage=runtime::PluginRolloutStageV1;
  using Status=StrategyCommonPluginStatusV1;
  const auto stage=tip.manifest.stage;
  const bool candidate=result.decision.intent.has_value();
  if (result.durability==StrategyQuoteDurabilityV1::Replay) {
    if (stage==Stage::PromotionCandidate &&
        runtime::plugin_rollout_selects_v1(tip.manifest,quote.sequence)) {
      const auto saved=decisions ? decisions->record(quote.sequence) :
          std::optional<CommonPluginDecisionOutcomeV1>{};
      if (!saved || saved->quote_sequence!=quote.sequence ||
          saved->evaluation_time_ns!=result.evaluation_time_ns) {
        result.common_status=Status::Unresolved;
        result.decision={QuoteDecisionStatusV1::Unavailable,
            QuoteDecisionReasonV1::JournalUnavailable,{}};
      } else {
        result.common_status=Status::PromotionReplay;
        result.decision={saved->signal ?
            QuoteDecisionStatusV1::ReplayCandidate :
            QuoteDecisionStatusV1::ReplayNoSignal,
            QuoteDecisionReasonV1::None,saved->intent};
      }
    } else if (stage==Stage::Rollback) {
      result.common_status=Status::Rollback;
      // Historical promoted routes require the GQF2 cut at Ready/Claim.
      return false;
    } else result.common_status=Status::Builtin;
    return false;
  }
  if (result.durability!=StrategyQuoteDurabilityV1::Recorded ||
      (result.decision.status!=QuoteDecisionStatusV1::Candidate &&
       result.decision.status!=QuoteDecisionStatusV1::NoSignal))
    return false;
  if (stage==Stage::Rollback) {
    result.common_status=Status::Rollback;
    if (quote.sequence>=tip.manifest.effective_sequence) return candidate;
    result.common_status=Status::Unresolved;
    result.durability=StrategyQuoteDurabilityV1::Unresolved;
    result.decision={QuoteDecisionStatusV1::Unavailable,
        QuoteDecisionReasonV1::JournalUnavailable,{}};
    return false;
  }
  if (!runtime::plugin_rollout_selects_v1(tip.manifest,quote.sequence)) {
    result.common_status=Status::Builtin;
    return candidate;
  }
  const auto evidence=plugin ? plugin->evaluate_approved_with_evidence(
      quote,config,result.evaluation_time_ns) :
      std::optional<CommonQuoteSignalEvidenceV1>{};
  if (stage==Stage::Shadow) {
    result.common_status=!evidence ? Status::Unavailable :
        evidence->signal_value()==candidate ?
            Status::ShadowAgreement : Status::ShadowDisagreement;
    return candidate;
  }
  if (stage==Stage::CanaryVetoOnly) {
    result.common_status=!evidence ? Status::Unavailable :
        evidence->signal_value() ? Status::CanaryAllowed :
            Status::CanaryVetoed;
    return candidate && evidence && evidence->signal_value();
  }
  if (stage!=Stage::PromotionCandidate || !decisions || !evidence ||
      !qd_index || !proof_budget) {
    result.common_status=Status::Unresolved;
    result.durability=StrategyQuoteDurabilityV1::Unresolved;
    result.decision={QuoteDecisionStatusV1::Unavailable,
        QuoteDecisionReasonV1::JournalUnavailable,{}};
    return false;
  }
  const auto raw=qd.trusted_quote_record_receipt(
      static_cast<std::size_t>(qd_index-1),proof_budget);
  if (!raw || decisions->append(*raw,*evidence)!=
          CommonPluginDecisionAppendV1::Applied) {
    result.common_status=Status::Unresolved;
    result.durability=StrategyQuoteDurabilityV1::Unresolved;
    result.decision={QuoteDecisionStatusV1::Unavailable,
        QuoteDecisionReasonV1::JournalUnavailable,{}};
    return false;
  }
  const auto derived=derive_promoted_quote_decision_v1(config,quote,
      result.decision,evidence->signal_value());
  if (derived.status!=QuoteDecisionStatusV1::Candidate &&
      derived.status!=QuoteDecisionStatusV1::NoSignal) {
    result.common_status=Status::Unresolved;
    result.durability=StrategyQuoteDurabilityV1::Unresolved;
    result.decision={QuoteDecisionStatusV1::Unavailable,
        QuoteDecisionReasonV1::JournalUnavailable,{}};
    return false;
  }
  if (derived.intent) {
    auto receipt=decisions->mint_candidate_receipt(qd_index,proof_budget);
    if (!receipt) {
      result.common_status=Status::Unresolved;
      result.durability=StrategyQuoteDurabilityV1::Unresolved;
      result.decision={QuoteDecisionStatusV1::Unavailable,
          QuoteDecisionReasonV1::JournalUnavailable,{}};
      return false;
    }
    result.common_candidate.emplace(StrategyCommonPluginCandidateV1{
        qd_index,std::move(*receipt),*raw});
  }
  result.decision=derived;
  result.common_status=Status::PromotionRecorded;
  // A GQP2 receipt is a candidate only; the GRC2 gate grants route authority.
  return false;
}
}

StrategyQuoteEventLoopV1::StrategyQuoteEventLoopV1(
    std::filesystem::path path,StrategyIntentConfigV1 config,
    std::filesystem::path reference_path,DecisionJournalOpenModeV1 mode,
    std::optional<market_reference::TrustedMarketReferenceCutV1> cut,
    std::size_t capacity,std::function<int(int)> sync,
    std::optional<StrategyQuoteShadowConfigV1> shadow)
    :path_(std::move(path)),reference_path_(std::move(reference_path)),
     config_(config),mode_(mode),cut_(std::move(cut)),sync_(std::move(sync)),
     shadow_(std::move(shadow)),
     input_(capacity),requests_(1),results_(1),
     executor_(config.source.tenant,config.source.partition,config.source.feed,
               1,capacity),
     completions_{{{this,poll,drained}}},
     loop_(executor_,{this,prepare,commit},completions_) {}

StrategyQuoteEventLoopV1::~StrategyQuoteEventLoopV1() { (void)stop(); }

bool StrategyQuoteEventLoopV1::enable_fresh_candidates(
    std::size_t max_prefix_bytes) noexcept {
  if (!max_prefix_bytes ||
      startup_.load(std::memory_order_acquire)!=StrategyQuoteStartStatusV1::NotStarted ||
      stop_requested_.load(std::memory_order_acquire))
    return false;
  max_candidate_prefix_bytes_=max_prefix_bytes;
  return true;
}

bool StrategyQuoteEventLoopV1::configure_rollout(StrategyQuoteRolloutConfigV1 config) {
  if (shadow_ || common_rollout_ ||
      startup_.load(std::memory_order_acquire)!=StrategyQuoteStartStatusV1::NotStarted ||
      stop_requested_.load(std::memory_order_acquire) ||
      !config.approval_path.is_absolute() || !config.trusted_plugin_path.is_absolute() ||
      !config.trusted_helper_path.is_absolute() ||
      (!config.promotion_journal_path.empty() &&
       !config.promotion_journal_path.is_absolute())) return false;
  rollout_=std::move(config);
  return true;
}

bool StrategyQuoteEventLoopV1::configure_common_plugin(
    StrategyCommonPluginRolloutConfigV1 config) {
  if (shadow_ || rollout_ || common_rollout_ ||
      startup_.load(std::memory_order_acquire)!=
          StrategyQuoteStartStatusV1::NotStarted ||
      stop_requested_.load(std::memory_order_acquire) ||
      config.approval_paths.empty() ||
      !config.module_path.is_absolute() ||
      !config.helper_path.is_absolute() ||
      !config.gqp_path.is_absolute() ||
      (!config.rollback_fence_path.empty() &&
       !config.rollback_fence_path.is_absolute())) return false;
  for (const auto& path:config.approval_paths)
    if (!path.is_absolute()) return false;
  common_rollout_=std::move(config);
  return true;
}

bool StrategyQuoteEventLoopV1::enable_recovered_history(
    std::size_t max_prefix_bytes) noexcept {
  if (!max_prefix_bytes || mode_!=DecisionJournalOpenModeV1::RecoverExisting ||
      sync_ || stop_requested_.load(std::memory_order_acquire) ||
      startup_.load(std::memory_order_acquire)!=StrategyQuoteStartStatusV1::NotStarted)
    return false;
  max_recovered_prefix_bytes_=max_prefix_bytes;
  return true;
}

std::optional<RecoveredQuoteHistoryProofV1>
StrategyQuoteEventLoopV1::recovered_history_proof() const noexcept {
  const auto status=startup_.load(std::memory_order_acquire);
  if ((status!=StrategyQuoteStartStatusV1::Ready &&
       status!=StrategyQuoteStartStatusV1::RecoveryOnly) ||
      !recovered_history_ || !recovered_history_->writer_active())
    return std::nullopt;
  return recovered_history_;
}

std::optional<RecoveredPluginDecisionHistoryProofV1>
StrategyQuoteEventLoopV1::recovered_promotion_history_proof() const noexcept {
  const auto status=startup_.load(std::memory_order_acquire);
  if ((status!=StrategyQuoteStartStatusV1::Ready &&
       status!=StrategyQuoteStartStatusV1::RecoveryOnly) ||
      !promotion_history_ || !promotion_history_->writer_active())
    return std::nullopt;
  return promotion_history_;
}

std::optional<RecoveredCommonPluginDecisionHistoryProofV1>
StrategyQuoteEventLoopV1::recovered_common_history_proof() const noexcept {
  const auto status=startup_.load(std::memory_order_acquire);
  if ((status!=StrategyQuoteStartStatusV1::Ready &&
       status!=StrategyQuoteStartStatusV1::RecoveryOnly) ||
      !common_history_ || !common_history_->writer_active())
    return std::nullopt;
  return common_history_;
}

StrategyQuoteStartStatusV1 StrategyQuoteEventLoopV1::start() {
  using Status=StrategyQuoteStartStatusV1;
  if (stop_requested_.load(std::memory_order_acquire))
    return Status::Unavailable;
  auto status=startup_.load(std::memory_order_acquire);
  if (status!=Status::NotStarted) return status;
  if (!executor_.healthy() || !input_.valid() ||
      ((rollout_ || common_rollout_) && !max_candidate_prefix_bytes_))
    return Status::InvalidConfig;
  if (shadow_ && (!shadow_->first_sequence || !shadow_->every_nth ||
                  shadow_->last_sequence<shadow_->first_sequence))
    return Status::InvalidConfig;
  startup_.store(Status::Starting,std::memory_order_relaxed);
  try {
    worker_=std::thread(&StrategyQuoteEventLoopV1::run_worker,this);
  } catch (...) {
    startup_.store(Status::Unavailable,std::memory_order_release);
    return Status::Unavailable;
  }
  startup_.wait(Status::Starting,std::memory_order_acquire);
  return startup_.load(std::memory_order_acquire);
}

bool StrategyQuoteEventLoopV1::bind_producer() noexcept {
  if (!accepting_.load(std::memory_order_acquire) ||
      !executor_.bind_producer() || input_.bind_producer()!=QueueStatusV1::Ok)
    return false;
  producer_=std::this_thread::get_id();
  return true;
}

bool StrategyQuoteEventLoopV1::bind_owner() noexcept {
  if (!accepting_.load(std::memory_order_acquire) || !loop_.bind_owner() ||
      input_.bind_consumer()!=QueueStatusV1::Ok ||
      requests_.bind_producer()!=QueueStatusV1::Ok ||
      results_.bind_consumer()!=QueueStatusV1::Ok)
    return false;
  owner_=std::this_thread::get_id();
  return true;
}

runtime::PartitionSchedulerStatusV1 StrategyQuoteEventLoopV1::register_with(
    runtime::InMemoryPartitionSchedulerV1& scheduler) noexcept {
  using Status=runtime::PartitionSchedulerStatusV1;
  if (!accepting_.load(std::memory_order_acquire) || owner_==std::thread::id{})
    return Status::InvalidLoop;
  if (owner_!=std::this_thread::get_id()) return Status::WrongThread;
  return scheduler.register_loop(loop_);
}

runtime::TradingApplicationStatusV1 StrategyQuoteEventLoopV1::register_with(
    runtime::TradingApplicationHostV1& host,
    StrategyQuoteHostCallbacksV1 callbacks) noexcept {
  using Status=runtime::TradingApplicationStatusV1;
  if (hosted_.producer_quiesced || !callbacks.producer_quiesced ||
      !callbacks.report_stop) return Status::InvalidPartition;
  const auto status=host.add(loop_,{this,
      [](void* context) noexcept {
        auto& self=*static_cast<StrategyQuoteEventLoopV1*>(context);
        return self.start()==StrategyQuoteStartStatusV1::Ready && self.bind_owner();
      },
      [](void* context) noexcept {
        const auto& callbacks=static_cast<StrategyQuoteEventLoopV1*>(context)->hosted_;
        return callbacks.producer_quiesced(callbacks.context);
      },
      [](void* context,runtime::TradingApplicationExitV1 exit) noexcept {
        auto& self=*static_cast<StrategyQuoteEventLoopV1*>(context);
        const auto unresolved=self.stop();
        const auto& callbacks=self.hosted_;
        callbacks.report_stop(callbacks.context,exit,unresolved);
      }});
  if (status==Status::Ok) hosted_=callbacks;
  return status;
}

runtime::PartitionSubmitStatusV1 StrategyQuoteEventLoopV1::try_submit(
    const NormalizedTopOfBookV1& quote,std::uint64_t evaluation_time_ns) noexcept {
  using Status=runtime::PartitionSubmitStatusV1;
  if (!accepting_.load(std::memory_order_acquire)) return Status::Faulted;
  if (producer_!=std::this_thread::get_id()) return Status::WrongThread;
  if (executor_.submissions_closed()) return Status::Closed;
  if (accepted_==std::numeric_limits<std::uint64_t>::max())
    return Status::SequenceExhausted;
  const auto id=accepted_+1;
  const auto reserved=input_.try_reserve(Request{id,quote,evaluation_time_ns});
  if (reserved==QueueStatusV1::Full) return Status::Backpressure;
  if (reserved==QueueStatusV1::SequenceExhausted) return Status::SequenceExhausted;
  if (reserved!=QueueStatusV1::Ok) {
    fault();
    return Status::Faulted;
  }
  const auto& source=config_.source;
  const auto status=executor_.try_submit({id,source.tenant,source.partition,
                                         source.feed,id});
  if (status!=Status::Accepted) {
    if (input_.abort_reserved()!=QueueStatusV1::Ok) fault();
    return status;
  }
  accepted_=id;
  if (input_.publish_reserved()!=QueueStatusV1::Ok) fault();
  return Status::Accepted;
}

runtime::PartitionSubmitStatusV1 StrategyQuoteEventLoopV1::try_submit_message(
    const runtime::RuntimeMessageViewV1& message) noexcept {
  using Status=runtime::PartitionSubmitStatusV1;
  const auto decoded=decode_quote_message_v1(message);
  if (!decoded) return Status::InvalidEnvelope;
  const auto& source=decoded->quote.source;
  if (source.tenant!=config_.source.tenant) return Status::WrongTenant;
  if (source.partition!=config_.source.partition) return Status::WrongPartition;
  if (source.feed!=config_.source.feed || source.epoch!=config_.source.epoch)
    return Status::WrongProducer;
  return try_submit(decoded->quote,decoded->evaluation_time_ns);
}

runtime::EventLoopTickResultV1 StrategyQuoteEventLoopV1::tick() noexcept {
  if (stop_requested_.load(std::memory_order_acquire))
    return {runtime::EventLoopTickStatusV1::Faulted};
  const auto result=loop_.tick();
  if (result.status==runtime::EventLoopTickStatusV1::Faulted) fault();
  return result;
}

std::optional<StrategyQuoteCompletionV1>
StrategyQuoteEventLoopV1::try_take() noexcept {
  if (owner_!=std::this_thread::get_id() ||
      stop_requested_.load(std::memory_order_acquire)) return {};
  auto result=std::exchange(output_,std::nullopt);
  if (result) {
    if (result->durability==StrategyQuoteDurabilityV1::Unresolved) fault();
    else observed_=result->submission_id;
  }
  return result;
}

bool StrategyQuoteEventLoopV1::completion_backpressured() noexcept {
  return owner_==std::this_thread::get_id() && output_ &&
      !stop_requested_.load(std::memory_order_acquire) &&
      results_.front().status==QueueStatusV1::Ok;
}

std::optional<StrategyQuoteUnresolvedV1> StrategyQuoteEventLoopV1::stop() {
  accepting_.store(false,std::memory_order_release);
  stop_requested_.store(true,std::memory_order_release);
  if (worker_.joinable()) worker_.join();
  if (observed_==accepted_) return {};
  return StrategyQuoteUnresolvedV1{observed_+1,accepted_};
}

void StrategyQuoteEventLoopV1::fault() noexcept {
  accepting_.store(false,std::memory_order_release);
  faulted_.store(true,std::memory_order_release);
}

runtime::PartitionPrepareStatusV2 StrategyQuoteEventLoopV1::prepare(
    void* context,const runtime::EventEnvelopeV1& event) noexcept {
  using Status=runtime::PartitionPrepareStatusV2;
  auto& self=*static_cast<StrategyQuoteEventLoopV1*>(context);
  if (self.stop_requested_.load(std::memory_order_acquire) ||
      self.faulted_.load(std::memory_order_acquire)) return Status::Fatal;
  if (self.in_flight_ || !self.accepting_.load(std::memory_order_acquire))
    return Status::RetryLater;
  const auto pending=self.input_.front();
  if (pending.status==QueueStatusV1::Empty) return Status::RetryLater;
  if (pending.status!=QueueStatusV1::Ok || pending.value->id!=event.event_id) {
    self.fault();
    return Status::Fatal;
  }
  const auto reserved=self.requests_.try_reserve(*pending.value);
  if (reserved==QueueStatusV1::Ok) return Status::Ready;
  if (reserved==QueueStatusV1::Full) return Status::RetryLater;
  self.fault();
  return Status::Fatal;
}

void StrategyQuoteEventLoopV1::commit(
    void* context,const runtime::EventEnvelopeV1& event) noexcept {
  auto& self=*static_cast<StrategyQuoteEventLoopV1*>(context);
  self.in_flight_=event.event_id;
  if (self.input_.try_take().status!=QueueStatusV1::Ok ||
      self.requests_.publish_reserved()!=QueueStatusV1::Ok) self.fault();
}

runtime::CompletionPollStatusV1 StrategyQuoteEventLoopV1::poll(
    void* context) noexcept {
  using Status=runtime::CompletionPollStatusV1;
  auto& self=*static_cast<StrategyQuoteEventLoopV1*>(context);
  if (self.stop_requested_.load(std::memory_order_acquire) ||
      self.faulted_.load(std::memory_order_acquire)) return Status::Fatal;
  const auto result=self.results_.front();
  if (result.status==QueueStatusV1::Empty) return Status::Empty;
  if (result.status!=QueueStatusV1::Ok ||
      result.value->submission_id!=self.in_flight_) {
    self.fault();
    return Status::Fatal;
  }
  if (self.output_) return Status::RetryLater;
  self.output_.emplace(*result.value);
  if (self.results_.discard_front()!=QueueStatusV1::Ok) {
    self.output_.reset();
    self.fault();
    return Status::Fatal;
  }
  self.in_flight_=0;
  return Status::Consumed;
}

bool StrategyQuoteEventLoopV1::drained(void* context) noexcept {
  const auto& self=*static_cast<StrategyQuoteEventLoopV1*>(context);
  return !self.faulted_.load(std::memory_order_acquire) &&
      self.in_flight_==0 && !self.output_;
}

void StrategyQuoteEventLoopV1::run_worker() noexcept {
  using Status=StrategyQuoteStartStatusV1;
  const auto signal=[this](Status status) {
    startup_.store(status,std::memory_order_release);
    startup_.notify_one();
  };
  try {
    ApprovedQuoteRollout rollout;
    if (rollout_ && !rollout.open(*rollout_,config_)) {
      signal(Status::Unavailable);
      return;
    }
    DurableQuoteDecisionV1 journal(path_,config_,reference_path_,mode_,
        mode_==DecisionJournalOpenModeV1::CreateNew ? cut_ : std::nullopt,
        sync_,{},{},rollout_.has_value());
    if (!journal.healthy()) {
      signal(Status::Unavailable);
      return;
    }
    auto prefix=journal.verified_prefix();
    if (!prefix) {
      signal(Status::Unavailable);
      return;
    }
    recovered_=std::move(*prefix);
    if (journal.requires_rollout()!=rollout_.has_value()) {
      signal(Status::HistoryOnly);
      return;
    }
    if ((!recovered_.empty() &&
         recovered_.back().decision.status==QuoteDecisionStatusV1::Unavailable) ||
        !cut_ || !journal.attach_current_cut(*cut_)) {
      signal(Status::HistoryOnly);
      return;
    }
    std::unique_ptr<DurablePluginDecisionV1> promotion;
    bool recovery_only=false;
    if (rollout_ && !rollout_->promotion_journal_path.empty()) {
      const auto latest=rollout.policy_for(
          std::numeric_limits<std::uint64_t>::max());
      if (!latest || !rollout.confirmation()) {
        signal(Status::Unavailable); return;
      }
      const PluginDecisionRecoveryApprovalV1 current{
          rollout_->approval_path,*rollout.confirmation()};
      const auto historical_binding=
          mode_==DecisionJournalOpenModeV1::RecoverExisting ?
          DurablePluginDecisionV1::recover_historical_binding(
              rollout_->promotion_journal_path,
              {config_.source.tenant,config_.source.feed,
               config_.source.partition,config_.source.epoch,
               config_.venue,config_.instrument},path_,current) :
          std::nullopt;
      const bool historical=historical_binding &&
          historical_binding->approval!=current.cut;
      if (latest->stage!=RolloutStageV1::OfflinePromoted && !historical) {
        signal(Status::Unavailable); return;
      }
      recovery_only=historical &&
          latest->stage==RolloutStageV1::OfflinePromoted;
      const auto binding=historical ?
          historical_binding :
          promotion_binding(path_,config_,*rollout_,
              *rollout.confirmation(),latest->expected_artifact_sha256);
      if (!binding) { signal(Status::Unavailable); return; }
      promotion=std::make_unique<DurablePluginDecisionV1>(
          rollout_->promotion_journal_path,*binding,
          mode_==DecisionJournalOpenModeV1::CreateNew ?
              PluginDecisionOpenModeV1::CreateNew :
              PluginDecisionOpenModeV1::RecoverExisting,
          historical ? std::optional(current) : std::nullopt);
      if (promotion->status()!=PluginDecisionStatusV1::Ready) {
        signal(Status::Unavailable); return;
      }
      for (std::size_t index=0;index<recovered_.size();++index) {
        const auto& record=recovered_[index];
        const auto policy=rollout.policy_for(record.quote.sequence);
        if (policy && policy->stage==RolloutStageV1::OfflinePromoted &&
            cohort_selects(*policy,record.quote.sequence) &&
            !promotion->record(index+1)) {
          const auto crc=journal.record_frame_crc(index);
          StrategyQuoteCompletionV1 pending{};
          pending.quote_sequence=record.quote.sequence;
          pending.evaluation_time_ns=record.evaluation_time_ns;
          pending.decision=record.decision;
          pending.durability=StrategyQuoteDurabilityV1::Recorded;
          if (!crc || !rollout_ ||
              rollout.allows_candidate(*rollout_,config_,record.quote,
                  pending,promotion.get(),index+1,crc,0) ||
              pending.rollout_status!=
                  StrategyQuoteRolloutStatusV1::PromotedRecorded) {
            signal(Status::HistoryOnly); return;
          }
        }
      }
    }
    std::optional<runtime::PluginApprovalTipV1> common_tip;
    std::unique_ptr<CommonQuoteSignalPluginV1> common_plugin;
    std::unique_ptr<DurableCommonPluginDecisionV1> common_decisions;
    bool common_recovered=false;
    if (common_rollout_) {
      std::array<std::uint8_t,32> scope{},configuration{};
      if (!common_quote_plugin_digests_v1(config_,scope,configuration)) {
        signal(Status::Unavailable); return;
      }
      common_tip=runtime::DurablePluginApprovalV1::recover(
          common_rollout_->approval_paths,scope,kCommonQuoteCapability);
      if (!common_tip ||
          common_tip->manifest.configuration_digest!=configuration ||
          common_tip->manifest.last_sequence>config_.max_sequence) {
        signal(Status::Unavailable); return;
      }
      const auto stage=common_tip->manifest.stage;
      if (stage!=runtime::PluginRolloutStageV1::Rollback) {
        common_plugin=CommonQuoteSignalPluginV1::load_approved(
            common_rollout_->module_path,common_rollout_->helper_path,
            common_rollout_->approval_paths,config_);
        if (!common_plugin) { signal(Status::Unavailable); return; }
      }
      if (stage==runtime::PluginRolloutStageV1::Rollback) {
        const auto& paths=common_rollout_->approval_paths;
        if (paths.size()<2) { signal(Status::Unavailable); return; }
        const auto prior=runtime::DurablePluginApprovalV1::recover(
            std::span(paths.data(),paths.size()-1),scope,
            kCommonQuoteCapability);
        if (!prior) { signal(Status::Unavailable); return; }
        if (prior->manifest.stage==
            runtime::PluginRolloutStageV1::PromotionCandidate) {
          const auto historical=common_promotion_header(path_,config_,
              std::span(paths.data(),paths.size()-1),*prior);
          if (common_rollout_->rollback_fence_path.empty() || !historical ||
              !verify_fenced_common_history(common_rollout_->gqp_path,
                  common_rollout_->rollback_fence_path,*historical,
                  *common_tip,config_,journal,recovered_)) {
            signal(Status::HistoryOnly); return;
          }
        }
      }
      if (stage==runtime::PluginRolloutStageV1::PromotionCandidate) {
        const auto header=common_promotion_header(path_,config_,
            common_rollout_->approval_paths,*common_tip);
        if (!header) { signal(Status::Unavailable); return; }
        bool selected_history=false;
        for (const auto& record:recovered_)
          selected_history=selected_history ||
              runtime::plugin_rollout_selects_v1(common_tip->manifest,
                  record.quote.sequence);
        struct stat existing{};
        const bool has_file=::lstat(common_rollout_->gqp_path.c_str(),
            &existing)==0;
        common_recovered=has_file;
        if (!has_file && selected_history) {
          signal(Status::HistoryOnly); return;
        }
        common_decisions=std::make_unique<DurableCommonPluginDecisionV1>(
            common_rollout_->gqp_path,*header,config_,reference_path_,
            common_rollout_->approval_paths,
            has_file ? CommonPluginDecisionOpenModeV1::RecoverExisting :
                CommonPluginDecisionOpenModeV1::CreateNew);
        if (common_decisions->status()!=CommonPluginDecisionStatusV1::Ready) {
          signal(Status::Unavailable); return;
        }
        for (std::size_t index=0;index<recovered_.size();++index) {
          const auto& record=recovered_[index];
          if (!runtime::plugin_rollout_selects_v1(common_tip->manifest,
                  record.quote.sequence)) continue;
          const auto saved=common_decisions->record(index+1);
          const auto crc=journal.record_frame_crc(index);
          const auto derived=saved ? derive_promoted_quote_decision_v1(
              config_,record.quote,record.decision,saved->signal) :
              QuoteDecisionV1{};
          if (!saved || !crc || saved->qd_index!=index+1 ||
              saved->qd_frame_crc!=*crc ||
              saved->quote_sequence!=record.quote.sequence ||
              saved->evaluation_time_ns!=record.evaluation_time_ns ||
              derived.status==QuoteDecisionStatusV1::Unavailable ||
              saved->intent.has_value()!=derived.intent.has_value() ||
              (saved->intent && derived.intent &&
               (saved->intent->intent_id!=derived.intent->intent_id ||
                saved->intent->tenant_id!=derived.intent->tenant_id ||
                saved->intent->account_id!=derived.intent->account_id ||
                saved->intent->book_id!=derived.intent->book_id ||
                saved->intent->venue_id!=derived.intent->venue_id ||
                saved->intent->instrument_id!=derived.intent->instrument_id ||
                saved->intent->side!=derived.intent->side ||
                saved->intent->limit_price_ticks!=
                    derived.intent->limit_price_ticks ||
                saved->intent->open_quantity_lots!=
                    derived.intent->open_quantity_lots ||
                saved->intent->risk_admission_token!=
                    derived.intent->risk_admission_token))) {
            signal(Status::HistoryOnly); return;
          }
        }
      }
    }
    if (max_recovered_prefix_bytes_) {
      if (common_decisions && common_recovered &&
          mode_==DecisionJournalOpenModeV1::RecoverExisting) {
        common_history_=common_decisions->recovered_history_proof(
            max_recovered_prefix_bytes_);
        if (!common_history_) { signal(Status::Unavailable); return; }
      }
      recovered_history_=journal.mint_recovered_history_proof(
          max_recovered_prefix_bytes_,rollout.confirmation());
      if (!recovered_history_) {
        signal(Status::Unavailable);
        return;
      }
      if (promotion) {
        promotion_history_=promotion->recovered_history_proof(
            max_recovered_prefix_bytes_);
        if (!promotion_history_) {
          signal(Status::Unavailable);
          return;
        }
      }
    }
    if (recovery_only) {
      signal(Status::RecoveryOnly);
      while (!stop_requested_.load(std::memory_order_acquire))
        std::this_thread::sleep_for(std::chrono::microseconds(50));
      return;
    }
    auto plugin=shadow_ ? QuoteSignalPluginV1::load(
        shadow_->trusted_plugin_path,shadow_->trusted_helper_path,
        shadow_->artifact) : nullptr;
    if (requests_.bind_consumer()!=QueueStatusV1::Ok ||
        results_.bind_producer()!=QueueStatusV1::Ok) {
      signal(Status::Unavailable);
      return;
    }
    accepting_.store(true,std::memory_order_release);
    signal(Status::Ready);
    while (!stop_requested_.load(std::memory_order_acquire) &&
           !faulted_.load(std::memory_order_acquire)) {
      const auto request=requests_.front();
      if (request.status==QueueStatusV1::Empty) {
        std::this_thread::sleep_for(std::chrono::microseconds(50));
        continue;
      }
      const auto reserved=results_.try_reserve();
      if (reserved==QueueStatusV1::Full) {
        std::this_thread::sleep_for(std::chrono::microseconds(50));
        continue;
      }
      if (request.status!=QueueStatusV1::Ok || reserved!=QueueStatusV1::Ok) {
        fault();
        break;
      }
      auto pending=requests_.try_take();
      if (pending.status!=QueueStatusV1::Ok) {
        fault();
        break;
      }
      const auto& command=*pending.value;
      auto result=decide(journal,command.id,command.quote,command.evaluation_time_ns);
      const auto qd_index=result.durability==StrategyQuoteDurabilityV1::Recorded ?
          journal.size() : 0;
      // Only GQP1 consumes this CRC. decide() already verified the recorded
      // decision after sync. Fresh routing proofs still verify independently.
      const auto qd_crc=promotion && qd_index ?
          journal.record_frame_crc(qd_index-1) : std::optional<std::uint32_t>{};
      bool approved=!rollout_ ||
          rollout.allows_candidate(*rollout_,config_,command.quote,result,
              promotion.get(),qd_index,qd_crc,max_candidate_prefix_bytes_);
      if (common_tip)
        approved=apply_common_plugin(config_,*common_tip,
            common_plugin.get(),common_decisions.get(),journal,command.quote,
            qd_index,max_candidate_prefix_bytes_,result);
      if (result.promoted_candidate) {
        auto raw=journal.trusted_quote_record_receipt(
            static_cast<std::size_t>(qd_index-1),max_candidate_prefix_bytes_);
        if (raw)
          result.promoted_candidate->raw_record=std::move(*raw);
        else
          result.promoted_candidate.reset();
      }
      if (approved && max_candidate_prefix_bytes_ &&
          result.durability==StrategyQuoteDurabilityV1::Recorded &&
          result.decision.status==QuoteDecisionStatusV1::Candidate) {
        const auto started=std::chrono::steady_clock::now();
        const auto index=journal.size()-1;
        auto receipt=journal.mint_candidate_receipt(
            index,max_candidate_prefix_bytes_,rollout.confirmation());
        if (receipt)
          result.fresh_candidate.emplace(
              StrategyQuoteCandidateV1{index,std::move(*receipt)});
        result.worker_elapsed+=std::chrono::steady_clock::now()-started;
      }
      if (shadow_)
        result.shadow_status=compare_shadow(*shadow_,plugin.get(),config_,command.quote,result);
      const bool terminal=result.decision.status==QuoteDecisionStatusV1::Unavailable;
      if (terminal) accepting_.store(false,std::memory_order_release);
      if (results_.emplace_reserved(std::move(result))!=QueueStatusV1::Ok ||
          results_.publish_reserved()!=QueueStatusV1::Ok) {
        fault();
        break;
      }
      if (terminal) break;
    }
  } catch (...) {
    fault();
    if (startup_.load(std::memory_order_relaxed)==Status::Starting)
      signal(Status::Unavailable);
  }
}

} // namespace gtrader::strategy_sim
