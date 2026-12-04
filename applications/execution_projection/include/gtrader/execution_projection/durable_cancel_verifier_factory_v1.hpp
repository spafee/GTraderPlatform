#pragma once

#include <gtrader/execution/async_ingress_worker_v1.hpp>
#include <gtrader/execution_flow/source_manifest.hpp>

#include <filesystem>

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

} // namespace gtrader::execution_projection
