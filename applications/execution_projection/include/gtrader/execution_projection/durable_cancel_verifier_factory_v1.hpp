#pragma once

#include <gtrader/trading_sim/grc2_source_witness_v1.hpp>

#include <gtrader/execution_projection/ingress_projection_bridge_v1.hpp>
#include <gtrader/execution_flow/source_manifest.hpp>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <vector>

namespace gtrader::execution_projection {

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
  explicit RecoveredEvidenceVerifiersFactoryV1(Function factory)
      :factory_(std::move(factory)) {}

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

// Explicit command binding for a cancel the offline worker may reconcile.
struct DurableCancelAuthorizationV1 {
  contracts::ExternalCancelConfirmedV1 fact;
  std::uint64_t source_epoch{},risk_token{},oms_command_id{};
};

// Build this factory before starting an Ingress worker, then pass it as the
// worker hook. The Risk and OMS writers are opened inside the Ingress storage
// thread, verified against the exact source there, and closed when it stops.
[[nodiscard]] execution::AsyncIngressCancelVerifierFactoryV1
make_durable_cancel_verifier_factory_v1(
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    std::filesystem::path risk_path,
    std::filesystem::path oms_path,
    std::vector<DurableCancelAuthorizationV1> cancels={});

struct DurableCorrectionRecoveryLocationV1 {
  std::filesystem::path journal_path;
  std::filesystem::path checkpoint_path;
  struct ResumeAuthorization {
    execution::ExecutionCorrectionV2 event;
    std::uint64_t risk_token{};
    std::uint64_t oms_command_id{};
  };
  // Optional restart-stable authorization supplied by the offline caller.
  std::optional<ResumeAuthorization> resume{};
};

// Restart-stable OMS command for a live fill. Risk token and reservation are
// obtained independently from the verified route.
struct DurableFillAuthorizationV1 {
  execution::SourceEventKeyV2 source;
  std::uint64_t producer_sequence{},plan_id{},venue_id{},venue_session_id{};
  std::uint64_t execution_id{},oms_command_id{};
};

// Recovery uses exactly the configured GTC2/GTR2 files and borrows Ingress
// from the calling worker. Cancel and correction share the same Risk/OMS
// writer locks. All locations required by the Risk log must be provided.
[[nodiscard]] RecoveredEvidenceVerifiersFactoryV1
make_durable_recovery_verifiers_factory_v1(
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    std::filesystem::path risk_path,std::filesystem::path oms_path,
    std::vector<DurableCorrectionRecoveryLocationV1> corrections,
    std::vector<DurableFillAuthorizationV1> fills={},
    std::vector<DurableCancelAuthorizationV1> cancels={});

} // namespace gtrader::execution_projection
