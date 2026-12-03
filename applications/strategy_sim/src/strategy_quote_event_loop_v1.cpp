#include <gtrader/strategy_sim/strategy_quote_event_loop_v1.hpp>
#include <gtrader/strategy_sim/quote_message_v1.hpp>
#include <gtrader/strategy_sim/durable_rollout_approval_v1.hpp>
#include <gtrader/strategy_sim/quote_signal_plugin_v1.hpp>

#include <limits>
#include <utility>

namespace gtrader::strategy_sim {
namespace {
using runtime::QueueStatusV1;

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

  bool allows_candidate(const StrategyQuoteRolloutConfigV1& config,
      const StrategyIntentConfigV1& strategy,const NormalizedTopOfBookV1& quote,
      StrategyQuoteCompletionV1& result) {
    using Status=StrategyQuoteRolloutStatusV1;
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
    // The versioned policy can be recovered before GQP1 outcome and route
    // proofs exist. Do not interpret promotion as the older veto-only canary.
    if (policy->stage==RolloutStageV1::OfflinePromoted) {
      result.rollout_status=Status::Unavailable;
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
  if (shadow_ ||
      startup_.load(std::memory_order_acquire)!=StrategyQuoteStartStatusV1::NotStarted ||
      stop_requested_.load(std::memory_order_acquire) ||
      !config.approval_path.is_absolute() || !config.trusted_plugin_path.is_absolute() ||
      !config.trusted_helper_path.is_absolute()) return false;
  rollout_=std::move(config);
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
  if (startup_.load(std::memory_order_acquire)!=StrategyQuoteStartStatusV1::Ready ||
      !recovered_history_ || !recovered_history_->writer_active())
    return std::nullopt;
  return recovered_history_;
}

StrategyQuoteStartStatusV1 StrategyQuoteEventLoopV1::start() {
  using Status=StrategyQuoteStartStatusV1;
  if (stop_requested_.load(std::memory_order_acquire))
    return Status::Unavailable;
  auto status=startup_.load(std::memory_order_acquire);
  if (status!=Status::NotStarted) return status;
  if (!executor_.healthy() || !input_.valid() ||
      (rollout_ && !max_candidate_prefix_bytes_)) return Status::InvalidConfig;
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
  if (self.faulted_.load(std::memory_order_acquire)) return Status::Fatal;
  if (self.in_flight_ || !self.accepting_.load(std::memory_order_acquire))
    return Status::RetryLater;
  const auto pending=self.input_.front();
  if (pending.status==QueueStatusV1::Empty) return Status::RetryLater;
  if (pending.status!=QueueStatusV1::Ok || pending.value->id!=event.event_id)
    return Status::Fatal;
  const auto reserved=self.requests_.try_reserve(*pending.value);
  if (reserved==QueueStatusV1::Full) return Status::RetryLater;
  return reserved==QueueStatusV1::Ok ? Status::Ready : Status::Fatal;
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
  if (self.faulted_.load(std::memory_order_acquire)) return Status::Fatal;
  const auto result=self.results_.front();
  if (result.status==QueueStatusV1::Empty) return Status::Empty;
  if (result.status!=QueueStatusV1::Ok ||
      result.value->submission_id!=self.in_flight_) return Status::Fatal;
  if (self.output_) return Status::RetryLater;
  self.output_.emplace(*result.value);
  if (self.results_.discard_front()!=QueueStatusV1::Ok) {
    self.output_.reset();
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
    if (max_recovered_prefix_bytes_) {
      recovered_history_=journal.mint_recovered_history_proof(
          max_recovered_prefix_bytes_,rollout.confirmation());
      if (!recovered_history_) {
        signal(Status::Unavailable);
        return;
      }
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
      const bool approved=!rollout_ ||
          rollout.allows_candidate(*rollout_,config_,command.quote,result);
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
