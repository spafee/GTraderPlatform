#pragma once

#include <gtrader/execution_projection/route_storage_fault_v1.hpp>

#include <gtrader/trading_sim/grc2_source_witness_v1.hpp>
#include <gtrader/execution/async_ingress_worker_v1.hpp>
#include <gtrader/execution_projection/causal_settlement_evidence_v1.hpp>
#include <gtrader/execution_projection/grc2_route_permit_v1.hpp>
#include <gtrader/execution_projection/ingress_projection_bridge_v1.hpp>
#include <gtrader/ems/gateway_claim_queue_v1.hpp>
#include <gtrader/ems/gro2_wal_v1.hpp>
#include <gtrader/execution_flow/source_manifest.hpp>
#include <gtrader/market_reference/durable_market_reference_v1.hpp>
#include <gtrader/runtime/message_wire_v1.hpp>
#include <gtrader/risk/durable_quantity_risk_ledger_v1.hpp>
#include <gtrader/strategy_sim/durable_quote_decision_v1.hpp>
#include <gtrader/strategy_sim/durable_plugin_decision_v1.hpp>
#include <gtrader/strategy_sim/durable_common_plugin_decision_v1.hpp>
#include <gtrader/trading_sim/grc2_transition_anchor_v1.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <thread>
#include <type_traits>
#include <sys/types.h>
#include <utility>
#include <vector>

