#pragma once
#include <gtrader/runtime/retirement_publication_fence.hpp>

#include <gtrader/execution_flow/durable_pair_recovery.hpp>
#include <gtrader/execution/ingress_journal.hpp>

#include <cstdint>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <mutex>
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

enum class SourceCutMatchMode : std::uint8_t { Exact, Prefix };

// GTS1's immutable observed prefix. Prefix verification only preserves
// historical evidence; it does not certify the current active source set.
struct SourceRegistryCutV1 {
  std::uint16_t version{1};
  std::uint64_t device{},inode{},byte_size{};
  std::uint32_t prefix_crc32{};
  std::vector<RegisteredIngressSourceV1> sources;
};

// Local append-only stream-to-WAL registry. Register an open healthy journal
// before exposing a route that may reference it.
class DurableIngressSourceRegistry : private runtime::ForkBoundOwnerV1 {
  std::filesystem::path path_;
  int descriptor_{-1};
  bool healthy_{};
  SourceRegistryStatus status_{SourceRegistryStatus::IoError};
  std::vector<RegisteredIngressSourceV1> sources_;
  mutable std::mutex cut_mutex_;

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
  [[nodiscard]] const std::filesystem::path& path() const noexcept {
    return path_;
  }
  [[nodiscard]] std::optional<std::pair<std::uint64_t,std::uint64_t>>
  file_identity() const noexcept;
  [[nodiscard]] SourceRegistryStatus status() const noexcept { return status_; }
  [[nodiscard]] const std::vector<RegisteredIngressSourceV1>& sources()
      const noexcept { return sources_; }
  // Local membership backed by the bytes of the held registry descriptor.
  [[nodiscard]] std::optional<std::vector<RegisteredIngressSourceV1>>
  validated_registrations() const;
  [[nodiscard]] bool register_source(
      const execution::ExecutionIngressJournal& ingress);
  [[nodiscard]] std::optional<SourceRegistryCutV1> capture_cut() const;
  [[nodiscard]] bool verify_cut(const SourceRegistryCutV1& cut,
                                SourceCutMatchMode mode) const;
};

using OpenedIngressSourcesV1=
    std::vector<std::unique_ptr<execution::ExecutionIngressJournal>>;

enum class RegisteredSourceOpenStatusV1 : std::uint8_t {
  OpenedAllRegistered, RegistryUnavailable, MissingSource,
  IdentityMismatch, WriterBusy, CorruptJournal, UnsupportedJournal,
  BusinessConflict, IoError
};
struct RegisteredSourceOpenResultV1 {
  RegisteredSourceOpenStatusV1 status{
      RegisteredSourceOpenStatusV1::RegistryUnavailable};
  std::optional<std::size_t> source_index;
  std::optional<OpenedIngressSourcesV1> sources;
};

// Reports why the local GTS1 set could not all be opened; never returns a
// partial collection. This is not external venue-partition completeness.
[[nodiscard]] RegisteredSourceOpenResultV1
open_registered_sources_observed(
    const DurableIngressSourceRegistry& registry,
    execution::IngressReconciliationVerifierV1 reconciliation_verifier={},
    std::function<bool(const execution::TradeReportV1&)> recovery_admission={});

// Own all recovered journal locks through the caller's snapshot or scan.
[[nodiscard]] std::optional<OpenedIngressSourcesV1> open_registered_sources(
    const DurableIngressSourceRegistry& registry,
    execution::IngressReconciliationVerifierV1 reconciliation_verifier={},
    std::function<bool(const execution::TradeReportV1&)> recovery_admission={});

// Reopen every registered WAL with the supplied recovery authority. Recheck
// witness and admission policies, then compare every observed WAL with disk
// before applying a pair.
[[nodiscard]] PairDirectoryScan reconcile_registered_pair_directory(
    const std::filesystem::path& pairs_directory,
    oms::DurableReservationLedger& oms,
    const DurableIngressSourceRegistry& registry,
    execution::IngressReconciliationVerifierV1 reconciliation_verifier={},
    std::function<bool(const execution::TradeReportV1&)> recovery_admission={});
[[nodiscard]] PairDirectoryScan reconcile_registered_pair_directory(
    const std::filesystem::path& pairs_directory,
    oms::DurableReservationLedger& oms,
    const DurableIngressSourceRegistry& registry,
    const std::filesystem::path& route_directory,
    execution::IngressReconciliationVerifierV1 reconciliation_verifier={},
    std::function<bool(const execution::TradeReportV1&)> recovery_admission={});

} // namespace gtrader::execution_flow
