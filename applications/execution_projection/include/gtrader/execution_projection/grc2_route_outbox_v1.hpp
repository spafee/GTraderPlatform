#pragma once

#include <gtrader/execution_projection/route_storage_fault_v1.hpp>

#include <gtrader/execution_projection/causal_settlement_evidence_v1.hpp>
#include <gtrader/execution_projection/grc2_route_permit_v1.hpp>
#include <gtrader/ems/durable_grc1_route_outbox_v1.hpp>
#include <gtrader/ems/gro2_process_store_v1.hpp>
#include <gtrader/ems/gro2_wal_v1.hpp>
#include <gtrader/execution/async_ingress_worker_v1.hpp>
#include <gtrader/market_reference/durable_market_reference_v1.hpp>
#include <gtrader/strategy_sim/durable_quote_decision_v1.hpp>
#include <gtrader/strategy_sim/common_plugin_route_evidence_v1.hpp>
#include <gtrader/strategy_sim/promoted_route_evidence_v1.hpp>
#include <gtrader/trading_sim/grc2_transition_anchor_v1.hpp>

#include <atomic>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <sys/types.h>

namespace gtrader::execution_projection {

#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
namespace detail {
// Deterministic fault injection before the next independent check.
enum class Grc2PlanPauseV1 { Off,Reservation,BeforeFence,Publication,Binding,Resolution,Entered };
inline std::atomic<Grc2PlanPauseV1> grc2_plan_pause{Grc2PlanPauseV1::Off};
// Process totals for the single-writer soak. Acquisition includes local
// path checks, scheduler delay and lock wait. No authority is inferred.
inline std::atomic<unsigned> grc2_acquiring_fence{};
inline std::atomic<std::uint64_t> grc2_acquire_ns{};
}
#endif

struct Grc2LiveCandidateSourceV1 {
  std::filesystem::path decision_path,reference_path;
  strategy_sim::StrategyIntentConfigV1 config{};
  std::size_t max_retained_bytes{};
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
};

// Background-thread adapter for one classified Ingress source and strategy
// journal. Its Ready/Unknown records are simulated routes.
class Grc2RouteOutboxV1 {
  friend class AsyncPartitionStorageOwnerV1;
  friend class BackgroundIngressResolverV1;
  std::filesystem::path grc2_path_;
  execution::ExecutionIngressJournal& ingress_;
  trading_sim::Grc2TransitionAnchorV1& anchor_;
  const market_reference::TrustedMarketReferenceCutV1& reference_;
  const strategy_sim::DurableQuoteDecisionV1* decisions_{};
  std::optional<Grc2LiveCandidateSourceV1> live_candidates_;
  const execution_flow::DurableSourceManifestV1& manifest_;
  const execution_flow::DurableIngressSourceRegistry& registry_;
  std::optional<ems::Gro2WalV1> wal_;
  // A process owns the whole retained writer, including its manifest and
  // witness. A failed process must never fall back to opening the local WAL.
  std::unique_ptr<ems::Gro2ProcessStoreV1> process_store_;
  [[nodiscard]] ems::Gro2PlanStatusV1 read_plan(
      std::uint64_t plan_id,ems::Gro2RecordV1& record) const;
  [[nodiscard]] ems::Gro2ReadyStatusV1 append_ready(const ems::Gro2RecordV1& record);
  [[nodiscard]] ems::Gro2UnknownStatusV1 append_unknown_if_ready(
      const ems::Gro2RecordV1& record);
  [[nodiscard]] std::optional<ems::Gro2UnknownEvidenceV1> capture_unknown(
      std::uint64_t plan_id) const;
  [[nodiscard]] std::optional<bool> has_ready_version(std::uint16_t version) const;
  // Installed by the storage worker for a manifest-backed continuation.
  std::function<bool()> rotate_for_claim_;
  std::uint64_t recovery_source_sequence_{};
  std::optional<strategy_sim::RecoveredQuoteHistoryViewV1> recovery_history_;
  std::optional<strategy_sim::RecoveredPluginDecisionHistoryViewV1>
      promotion_recovery_history_;
  std::optional<strategy_sim::RecoveredCommonPluginDecisionHistoryViewV1>
      common_recovery_history_;
  std::map<std::uint64_t,strategy_sim::TrustedDurableCandidateReceiptV1> live_proofs_;
  struct PromotedProofPair {
    strategy_sim::TrustedPromotedDecisionReceiptV1 promotion;
    strategy_sim::TrustedDurableQuoteRecordReceiptV1 raw;
  };
  std::map<std::uint64_t,PromotedProofPair> promoted_proofs_;
  struct CommonProofPair {
    strategy_sim::TrustedCommonPluginDecisionReceiptV1 common;
    strategy_sim::TrustedDurableQuoteRecordReceiptV1 raw;
  };
  std::map<std::uint64_t,CommonProofPair> common_proofs_;
  std::size_t live_proof_bytes_{};
  [[nodiscard]] std::optional<strategy_sim::CommonPluginRouteEvidenceV1>
  common_evidence(std::uint64_t plan_id,std::uint64_t qd_index) const;
  std::atomic<bool>* pause_before_gateway_publish_{};
  std::atomic<bool>* entered_before_gateway_publish_{};
  [[nodiscard]] std::optional<ems::Gro2RecordV1> validated_record(
      std::uint64_t plan_id,const Grc2RoutePermitV1& permit,
      std::size_t candidate_index,
      std::uint64_t expected_session,
      const strategy_sim::TrustedDurableCandidateReceiptV1* proof=nullptr,
      const strategy_sim::PromotedRouteEvidenceV1* promoted=nullptr,
      const strategy_sim::CommonPluginRouteEvidenceV1* common=nullptr) const;
  [[nodiscard]] std::optional<strategy_sim::DurableCandidateReceiptV1>
  candidate_receipt(std::uint64_t plan_id,std::size_t candidate_index,
      const strategy_sim::TrustedDurableCandidateReceiptV1* proof=nullptr) const;
  [[nodiscard]] std::optional<ems::RoutePlanV1> session_bound_unknown_plan(
      std::uint64_t plan_id,const execution::AsyncIngressSourceCutV1& source,
      std::uint64_t report_sequence,
      std::optional<Grc2SettlementRouteEvidenceV1>* evidence=nullptr,
      bool witnessed_pending_fill=false) const;
  [[nodiscard]] bool candidate_source_active() const noexcept {
    return !live_candidates_ ||
           (live_candidates_->max_retained_bytes &&
            (!live_candidates_->recovered_history ||
             live_candidates_->recovered_history->writer_active()));
  }
  [[nodiscard]] bool read_recovery_history();
  void discard_recovery_history() noexcept {
    recovery_history_.reset();
    promotion_recovery_history_.reset();
    common_recovery_history_.reset();
  }
  // Only the owner may identify its publication guard as a local generation
  // check. Public callers may supply arbitrary code and always recheck.
  [[nodiscard]] ems::Gro2ClaimStatusV1 claim_fresh_impl(
      std::uint64_t plan_id,const Grc2RoutePermitV1& permit,
      std::size_t candidate_index,std::uint64_t expected_session,
      ems::GatewayClaimQueueV1& gateway_queue,
      const std::function<bool()>& verify_publication_authority,bool local_owner_guard,
      RouteStorageFaultV1* signal=nullptr);
  // Only the historical decision adapter supports a process-owned writer.
  Grc2RouteOutboxV1(std::unique_ptr<ems::Gro2ProcessStoreV1> process_store,
      std::filesystem::path grc2_path,
      execution::ExecutionIngressJournal& ingress,
      trading_sim::Grc2TransitionAnchorV1& anchor,
      const market_reference::TrustedMarketReferenceCutV1& reference,
      const strategy_sim::DurableQuoteDecisionV1& decisions,
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry);
public:
  Grc2RouteOutboxV1(std::filesystem::path gro2_path,
      std::filesystem::path grc2_path,
      execution::ExecutionIngressJournal& ingress,
      trading_sim::Grc2TransitionAnchorV1& anchor,
      const market_reference::TrustedMarketReferenceCutV1& reference,
      const strategy_sim::DurableQuoteDecisionV1& decisions,
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      ems::Gro2WalOpenModeV1 mode=ems::Gro2WalOpenModeV1::RecoverExisting,
      std::function<int(int)> sync={},
      std::atomic<bool>* pause_before_gateway_publish=nullptr,
      std::atomic<bool>* entered_before_gateway_publish=nullptr,
      std::function<ssize_t(int,const void*,std::size_t)> write={});
  // Offline adapter for a continuation with a trusted persisted active cut.
  Grc2RouteOutboxV1(ems::Gro2ContinuationWriterV1 continuation,
      std::filesystem::path grc2_path,
      execution::ExecutionIngressJournal& ingress,
      trading_sim::Grc2TransitionAnchorV1& anchor,
      const market_reference::TrustedMarketReferenceCutV1& reference,
      const strategy_sim::DurableQuoteDecisionV1& decisions,
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      std::function<int(int)> sync={});
  // GRO2 with candidate proofs supplied by the active QD1 writer.
  Grc2RouteOutboxV1(std::filesystem::path gro2_path,
      std::filesystem::path grc2_path,
      execution::ExecutionIngressJournal& ingress,
      trading_sim::Grc2TransitionAnchorV1& anchor,
      const market_reference::TrustedMarketReferenceCutV1& reference,
      Grc2LiveCandidateSourceV1 live_candidates,
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      ems::Gro2WalOpenModeV1 mode=ems::Gro2WalOpenModeV1::CreateNew);
  Grc2RouteOutboxV1(ems::Gro2ContinuationWriterV1 continuation,
      std::filesystem::path grc2_path,
      execution::ExecutionIngressJournal& ingress,
      trading_sim::Grc2TransitionAnchorV1& anchor,
      const market_reference::TrustedMarketReferenceCutV1& reference,
      Grc2LiveCandidateSourceV1 live_candidates,
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry);
  [[nodiscard]] bool healthy() const noexcept {
    return candidate_source_active() &&
        (process_store_ ? process_store_->healthy() : wal_ && wal_->healthy());
  }
  [[nodiscard]] ems::Gro2ReadyStatusV1 enqueue_ready(
      std::uint64_t plan_id,const Grc2RoutePermitV1& permit,
      std::size_t candidate_index,std::uint64_t expected_session,
      const strategy_sim::TrustedDurableCandidateReceiptV1* proof=nullptr);
  // Persists a proof-bound V5 Ready and retains a bounded live proof pair for
  // Claim. Economic admission still requires its separate QD1/GQP1 path.
  [[nodiscard]] ems::Gro2ReadyStatusV1 enqueue_promoted_ready(
      std::uint64_t plan_id,const Grc2RoutePermitV1& permit,
      std::size_t candidate_index,std::uint64_t expected_session,
      const strategy_sim::TrustedPromotedDecisionReceiptV1& promotion,
      const strategy_sim::TrustedDurableQuoteRecordReceiptV1& raw);
  [[nodiscard]] ems::Gro2ReadyStatusV1 enqueue_common_plugin_ready(
      std::uint64_t plan_id,const Grc2RoutePermitV1& permit,
      std::size_t candidate_index,std::uint64_t expected_session,
      const strategy_sim::TrustedCommonPluginDecisionReceiptV1& common,
      const strategy_sim::TrustedDurableQuoteRecordReceiptV1& raw);
  [[nodiscard]] ems::Gro2ReadyStatusV1 enqueue_fenced_common_plugin_ready(
      std::uint64_t plan_id,const Grc2RoutePermitV1& permit,
      std::size_t candidate_index,std::uint64_t expected_session);
  // An exact retry of a persisted Unknown returns AlreadyUnknown without
  // publishing a new claim. The session identifies the original route.
  [[nodiscard]] ems::Gro2ClaimStatusV1 claim_fresh(
      std::uint64_t plan_id,const Grc2RoutePermitV1& permit,
      std::size_t candidate_index,std::uint64_t expected_session,
      ems::GatewayClaimQueueV1& gateway_queue,
      const std::function<bool()>& verify_publication_authority={});
  [[nodiscard]] std::optional<ems::Gro2RecordV1> ready(
      std::uint64_t plan_id) const {
    if (process_store_) return process_store_->ready(plan_id);
    return wal_ ? wal_->ready(plan_id) : std::nullopt;
  }
  [[nodiscard]] std::optional<bool> unknown(
      std::uint64_t plan_id) const {
    if (process_store_) return process_store_->unknown(plan_id);
    return wal_ ? wal_->unknown(plan_id) : std::nullopt;
  }
  // Persisted route binding for background Ingress resolution only. It
  // never authorizes a fresh Gateway claim.
  [[nodiscard]] std::optional<ems::RoutePlanV1>
  session_bound_unknown_plan_for_source(
      std::uint64_t plan_id,
      const execution::AsyncIngressSourceCutV1& source) const;
  // Captures durable V3, V4, or V5 route evidence for an already classified fill
  // during recovery. It cannot authorize a new Gateway claim or ingress fact.
  [[nodiscard]] std::optional<Grc2SettlementRouteEvidenceV1>
  settlement_evidence_for_source(std::uint64_t plan_id,
      const execution::AsyncIngressSourceCutV1& source) const {
    return settlement_evidence_for_source(plan_id,source,source.prefix.sequence);
  }
  [[nodiscard]] std::optional<Grc2SettlementRouteEvidenceV1>
  settlement_evidence_for_source(std::uint64_t plan_id,
      const execution::AsyncIngressSourceCutV1& source,
      std::uint64_t report_sequence) const;
  // Check route evidence against the current classified cut before the
  // candidate itself has a cut or any economic state.
  [[nodiscard]] std::optional<ems::RoutePlanV1>
  session_bound_unknown_plan_for_candidate(
      const runtime::EventEnvelopeV1& candidate) const;
};

} // namespace gtrader::execution_projection
