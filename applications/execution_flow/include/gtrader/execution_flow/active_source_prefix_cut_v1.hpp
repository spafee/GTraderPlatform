#pragma once

#include <gtrader/execution_flow/source_registry.hpp>

#include <cstdint>
#include <filesystem>
#include <optional>

namespace gtrader::execution_flow {

// Exact covered GTW6 byte prefix for a still-active registered source.
// This only proves byte identity; callers must also verify classification
// and correction evidence before treating the prefix as economic history.
struct ActiveSourcePrefixCutV1 {
  execution::IngressStreamV1 stream{};
  std::filesystem::path path;
  std::uint64_t device{},inode{},byte_size{};
  std::uint32_t crc32{};
  std::uint64_t durable_sequence{},classified_sequence{};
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
