#pragma once

#include <gtrader/runtime/bounded_spsc_queue_v1.hpp>
#include <gtrader/runtime/in_memory_partition_scheduler_v1.hpp>
#include <gtrader/runtime/message_wire_v1.hpp>
#include <gtrader/runtime/trading_application_host_v1.hpp>
#include <gtrader/strategy_sim/durable_quote_decision_v1.hpp>
#include <gtrader/strategy_sim/durable_plugin_decision_v1.hpp>
#include <gtrader/strategy_sim/durable_common_plugin_decision_v1.hpp>
#include <gtrader/strategy_sim/quote_signal_plugin_v1.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <optional>
#include <span>
#include <thread>

namespace gtrader::strategy_sim {

// RecoveryOnly keeps verified old proofs alive while refusing new quotes.
enum class StrategyQuoteStartStatusV1 : std::uint8_t {
  NotStarted,Starting,Ready,HistoryOnly,Unavailable,InvalidConfig,RecoveryOnly
};
enum class StrategyQuoteDurabilityV1 : std::uint8_t {
  Unresolved,Recorded,Replay
};
enum class StrategyQuoteShadowStatusV1 : std::uint8_t {
  Disabled,Skipped,Agreement,Disagreement,Unavailable
};
struct StrategyQuoteShadowConfigV1 {
  std::filesystem::path trusted_plugin_path;
  std::uint64_t first_sequence{1},last_sequence{},every_nth{1};
  std::filesystem::path trusted_helper_path;
  QuoteSignalArtifactRequirementV1 artifact{};
};
enum class StrategyQuoteRolloutStatusV1 : std::uint8_t {
  NotEvaluated,Builtin,Shadow,CanaryAllowed,CanaryVetoed,Unavailable,
  PromotedRecorded,PromotedReplay
};
struct StrategyQuoteRolloutConfigV1 {
  std::filesystem::path approval_path,trusted_plugin_path,trusted_helper_path;
  std::filesystem::path promotion_journal_path{};
};
struct StrategyCommonPluginRolloutConfigV1 {
  std::vector<std::filesystem::path> approval_paths;
  std::filesystem::path module_path,helper_path,gqp_path;
  std::filesystem::path rollback_fence_path;
};
enum class StrategyCommonPluginStatusV1 : std::uint8_t {
  Disabled,Builtin,ShadowAgreement,ShadowDisagreement,CanaryAllowed,
  CanaryVetoed,PromotionRecorded,PromotionReplay,Rollback,Unresolved,
  Unavailable
};
struct StrategyCommonPluginCandidateV1 {
  std::uint64_t qd_index{};
  TrustedCommonPluginDecisionReceiptV1 receipt;
  TrustedDurableQuoteRecordReceiptV1 raw_record;
};
struct StrategyQuoteCandidateV1 {
  std::size_t candidate_index{};
  TrustedDurableCandidateReceiptV1 receipt;
};
struct StrategyPromotedCandidateV1 {
  std::uint64_t qd_index{};
  TrustedPromotedDecisionReceiptV1 receipt;
  std::optional<TrustedDurableQuoteRecordReceiptV1> raw_record;
};
struct StrategyQuoteCompletionV1 {
  std::uint64_t submission_id{},quote_sequence{},evaluation_time_ns{};
  QuoteDecisionV1 decision;
  StrategyQuoteDurabilityV1 durability{StrategyQuoteDurabilityV1::Unresolved};
  std::chrono::nanoseconds worker_elapsed{};
  StrategyQuoteShadowStatusV1 shadow_status{StrategyQuoteShadowStatusV1::Disabled};
  // Present for an original candidate with an opted-in native QD1 receipt.
  std::optional<StrategyQuoteCandidateV1> fresh_candidate{};
  std::optional<StrategyPromotedCandidateV1> promoted_candidate{};
  std::optional<StrategyCommonPluginCandidateV1> common_candidate{};
  StrategyCommonPluginStatusV1 common_status{
      StrategyCommonPluginStatusV1::Disabled};
  StrategyQuoteRolloutStatusV1 rollout_status{StrategyQuoteRolloutStatusV1::NotEvaluated};
  std::uint64_t rollout_generation{};
};
struct StrategyQuoteUnresolvedV1 {
  std::uint64_t first{},last{};
};

struct StrategyQuoteHostCallbacksV1 {
  void* context{};
  bool (*producer_quiesced)(void*) noexcept{};
  void (*report_stop)(void*,runtime::TradingApplicationExitV1,
      std::optional<StrategyQuoteUnresolvedV1>) noexcept{};
};

// One producer, one partition owner, one QD1 writer thread. Serialize
// lifecycle calls. Start completes recovery before endpoint binding.
// Quiesce both endpoints before stop or destruction. The immutable recovered
// prefix is available after start.
class StrategyQuoteEventLoopV1 {
  struct Request {
    std::uint64_t id{};
    NormalizedTopOfBookV1 quote;
    std::uint64_t evaluation_time_ns{};
  };

