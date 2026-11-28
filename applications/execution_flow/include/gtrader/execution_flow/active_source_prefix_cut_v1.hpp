#pragma once

#include <gtrader/execution_flow/source_registry.hpp>

#include <cstdint>
#include <filesystem>
#include <optional>

namespace gtrader::execution_flow {

// Exact fully classified GTW6 byte prefix for a registered active source.
// The Ingress parser proves its sequence-to-frame boundary. Callers must
// still verify the underlying correction and consumer evidence.
struct ActiveSourcePrefixCutV1 {
  execution::IngressStreamV1 stream{};
  std::filesystem::path path;
  std::uint64_t device{},inode{},byte_size{};
  std::uint32_t crc32{};
  std::uint64_t classified_sequence{};
};

[[nodiscard]] std::optional<ActiveSourcePrefixCutV1>
capture_active_source_prefix_v1(
    const DurableIngressSourceRegistry& registry,
    const execution::ExecutionIngressJournal& ingress);

[[nodiscard]] bool verify_active_source_prefix_v1(
    const DurableIngressSourceRegistry& registry,
    const ActiveSourcePrefixCutV1& cut,
    const execution::ExecutionIngressJournal& ingress);

} // namespace gtrader::execution_flow
