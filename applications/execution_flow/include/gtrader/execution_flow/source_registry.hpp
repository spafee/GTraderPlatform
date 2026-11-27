#pragma once

#include <gtrader/execution_flow/durable_pair_recovery.hpp>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <vector>

namespace gtrader::execution_flow {

enum class SourceRegistryOpenMode : std::uint8_t {
  CreateIfMissing, RecoverExisting
};
enum class SourceRegistryStatus : std::uint8_t {
  Ready, WriterBusy, IoError, CorruptJournal, MissingRegistry,
  SourceMismatch
};

struct RegisteredIngressSourceV1 {
  execution::IngressStreamV1 stream{};
  std::filesystem::path path;
  std::uint64_t device{};
  std::uint64_t inode{};
};

// Local append-only stream-to-WAL registry. Register an open healthy journal
// before exposing a route that may reference it.
class DurableIngressSourceRegistry {
  std::filesystem::path path_;
  int descriptor_{-1};
  bool healthy_{};
  SourceRegistryStatus status_{SourceRegistryStatus::IoError};
  std::vector<RegisteredIngressSourceV1> sources_;

  void fail(SourceRegistryStatus status) noexcept;
  void recover(SourceRegistryOpenMode mode);

public:
  explicit DurableIngressSourceRegistry(
      std::filesystem::path path,
      SourceRegistryOpenMode mode=SourceRegistryOpenMode::CreateIfMissing);
  ~DurableIngressSourceRegistry();
  DurableIngressSourceRegistry(const DurableIngressSourceRegistry&)=delete;
  DurableIngressSourceRegistry& operator=(const DurableIngressSourceRegistry&)=delete;

  [[nodiscard]] bool healthy() const noexcept { return healthy_; }
  [[nodiscard]] bool path_identity_matches() const noexcept;
  [[nodiscard]] SourceRegistryStatus status() const noexcept { return status_; }
  [[nodiscard]] const std::vector<RegisteredIngressSourceV1>& sources()
      const noexcept { return sources_; }
  [[nodiscard]] bool register_source(
      const execution::ExecutionIngressJournal& ingress);
};

using OpenedIngressSourcesV1=
    std::vector<std::unique_ptr<execution::ExecutionIngressJournal>>;

// Own all recovered journal locks through the caller's snapshot or scan.
[[nodiscard]] std::optional<OpenedIngressSourcesV1> open_registered_sources(
    const DurableIngressSourceRegistry& registry);

// Preflight every registered WAL before applying any pair. A missing,
// replaced, corrupt or locked source fails the whole scan closed.
[[nodiscard]] PairDirectoryScan reconcile_registered_pair_directory(
    const std::filesystem::path& pairs_directory,
    oms::DurableReservationLedger& oms,
    const DurableIngressSourceRegistry& registry);

} // namespace gtrader::execution_flow