  std::filesystem::path path_,reference_path_;
  StrategyIntentConfigV1 config_;
  DecisionJournalOpenModeV1 mode_;
  std::optional<market_reference::TrustedMarketReferenceCutV1> cut_;
  std::function<int(int)> sync_;
  std::optional<StrategyQuoteShadowConfigV1> shadow_;
  std::optional<StrategyQuoteRolloutConfigV1> rollout_;
  std::optional<StrategyCommonPluginRolloutConfigV1> common_rollout_;
  std::size_t max_candidate_prefix_bytes_{};
  std::size_t max_recovered_prefix_bytes_{};
  runtime::BoundedSpscQueueV1<Request> input_,requests_;
  runtime::BoundedSpscQueueV1<StrategyQuoteCompletionV1> results_;
  runtime::InMemoryPartitionExecutorV1 executor_;
  const std::array<runtime::CompletionPortV1,1> completions_;
  runtime::InMemoryPartitionEventLoopV1 loop_;
  std::thread worker_;
  std::atomic<StrategyQuoteStartStatusV1> startup_{
      StrategyQuoteStartStatusV1::NotStarted};
  std::atomic<bool> accepting_{},stop_requested_{},faulted_{};
  std::vector<DurableQuoteDecisionRecordV1> recovered_;
  std::optional<RecoveredQuoteHistoryProofV1> recovered_history_;
  std::optional<RecoveredPluginDecisionHistoryProofV1> promotion_history_;
  std::optional<RecoveredCommonPluginDecisionHistoryProofV1> common_history_;
  std::thread::id producer_,owner_;
  std::uint64_t accepted_{},in_flight_{},observed_{};
  std::optional<StrategyQuoteCompletionV1> output_;
  StrategyQuoteHostCallbacksV1 hosted_{};

  static runtime::PartitionPrepareStatusV2 prepare(
      void* context,const runtime::EventEnvelopeV1& event) noexcept;
  static void commit(
      void* context,const runtime::EventEnvelopeV1& event) noexcept;
  static runtime::CompletionPollStatusV1 poll(void* context) noexcept;
  static bool drained(void* context) noexcept;
  void run_worker() noexcept;
  void fault() noexcept;

public:
  StrategyQuoteEventLoopV1(std::filesystem::path path,
      StrategyIntentConfigV1 config,std::filesystem::path reference_path,
      DecisionJournalOpenModeV1 mode,
      std::optional<market_reference::TrustedMarketReferenceCutV1> cut,
      std::size_t capacity,std::function<int(int)> sync={},
      std::optional<StrategyQuoteShadowConfigV1> shadow={});
  ~StrategyQuoteEventLoopV1();

  // Before start, opt in to fresh proofs up to a positive byte limit. Quotes
  // exceeding the limit still return their recorded decision.
  [[nodiscard]] bool enable_fresh_candidates(std::size_t max_prefix_bytes) noexcept;
  // The worker reads the independently published approval at startup.
  [[nodiscard]] bool configure_rollout(StrategyQuoteRolloutConfigV1 config);
  [[nodiscard]] bool configure_common_plugin(
      StrategyCommonPluginRolloutConfigV1 config);
  // Before native RecoverExisting start. A Ready or RecoveryOnly writer
  // publishes the frozen prefix and keeps its QD1 lock for its lifetime.
  [[nodiscard]] bool enable_recovered_history(std::size_t max_prefix_bytes) noexcept;
  [[nodiscard]] std::optional<RecoveredQuoteHistoryProofV1>
      recovered_history_proof() const noexcept;
  [[nodiscard]] std::optional<RecoveredPluginDecisionHistoryProofV1>
      recovered_promotion_history_proof() const noexcept;
  [[nodiscard]] std::optional<RecoveredCommonPluginDecisionHistoryProofV1>
      recovered_common_history_proof() const noexcept;
  [[nodiscard]] StrategyQuoteStartStatusV1 start();
  [[nodiscard]] bool bind_producer() noexcept;
  [[nodiscard]] bool bind_owner() noexcept;
  // Bind the owner before registration. The producer binds independently.
  // Keep the Strategy loop alive until the scheduler has detached it.
  [[nodiscard]] runtime::PartitionSchedulerStatusV1 register_with(
      runtime::InMemoryPartitionSchedulerV1& scheduler) noexcept;
  // One registration per adapter. The host starts the worker and binds its
  // owner. Bind the producer only
  // after host startup and keep both the loop and callbacks alive until finish.
  [[nodiscard]] runtime::TradingApplicationStatusV1 register_with(
      runtime::TradingApplicationHostV1& host,
      StrategyQuoteHostCallbacksV1 callbacks) noexcept;
  [[nodiscard]] runtime::PartitionSubmitStatusV1 try_submit(
      const NormalizedTopOfBookV1& quote,
      std::uint64_t evaluation_time_ns) noexcept;
  // Bounded, approximate command-queue occupancy for observation.
  [[nodiscard]] std::size_t pending_commands() const noexcept { return executor_.pending(); }
  // A transport producer calls this with a message from its authorized source.
  // The message is copied on acceptance and can be retried on backpressure.
  [[nodiscard]] runtime::PartitionSubmitStatusV1 try_submit_message(
      const runtime::RuntimeMessageViewV1& message) noexcept;
  // Owner-side request. Continue ticking and taking results through Stopped.
  // stop() joins the worker after both endpoints have quiesced.
  [[nodiscard]] bool request_stop() noexcept { return loop_.request_stop(); }
  [[nodiscard]] runtime::EventLoopTickResultV1 tick() noexcept;
  [[nodiscard]] std::optional<StrategyQuoteCompletionV1> try_take() noexcept;
  // Owner-side observation of a completed decision waiting for output space.
  [[nodiscard]] bool completion_backpressured() noexcept;
  [[nodiscard]] std::optional<StrategyQuoteUnresolvedV1> stop();
  [[nodiscard]] std::span<const DurableQuoteDecisionRecordV1>
      recovered_prefix() const noexcept { return recovered_; }
};

} // namespace gtrader::strategy_sim
