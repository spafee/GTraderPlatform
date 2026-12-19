#pragma once

#include <gtrader/execution_projection/grc2_commit_gate_v1.hpp>
#include <gtrader/trading_sim/commit_gate_v1.hpp>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <thread>
#include <vector>

namespace gtrader::execution_projection {

enum class CausalRecoveryStatusV1 : std::uint8_t {
  Ready,AlreadyRun,WrongThread,Grc1Unavailable,PredecessorMismatch,
  SourceUnavailable,RouteUnavailable,ReplayMismatch,ActivationFailed
};

enum class CausalRecoveryCaptureV1 : std::uint8_t {
  Disabled,SettlementEvidence
};

// Startup-only coordinator. A fresh preloaded state is rebuilt from GRC1,
// then recovered Ingress and GRC2 are interleaved on the business owner.
// Durable source validation and GRO2 route lookup stay on background threads.
class CausalRecoveryV1 {
  trading_sim::PreallocatedRiskOmsV1& state_;
  trading_sim::CommitGateV1& grc1_gate_;
  trading_sim::AsyncRiskOmsJournalWorkerV1& grc1_worker_;
  AsyncPartitionStorageOwnerV1& storage_;
  AppliedIngressProjectionV1& projection_;
  Grc2CommitGateV1& grc2_gate_;
  trading_sim::Grc2JournalBindingV1 binding_{};
  std::filesystem::path outbox_path_;
  const execution_flow::DurableIngressSourceRegistry& registry_;
  const execution_flow::DurableSourceManifestV1& manifest_;
  std::thread::id owner_{};
  bool attempted_{};
  bool completed_{};
  std::vector<std::optional<Grc2RoutePermitV1>> recovered_permits_;
  std::optional<CausalSettlementEvidenceBatchV1> settlement_evidence_;
  [[nodiscard]] bool seal_settlement_evidence(
      const trading_sim::Grc2IngressCutV1& cut,
      std::shared_ptr<const CausalCorrectionEvidenceV1> corrections);
public:
  CausalRecoveryV1(trading_sim::PreallocatedRiskOmsV1& state,
      trading_sim::CommitGateV1& grc1_gate,
      trading_sim::AsyncRiskOmsJournalWorkerV1& grc1_worker,
      AsyncPartitionStorageOwnerV1& storage,
      AppliedIngressProjectionV1& projection,
      Grc2CommitGateV1& grc2_gate,
      trading_sim::Grc2JournalBindingV1 binding,
      std::filesystem::path outbox_path,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const execution_flow::DurableSourceManifestV1& manifest)
      :state_(state),grc1_gate_(grc1_gate),grc1_worker_(grc1_worker),
       storage_(storage),projection_(projection),grc2_gate_(grc2_gate),
       binding_(binding),outbox_path_(std::move(outbox_path)),
       registry_(registry),manifest_(manifest),
       owner_(std::this_thread::get_id()) {}
  [[nodiscard]] CausalRecoveryStatusV1 recover(
      CausalRecoveryCaptureV1 capture=CausalRecoveryCaptureV1::Disabled) noexcept;
  // Owner-thread observation valid as of this completed recovery.
  [[nodiscard]] const CausalSettlementEvidenceBatchV1* settlement_evidence()
      const noexcept {
    return owner_==std::this_thread::get_id() && completed_ && settlement_evidence_
        ? &*settlement_evidence_ : nullptr;
  }
  // Replayed evidence may identify a late report or a persisted Unknown.
  // It cannot authorize Ready or a fresh Gateway handoff.
  [[nodiscard]] std::optional<Grc2RoutePermitV1> recovered_route_permit(
      std::uint64_t grc2_sequence) const noexcept {
    if (owner_!=std::this_thread::get_id() || !completed_ || !grc2_sequence ||
        grc2_sequence>recovered_permits_.size()) return std::nullopt;
    return recovered_permits_[grc2_sequence-1];
  }
};

} // namespace gtrader::execution_projection
