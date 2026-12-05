#pragma once

#include <gtrader/ems/durable_grc1_route_outbox_v1.hpp>
#include <gtrader/execution_projection/causal_settlement_evidence_v1.hpp>
#include <gtrader/execution/async_ingress_worker_v1.hpp>
#include <gtrader/risk/durable_quantity_risk_ledger_v1.hpp>
#include <gtrader/trading_sim/preallocated_risk_oms_v1.hpp>
#include <gtrader/trading_sim/grc2_causal_frame_v1.hpp>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <thread>
#include <utility>

namespace gtrader::execution_projection {
class OwnedIngressBridgeV1;
class CausalRecoveryV1;
class Grc2RouteOutboxV1;
class Grc2CommitGateV1;

// The verifier runs only on its owning storage thread. A production verifier
// should be created there so its mutable Risk and OMS ledgers never cross
// threads. It must confirm the exact cancel fact is converged in durable Risk
// and OMS records for this source cut before minting an owner value.
using CancelEvidenceVerifierV1=std::function<bool(
    const contracts::ExternalCancelConfirmedV1&,
    const execution::AsyncIngressSourceCutV1&)>;

struct IngressAuthorityRevocationV1 {
  execution::IngressStreamV1 stream{};
  execution::IngressFileIdentityV1 file{};
  std::uint64_t authority_generation{};
};

// Immutable value copied from the storage side to the owner. Its route
// binding is resolved from a persisted GRO2 V2 HandoffUnknown record.
class ResolvedIngressEventV1 {
  friend class BackgroundIngressResolverV1;
  friend class AsyncPartitionStorageOwnerV1;
  friend class AppliedIngressProjectionV1;
  friend class OwnedIngressBridgeV1;
  friend class CausalRecoveryV1;
  execution::AsyncIngressCompletionV1 completion_{};
  std::optional<trading_sim::BoundTradeV1> trade_;
  std::optional<execution::ExecutionCorrectionV2> correction_;
  std::uint64_t correction_risk_token_{},correction_oms_command_{};
  std::optional<risk::DurableCorrectionPublicationEvidenceV1> correction_publication_;
  [[nodiscard]] bool same_correction(
      const ResolvedIngressEventV1& other) const noexcept;
  std::thread::id resolver_thread_{};
  ResolvedIngressEventV1(execution::AsyncIngressCompletionV1 completion,
      std::optional<trading_sim::BoundTradeV1> trade,
      std::thread::id resolver_thread) noexcept
      :completion_(completion),trade_(trade),
       resolver_thread_(resolver_thread) {}
public:
  ResolvedIngressEventV1(const ResolvedIngressEventV1&)=default;
  ResolvedIngressEventV1& operator=(const ResolvedIngressEventV1&)=default;
  [[nodiscard]] bool same_authority(
      const ResolvedIngressEventV1& other) const noexcept;
};

enum class ResolveStatusV1 : std::uint8_t {
  Resolved,Replay,Rejected,Unavailable,WrongThread
};
struct ResolveIngressResultV1 {
  ResolveStatusV1 status{ResolveStatusV1::Unavailable};
  std::optional<ResolvedIngressEventV1> event;
};

// Construct and use only on a background storage thread that exclusively
// owns the Outbox WAL. resolve() may check the file and must never be called
// from the business owner or inside HotPathIoScopeV1.
class BackgroundIngressResolverV1 {
  friend class AsyncPartitionStorageOwnerV1;
  friend class CausalRecoveryV1;
  const ems::DurableGrc1RouteOutboxV1* outbox_{};
  const Grc2RouteOutboxV1* grc2_outbox_{};
  const execution_flow::DurableSourceManifestV1& manifest_;
  const execution_flow::DurableIngressSourceRegistry& registry_;
  CancelEvidenceVerifierV1 cancel_verifier_;
  std::thread::id thread_;
  [[nodiscard]] ResolveIngressResultV1 resolve_impl(
      const execution::AsyncIngressCompletionV1& completion,bool recovery) const;
  [[nodiscard]] ResolveIngressResultV1 resolve_recovered(
      const execution::AsyncIngressCompletionV1& completion) const;
  [[nodiscard]] std::optional<trading_sim::BoundTradeV1> bind_candidate_trade(
      const execution::TradeReportV1& report,
      const execution::AsyncIngressSourceCutV1* witnessed_prefix=nullptr) const;
public:
  explicit BackgroundIngressResolverV1(
      const ems::DurableGrc1RouteOutboxV1& outbox,
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      CancelEvidenceVerifierV1 cancel_verifier={}) noexcept
      :outbox_(&outbox),manifest_(manifest),registry_(registry),
       cancel_verifier_(std::move(cancel_verifier)),
       thread_(std::this_thread::get_id()) {}
  BackgroundIngressResolverV1(
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      CancelEvidenceVerifierV1 cancel_verifier={}) noexcept
      :manifest_(manifest),registry_(registry),
       cancel_verifier_(std::move(cancel_verifier)),
       thread_(std::this_thread::get_id()) {}
  BackgroundIngressResolverV1(
      const Grc2RouteOutboxV1& outbox,
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      CancelEvidenceVerifierV1 cancel_verifier={}) noexcept
      :grc2_outbox_(&outbox),manifest_(manifest),registry_(registry),
       cancel_verifier_(std::move(cancel_verifier)),
       thread_(std::this_thread::get_id()) {}
  [[nodiscard]] ResolveIngressResultV1 resolve(
      const execution::AsyncIngressCompletionV1& completion) const;
};

// Observation of volatile state. It is not a durable checkpoint or a new
// Outbox authorization cut; GRC2 must bind and verify it separately.
struct AppliedIngressCutV1 {
  execution::AsyncIngressSourceCutV1 source{};
  std::uint64_t generation{},issuer_id{};
};
enum class ApplyIngressStatusV1 : std::uint8_t {
  Applied,ClassifiedNoEconomic,Replay,RetryLater,WrongThread,
  WrongSource,OutOfOrder,Unavailable,RevokedCredential
};
struct ApplyIngressResultV1 {
  ApplyIngressStatusV1 status{ApplyIngressStatusV1::Unavailable};
  trading_sim::TradeApplyStatusV1 trade_status{
      trading_sim::TradeApplyStatusV1::Invalid};
  std::optional<AppliedIngressCutV1> cut;
};

// One owner-thread, single-source live cut. Startup with existing facts needs
// interleaved GRC2 recovery before this component can authorize new work.
class AppliedIngressProjectionV1 {
  friend class CausalRecoveryV1;
  friend class Grc2CommitGateV1;
  friend class OwnerCausalExecutionLoopV1;
  trading_sim::PreallocatedRiskOmsV1& state_;
  execution::IngressStreamV1 stream_{};
  execution::IngressFileIdentityV1 file_{};
  std::thread::id owner_{};
  std::uint64_t sequence_{},byte_size_{},generation_{1},issuer_id_{};
  std::atomic<std::uint64_t> authority_generation_{1};
  bool authority_revoked_{};
  std::optional<ResolvedIngressEventV1> last_;
  std::shared_ptr<const CausalCorrectionEvidenceV1> startup_corrections_;
  std::shared_ptr<const CausalCorrectionEvidenceV1> correction_snapshot_;
  bool recovering_{};
  std::optional<execution::IngressClassifiedPrefixCutV1> recovery_group_;
  [[nodiscard]] trading_sim::TradeApplyStatusV1 preflight_trade(
      const trading_sim::BoundTradeV1& trade) const noexcept;
  [[nodiscard]] bool begin_recovery() noexcept;
  [[nodiscard]] bool finish_recovery(
      const trading_sim::Grc2IngressCutV1& final_cut) noexcept;
public:
  AppliedIngressProjectionV1(trading_sim::PreallocatedRiskOmsV1& state,
      execution::IngressStreamV1 stream,
      execution::IngressFileIdentityV1 file) noexcept;
  [[nodiscard]] ApplyIngressResultV1 apply(
      const ResolvedIngressEventV1& event) noexcept;
  [[nodiscard]] ApplyIngressResultV1 apply(
      const ResolvedIngressEventV1& event,
      std::uint64_t authority_generation,
      const std::shared_ptr<const CausalCorrectionEvidenceV1>& correction_snapshot={}) noexcept;
  [[nodiscard]] bool revoke_authority(
      const IngressAuthorityRevocationV1& revocation) noexcept;
  [[nodiscard]] std::uint64_t authority_generation() const noexcept {
    return authority_generation_.load(std::memory_order_acquire);
  }
  [[nodiscard]] std::optional<AppliedIngressCutV1> applied_cut()
      const noexcept;
  [[nodiscard]] bool matches_genesis(
      const trading_sim::Grc2IngressCutV1& genesis) const noexcept;
};

} // namespace gtrader::execution_projection
