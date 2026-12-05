#pragma once

#include <gtrader/execution_projection/partition_storage_owner_v1.hpp>
#include <gtrader/execution_flow/source_manifest.hpp>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <vector>

namespace gtrader::execution_projection {

// Build this factory before starting an Ingress worker, then pass it as the
// worker hook. The Risk and OMS writers are opened inside the Ingress storage
// thread, verified against the exact source there, and closed when it stops.
[[nodiscard]] execution::AsyncIngressCancelVerifierFactoryV1
make_durable_cancel_verifier_factory_v1(
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    std::filesystem::path risk_path,
    std::filesystem::path oms_path);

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

// Recovery uses exactly the configured GTC2/GTR2 files and borrows Ingress
// from the calling worker. Cancel and correction share the same Risk/OMS
// writer locks. All locations required by the Risk log must be provided.
[[nodiscard]] RecoveredEvidenceVerifiersFactoryV1
make_durable_recovery_verifiers_factory_v1(
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    std::filesystem::path risk_path,std::filesystem::path oms_path,
    std::vector<DurableCorrectionRecoveryLocationV1> corrections);

} // namespace gtrader::execution_projection
