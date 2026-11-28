#pragma once

#include <gtrader/execution_flow/source_registry.hpp>

#include <cstdint>
#include <filesystem>
#include <optional>

namespace gtrader::execution_flow {

// Exact GTW6 byte prefix for a still-active registered source. It does not
// bind a producer sequence to this byte offset. Callers must independently
// prove that boundary, classification and correction evidence before using
// it as economic history.
struct ActiveSourcePrefixCutV1 {
  execution::IngressStreamV1 stream{};
  std::filesystem::path path;
  std::uint64_t device{},inode{},byte_size{};
  std::uint32_t crc32{};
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