namespace gtrader::execution_projection {
class CausalRecoveryV1;

enum class PartitionStorageOpenModeV1 : std::uint8_t {
  CreateNew,RecoverExisting
};
enum class PartitionStorageStartStatusV1 : std::uint8_t {
  Ready,RecoveryRequired,InvalidConfig,AlreadyStarted,ThreadError,
  WriterBusy,PredecessorUnavailable,SourceUnavailable,CausalUnavailable,
  CapacityExceeded,RouteUnavailable
};
enum class PartitionStorageSubmitStatusV1 : std::uint8_t {
  Accepted,Backpressure,Invalid,WrongThread,NotReady
};
enum class PartitionStorageCompletionStatusV1 : std::uint8_t {
  IngressApplied,IngressNoEconomic,IngressReplay,IngressRejected,
  CausalDurable,CausalStaleCut,CausalRejected,Unavailable,
  RouteReady,RouteClaimed,RouteBackpressure,RouteUnavailable,RouteIoError,
  // The exact claim is already recorded as Unknown in the local route WAL.
  RouteAlreadyUnknown
};
enum class PartitionStorageRequestKindV1 : std::uint8_t {
  EconomicIngress,NonEconomicIngress,CausalCommand,RouteReady,RouteClaim,
  CorrectionIngress
};
struct PartitionStorageCompletionV1 {
  PartitionStorageRequestKindV1 kind{
      PartitionStorageRequestKindV1::EconomicIngress};
  std::uint64_t request_id{};
  std::uint64_t authority_generation{1};
  PartitionStorageCompletionStatusV1 status{
      PartitionStorageCompletionStatusV1::Unavailable};
  std::optional<IngressAuthorityRevocationV1> revocation;
  std::optional<execution::AsyncIngressCompletionV1> ingress;
  std::optional<trading_sim::Grc2JournalAckV1> causal_ack;
  std::optional<ResolvedIngressEventV1> resolved;
  std::shared_ptr<const CausalCorrectionEvidenceV1> correction_evidence{};
};
struct PartitionStorageUnresolvedV1 {
  PartitionStorageRequestKindV1 kind{
      PartitionStorageRequestKindV1::EconomicIngress};
  std::uint64_t request_id{};
};
struct PartitionStorageQueueSnapshotV1 {
  std::size_t requests{},completions{};
  bool faulted{};
};
enum class PartitionRouteTimingStageV1 : std::uint8_t {
  OwnerSubmitStarted,RequestPublishing,OwnerSubmitFinished,RequestDequeued,
  WalSyncStarted,WalSyncFinished,CompletionPublishing,RotationStarted,RotationFinished,
  // Successful rotation boundaries; the intervals include nested verification
  // and sync work and must not be interpreted as exclusive syscall costs.
  RotationSealFinished,RotationWriterRecovered
};
struct PartitionStorageHooksV1 {
  std::atomic<bool>* pause_before_pop{};
  std::atomic<bool>* pause_observed{};
  std::atomic<bool>* pause_after_ingress_resolution{};
  std::atomic<bool>* ingress_resolution_entered{};
  std::atomic<bool>* pause_before_recovery_validation{};
  std::atomic<bool>* recovery_validation_entered{};
  trading_sim::Grc2JournalHooksV1 grc2{};
  trading_sim::Grc2AnchorHooksV1 anchor{};
  bool fail_before_fill_reconcile{};
  bool fail_after_fill_intent{};
  std::atomic<bool>* fill_completion_enqueued{};
  // Offline instrumentation. The owner reports its route-submit call and
  // request publication. The storage worker reports dequeue through
  // completion. The historical decision adapter reports append fsync here.
  // Rotation stages include sealing, selecting and opening the successor.
  // The sink must be nonblocking.
  void* route_timing_context{};
  void (*route_timing)(void*,PartitionStorageRequestKindV1,std::uint64_t,
                       PartitionRouteTimingStageV1) noexcept{};
  // Offline process-failure injection after verified Unknown retention and
  // before the reserved Gateway entry becomes visible to its consumer.
  std::atomic<bool>* pause_before_gateway_publish{};
  std::atomic<bool>* gateway_publication_entered{};
  // Offline route-WAL write injection for deterministic crash recovery tests.
  void* route_write_context{};
  ssize_t (*route_write)(void*,int,const void*,std::size_t) noexcept{};
  // Also time queue and service boundaries for non-route requests when
  // the offline sink understands all request kinds. No extra sync hooks.
  bool time_all_storage_requests{};
};
// The offline supervisor pins a fresh permit outside the route directory.
// One owner start consumes it even on failure. No implicit reissue on restart.
struct RouteStartPermitV1 {
  std::filesystem::path path;
  ems::Gro2ArchiveFileIdV1 file{};
  std::uint64_t serial{};
  // Independently approved G2H1 bytes, never learned from the recovering route.
  std::array<std::uint8_t,232> approved_witness{};
};

// Use the original retirement with either an explicit cut store and sealed
// chain or an independently retained manifest receipt.
struct PartitionRouteContinuationV1 {
  ems::Gro2WriterRetirementV1 retirement;
  ems::Gro2ContinuationCutStoreReceiptV1 store;
  std::vector<ems::Gro2SealedContinuationV1> sealed{};
  std::optional<ems::Gro2ContinuationManifestReceiptV1> manifest{};
  // Offline, witnessed packed history with historical decisions only. The
  // process reports aggregate rotation timing, without per-frame sync hooks.
  bool process_backend{};
  std::shared_ptr<RouteStorageFaultV1> storage_fault{};
  std::optional<RouteStartPermitV1> start_permit{};
  // Local witnessed G2M2 experiment. All physical reads are mandatory.
  bool parallel_history{};
};

struct PartitionRouteWiringV1 {
  std::filesystem::path gro2_path,decision_path;
  strategy_sim::StrategyIntentConfigV1 decision_config{};
  std::filesystem::path reference_path;
  market_reference::TrustedMarketReferenceCutV1 reference_cut{};
  ems::GatewayClaimQueueV1* gateway_queue{};
  // A positive byte budget selects live QD1 proofs.
  // Proofs are retained through the lifetime of the storage owner.
  std::size_t live_candidate_bytes{};
  std::optional<strategy_sim::RolloutConfirmationCutV1> approved_rollout{};
  std::optional<strategy_sim::RecoveredQuoteHistoryProofV1> recovered_history{};
  std::filesystem::path promotion_path{};
  std::optional<strategy_sim::PluginDecisionBindingV1> promotion_binding{};
  std::optional<strategy_sim::RecoveredPluginDecisionHistoryProofV1>
      promotion_recovered_history{};
  std::filesystem::path common_path{},common_module_path{},common_helper_path{};
  std::filesystem::path common_fence_path{};
  std::vector<std::filesystem::path> common_approval_paths{};
  std::optional<strategy_sim::CommonPluginDecisionHeaderV1> common_binding{};
  std::optional<strategy_sim::RecoveredCommonPluginDecisionHistoryProofV1>
      common_recovered_history{};
  std::optional<PartitionRouteContinuationV1> continuation{};
};
using RecoveredCorrectionVerifierV1=std::function<
    std::optional<risk::VerifiedRiskCorrectionBindingV1>(
        const execution::ExecutionCorrectionV2&)>;
using RecoveredCorrectionVerifierFactoryV1=std::function<
    RecoveredCorrectionVerifierV1(const execution::ExecutionIngressJournal&)>;
struct RecoveredEvidenceVerifiersV1 {
  CancelEvidenceVerifierV1 cancel;
  RecoveredCorrectionVerifierV1 correction;
  std::function<std::optional<risk::VerifiedRiskCorrectionBindingV1>(
      const execution::ExecutionCorrectionV2&,const trading_sim::BoundTradeV1&)>
      apply_correction{};
  std::function<bool(const risk::CorrectionJournalPrefixV1&)> verify_risk_prefix{};
  std::function<std::optional<trading_sim::Grc2FillIntentV1>(
      const trading_sim::BoundTradeV1&)> prepare_fill{};
  std::function<bool(const trading_sim::BoundTradeV1&)> apply_fill{};
  std::function<bool(const trading_sim::BoundTradeV1&)> verify_fill{};
};
struct DurableCorrectionRecoveryLocationV1;
struct DurableFillAuthorizationV1;
struct DurableCancelAuthorizationV1;

// Custom factories can verify replay. Only the durable factory can also
// authorize publication, using its own live journal readers for each check.
class RecoveredEvidenceVerifiersFactoryV1 {
  using ResumeRouteCheck=std::function<std::optional<trading_sim::BoundTradeV1>(
      const execution::TradeReportV1&,const execution::ExecutionIngressJournal&)>;
  using Function=std::function<std::optional<RecoveredEvidenceVerifiersV1>(
      execution::ExecutionIngressJournal&,const ResumeRouteCheck&)>;
  Function factory_;
  bool can_publish_{};
  bool can_resume_{};
  std::function<bool(const trading_sim::Grc2FillIntentV1&)> matches_fill_intent_;
  friend class AsyncPartitionStorageOwnerV1;
  friend RecoveredEvidenceVerifiersFactoryV1 make_durable_recovery_verifiers_factory_v1(
      const execution_flow::DurableSourceManifestV1&,
      const execution_flow::DurableIngressSourceRegistry&,
      std::filesystem::path,std::filesystem::path,
      std::vector<DurableCorrectionRecoveryLocationV1>,
      std::vector<DurableFillAuthorizationV1>,
      std::vector<DurableCancelAuthorizationV1>);
  friend execution::AsyncIngressCancelVerifierFactoryV1 make_durable_cancel_verifier_factory_v1(
      const execution_flow::DurableSourceManifestV1&,
      const execution_flow::DurableIngressSourceRegistry&,
      std::filesystem::path,std::filesystem::path,
      std::vector<DurableCancelAuthorizationV1>);
  static RecoveredEvidenceVerifiersFactoryV1 build(
      const execution_flow::DurableSourceManifestV1&,
      const execution_flow::DurableIngressSourceRegistry&,
      std::filesystem::path,std::filesystem::path,
      std::vector<DurableCorrectionRecoveryLocationV1>,
      std::vector<DurableFillAuthorizationV1>,
      std::vector<DurableCancelAuthorizationV1>,bool grouped_recovery);
  explicit RecoveredEvidenceVerifiersFactoryV1(Function factory,bool can_publish,
      bool can_resume,decltype(matches_fill_intent_) matches_fill_intent)
      :factory_(std::move(factory)),can_publish_(can_publish),can_resume_(can_resume),
       matches_fill_intent_(std::move(matches_fill_intent)) {}

public:
  RecoveredEvidenceVerifiersFactoryV1()=default;
  template <class Factory>
    requires (!std::is_same_v<std::remove_cvref_t<Factory>,
                             RecoveredEvidenceVerifiersFactoryV1> &&
              std::is_invocable_r_v<std::optional<RecoveredEvidenceVerifiersV1>,
                                    Factory&,const execution::ExecutionIngressJournal&>)
  RecoveredEvidenceVerifiersFactoryV1(Factory&& factory)
      :factory_([callback=std::forward<Factory>(factory)](
          execution::ExecutionIngressJournal& source,const ResumeRouteCheck&) mutable {
        return callback(source);
      }) {}
  [[nodiscard]] explicit operator bool() const noexcept {
    return static_cast<bool>(factory_);
  }
  [[nodiscard]] std::optional<RecoveredEvidenceVerifiersV1> operator()(
      execution::ExecutionIngressJournal& source) const {
    return factory_(source,{});
  }
};
struct PartitionStorageConfigV1 {
  std::filesystem::path ingress_path,grc1_path,grc2_path,anchor_path;
  trading_sim::Grc2JournalBindingV1 binding{};
  std::size_t request_capacity{},completion_capacity{},recovery_capacity{};
  PartitionStorageOpenModeV1 mode{PartitionStorageOpenModeV1::CreateNew};
  PartitionStorageHooksV1 hooks{};
  CancelEvidenceVerifierV1 verify_recovered_cancel{};
  execution::AsyncIngressCancelVerifierFactoryV1
      make_recovered_cancel_verifier{};
  std::optional<PartitionRouteWiringV1> route{};
  // The factory and its verifier live on the storage worker. The verifier
  // checks durable Risk, OMS and correction evidence on every invocation.
  RecoveredCorrectionVerifierFactoryV1 make_recovered_correction_verifier{};
  // Opens one shared set of durable ledgers for both operations.
  RecoveredEvidenceVerifiersFactoryV1 make_recovered_evidence_verifiers{};
};

// A single background writer owns the active Ingress WAL, immutable GRC1
// predecessor lock, GRC2 WAL and its independent witness. The business
// owner only copies values through preallocated SPSC rings. A recovered
// partition stays in RecoveryRequired until interleaved replay validates it.
class AsyncPartitionStorageOwnerV1 {
  friend class CausalRecoveryV1;
  friend class Grc2CommitGateV1;
  friend class OwnerCausalExecutionLoopV1;
  using TrustedCandidate=strategy_sim::TrustedDurableCandidateReceiptV1;
  using TrustedPromotion=strategy_sim::TrustedPromotedDecisionReceiptV1;
  using TrustedCommon=strategy_sim::TrustedCommonPluginDecisionReceiptV1;
  using TrustedRaw=strategy_sim::TrustedDurableQuoteRecordReceiptV1;
  struct Request {
    PartitionStorageRequestKindV1 kind{
        PartitionStorageRequestKindV1::EconomicIngress};
    std::uint64_t id{};
    std::uint64_t authority_generation{1};
    execution::TradeReportV1 report{};
    execution::ExecutionCorrectionV2 correction{};
    trading_sim::Grc2IngressCutV1 correction_cut{};
    trading_sim::Grc2RecordV1 causal{};
    std::optional<Grc2RoutePermitV1> route_permit;
    std::optional<TrustedCandidate> live_candidate;
    std::optional<TrustedPromotion> promoted_candidate;
    std::optional<TrustedCommon> common_candidate;
    bool fenced_common_candidate{};
    std::optional<TrustedRaw> raw_candidate;
    std::size_t candidate_index{};
    std::uint64_t expected_session{};
  };
  PartitionStorageConfigV1 config_;
  const execution_flow::DurableIngressSourceRegistry& registry_;
  const execution_flow::DurableSourceManifestV1& manifest_;
  std::vector<Request> requests_;
  std::vector<PartitionStorageCompletionV1> completions_;
  std::optional<PartitionStorageCompletionV1> polled_causal_;
  std::vector<execution::RecoveredIngressEventV1> recovered_ingress_;
  std::vector<execution::AsyncIngressSourceCutV1> recovered_source_cuts_;
  std::vector<ResolvedIngressEventV1> recovered_resolved_;
  std::vector<std::optional<ResolvedIngressEventV1>>
      recovered_cancel_resolved_;
  std::vector<std::optional<ResolvedIngressEventV1>>
      recovered_correction_resolved_;
  std::vector<trading_sim::Grc2JournalAckV1> recovered_grc2_;
  std::vector<PartitionStorageUnresolvedV1> unresolved_;
  RouteStorageFaultV1* storage_fault() const noexcept {
    return config_.route && config_.route->continuation ?
        config_.route->continuation->storage_fault.get() : nullptr;
  }
  alignas(64) std::atomic<std::uint64_t> request_head_{},request_tail_{};
  alignas(64) std::atomic<std::uint64_t> completion_head_{},completion_tail_{};
  std::atomic<std::uint64_t> inflight_id_{};
  std::atomic<PartitionStorageRequestKindV1> inflight_kind_{
      PartitionStorageRequestKindV1::EconomicIngress};
  std::atomic<std::uint32_t> submit_state_{};
  std::atomic<bool> stop_requested_{},startup_done_{},ready_{},faulted_{};
  std::atomic<bool> recovery_activation_requested_{};
  enum class IngressHandoff : std::uint8_t {
    Idle,Published,Accepted,RetryRequested,Revoked
  };
  std::atomic<IngressHandoff> ingress_handoff_{IngressHandoff::Idle};
  trading_sim::Grc2IngressCutV1 recovery_activation_cut_{};
  std::function<bool()> recovered_legacy_route_current_;
  [[nodiscard]] static std::function<bool()> capture_legacy_route_file(
      const std::filesystem::path& path);
  bool recovery_capture_settlement_{};
  std::optional<trading_sim::Grc2IngressCutV1> settlement_source_;
  std::vector<CausalSettlementFillEvidenceV1> settlement_fills_;
  std::atomic<PartitionStorageStartStatusV1> start_status_{
      PartitionStorageStartStatusV1::InvalidConfig};
  std::thread worker_;
  std::thread::id owner_{};
  std::thread::id start_thread_{};
  bool owner_bound_{},ever_started_{},valid_{},stop_joined_{},
      causal_pending_{};
  std::uint64_t handoff_pending_{};
  PartitionStorageRequestKindV1 handoff_kind_{PartitionStorageRequestKindV1::EconomicIngress};
  std::optional<PartitionStorageCompletionV1> handoff_polled_;
  bool rollout_history_only_{};
  std::filesystem::path recovery_legacy_outbox_path_;
  [[nodiscard]] PartitionStorageSubmitStatusV1 submit_trade(
      const execution::TradeReportV1& report,
      std::uint64_t authority_generation,bool owner_preflighted) noexcept;
  [[nodiscard]] PartitionStorageSubmitStatusV1 submit_trade_message(
      const runtime::RuntimeMessageViewV1& message,
      std::uint64_t authority_generation,bool owner_preflighted) noexcept;
  [[nodiscard]] PartitionStorageSubmitStatusV1 enqueue(
      Request request,const TrustedCandidate* live_candidate=nullptr) noexcept;
  [[nodiscard]] PartitionStorageSubmitStatusV1 submit_route_ready(
      std::uint64_t plan_id,const Grc2RoutePermitV1& permit,
      std::size_t candidate_index,std::uint64_t expected_session,
      const TrustedCandidate* live_candidate) noexcept;
  void run() noexcept;
  [[nodiscard]] bool activate_recovered(
      const trading_sim::Grc2IngressCutV1& final_cut,bool capture_settlement) noexcept;
  [[nodiscard]] bool consume_polled_causal(
      const PartitionStorageCompletionV1& completion) noexcept;
  [[nodiscard]] PartitionStorageSubmitStatusV1 try_submit_correction(
      const execution::ExecutionCorrectionV2& event,
      const trading_sim::Grc2IngressCutV1& cut,
      std::uint64_t authority_generation) noexcept;
  [[nodiscard]] bool finish_handoff(std::uint64_t event_id,bool applied) noexcept;
  [[nodiscard]] bool claim_handoff() noexcept;
  // Consume the exact polled durable fill after storage publishes its claim.
  [[nodiscard]] ApplyIngressResultV1 apply_polled_fill(
      AppliedIngressProjectionV1& projection,std::uint64_t event_id) noexcept;
public:
  AsyncPartitionStorageOwnerV1(PartitionStorageConfigV1 config,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const execution_flow::DurableSourceManifestV1& manifest);
  ~AsyncPartitionStorageOwnerV1();
  AsyncPartitionStorageOwnerV1(const AsyncPartitionStorageOwnerV1&)=delete;
  AsyncPartitionStorageOwnerV1& operator=(
      const AsyncPartitionStorageOwnerV1&)=delete;
  [[nodiscard]] PartitionStorageStartStatusV1 start() noexcept;
  [[nodiscard]] bool bind_owner() noexcept;
  [[nodiscard]] bool owner_ready() const noexcept {
    return owner_bound_ && owner_==std::this_thread::get_id() &&
           ready_.load(std::memory_order_acquire) && !faulted();
  }
  [[nodiscard]] std::optional<execution::IngressStreamV1> route_source(
      const ems::GatewayClaimQueueV1& queue) const noexcept {
    if (!config_.route || config_.route->gateway_queue!=&queue)
      return std::nullopt;
    return config_.binding.ingress_genesis.stream;
  }
  [[nodiscard]] bool requires_live_candidate() const noexcept {
    return config_.route && config_.route->live_candidate_bytes!=0;
  }
  [[nodiscard]] bool matches_live_candidate(const TrustedCandidate& proof,
      std::size_t index,const contracts::ExecutionIntentV1& intent) const noexcept {
    return requires_live_candidate() &&
        proof.prefix_size()<=config_.route->live_candidate_bytes &&
        config_.route->reference_path==config_.route->reference_cut.evidence().path &&
        (!config_.route->recovered_history ||
         proof.matches_recovered_writer(*config_.route->recovered_history)) &&
        proof.matches_candidate(index,intent) &&
        proof.matches_rollout(config_.route->approved_rollout
            ? &*config_.route->approved_rollout : nullptr) &&
        proof.matches_source(config_.route->decision_path,
                             config_.route->decision_config,
                             config_.route->reference_cut.evidence());
  }
  // Durable-fill mode uses the causal owner path, which checks execution
  // and Position capacity before submitting a trade to storage.
  [[nodiscard]] PartitionStorageSubmitStatusV1 try_submit_trade(
      const execution::TradeReportV1& report,
      std::uint64_t authority_generation=1) noexcept;
  // Requires configured GRC2 route proof. The caller owns peer authentication
  // and retaining a frame under backpressure.
  [[nodiscard]] PartitionStorageSubmitStatusV1 try_submit_trade_message(
      const runtime::RuntimeMessageViewV1& message,
      std::uint64_t authority_generation=1) noexcept;
  [[nodiscard]] PartitionStorageSubmitStatusV1 try_submit_non_economic(
      const runtime::EventEnvelopeV1& envelope,
      std::uint64_t authority_generation=1) noexcept;
  [[nodiscard]] bool requires_fill_handoff() const noexcept {
    return static_cast<bool>(config_.make_recovered_evidence_verifiers.matches_fill_intent_);
  }
  [[nodiscard]] bool ingress_handoff_pending() const noexcept {
    return handoff_pending_!=0;
  }
  [[nodiscard]] bool correction_pending() const noexcept {
    return ingress_handoff_pending() && handoff_kind_==PartitionStorageRequestKindV1::CorrectionIngress;
  }
  [[nodiscard]] PartitionStorageSubmitStatusV1 try_submit_grc2(
      const trading_sim::Grc2RecordV1& record) noexcept;
  [[nodiscard]] PartitionStorageSubmitStatusV1 try_submit_route_ready(
      std::uint64_t plan_id,const Grc2RoutePermitV1& permit,
      std::size_t candidate_index,std::uint64_t expected_session) noexcept;
  // The owner keeps its proof while a retry is possible. Acceptance copies
  // a reference into the queue for the storage worker.
  [[nodiscard]] PartitionStorageSubmitStatusV1 try_submit_route_ready(
      std::uint64_t plan_id,const Grc2RoutePermitV1& permit,
      std::size_t candidate_index,std::uint64_t expected_session,
      const TrustedCandidate& live_candidate) noexcept;
  [[nodiscard]] PartitionStorageSubmitStatusV1 try_submit_route_ready(
      std::uint64_t,const Grc2RoutePermitV1&,std::size_t,std::uint64_t,
      const TrustedCandidate&&) noexcept=delete;
  [[nodiscard]] PartitionStorageSubmitStatusV1
  try_submit_promoted_route_ready(
      std::uint64_t plan_id,const Grc2RoutePermitV1& permit,
      std::size_t candidate_index,std::uint64_t expected_session,
      const TrustedPromotion& promoted,const TrustedRaw& raw) noexcept;
  [[nodiscard]] PartitionStorageSubmitStatusV1
  try_submit_promoted_route_ready(
      std::uint64_t,const Grc2RoutePermitV1&,std::size_t,std::uint64_t,
      const TrustedPromotion&&,const TrustedRaw&&) noexcept=delete;
  [[nodiscard]] PartitionStorageSubmitStatusV1
  try_submit_common_plugin_route_ready(
      std::uint64_t plan_id,const Grc2RoutePermitV1& permit,
      std::size_t candidate_index,std::uint64_t expected_session,
      const TrustedCommon& common,const TrustedRaw& raw) noexcept;
  [[nodiscard]] PartitionStorageSubmitStatusV1
  try_submit_common_plugin_route_ready(
      std::uint64_t,const Grc2RoutePermitV1&,std::size_t,std::uint64_t,
      const TrustedCommon&&,const TrustedRaw&&) noexcept=delete;
  [[nodiscard]] PartitionStorageSubmitStatusV1
  try_submit_fenced_common_plugin_route_ready(
      std::uint64_t plan_id,const Grc2RoutePermitV1& permit,
      std::size_t candidate_index,std::uint64_t expected_session) noexcept;
  [[nodiscard]] PartitionStorageSubmitStatusV1 try_submit_route_claim(
      std::uint64_t plan_id,const Grc2RoutePermitV1& permit,
      std::size_t candidate_index,std::uint64_t expected_session) noexcept;
  [[nodiscard]] std::optional<PartitionStorageCompletionV1> try_poll()
      noexcept;
  [[nodiscard]] std::span<const execution::RecoveredIngressEventV1>
  recovered_ingress() const noexcept;
  [[nodiscard]] std::span<const execution::AsyncIngressSourceCutV1>
  recovered_source_cuts() const noexcept;
  [[nodiscard]] std::span<const ResolvedIngressEventV1>
  recovered_resolved() const noexcept;
  [[nodiscard]] std::span<const trading_sim::Grc2JournalAckV1>
  recovered_grc2() const noexcept;
  [[nodiscard]] std::span<const PartitionStorageUnresolvedV1>
  unresolved() const noexcept;
  // Read-only approximate SPSC ring depths for diagnostics. Concurrent
  // snapshots may mix ring states, so each estimate is bounded by its capacity.
  [[nodiscard]] PartitionStorageQueueSnapshotV1 queue_snapshot() const noexcept {
    const auto request_head=request_head_.load(std::memory_order_acquire);
    const auto request_tail=request_tail_.load(std::memory_order_acquire);
    const auto completion_head=completion_head_.load(std::memory_order_acquire);
    const auto completion_tail=completion_tail_.load(std::memory_order_acquire);
    const auto requests=std::min<std::uint64_t>(request_tail-request_head,
                                                requests_.size());
    const auto completions=std::min<std::uint64_t>(completion_tail-completion_head,
                                                   completions_.size());
    return {static_cast<std::size_t>(requests),
            static_cast<std::size_t>(completions),faulted()};
  }
  [[nodiscard]] bool faulted() const noexcept {
    const auto* signal=storage_fault();
    return faulted_.load(std::memory_order_acquire) || (signal && signal->failed());
  }
  [[nodiscard]] bool stopping() const noexcept {
    return stop_requested_.load(std::memory_order_acquire);
  }
  void stop() noexcept;
};

} // namespace gtrader::execution_projection
