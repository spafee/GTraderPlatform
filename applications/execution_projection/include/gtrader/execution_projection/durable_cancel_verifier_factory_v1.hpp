#pragma once

#include <gtrader/execution_projection/partition_storage_owner_v1.hpp>
#include <gtrader/execution_flow/source_manifest.hpp>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <vector>

namespace gtrader::execution_projection {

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
