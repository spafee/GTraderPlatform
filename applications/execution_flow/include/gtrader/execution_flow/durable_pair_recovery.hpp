#pragma once

#include <gtrader/execution_flow/confirmed_pair.hpp>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <vector>

namespace gtrader::execution_flow {

class DurableInternalPairRouteV1;
class DurableIngressSourceRegistry;

struct PairBindingV1 {
  AdmittedPairV1 admitted{};
  runtime::EventIdentityV1 buy_event{};
  runtime::EventIdentityV1 sell_event{};
  std::uint64_t command_id{};
};
struct PairBindingV2 {
  PairBindingV1 pair{};
  std::uint64_t buy_epoch{};
  std::uint64_t sell_epoch{};
};
struct PairBindingV3 {
  PairBindingV2 scoped{};
  std::uint64_t route_decision_id{};
  std::uint64_t source_registry_device{};
  std::uint64_t source_registry_inode{};
  std::uint64_t source_registry_bytes{};
  std::uint32_t source_registry_crc32{};
  std::uint64_t source_registry_count{};
  std::uint64_t route_file_device{};
  std::uint64_t route_file_inode{};
  std::uint64_t route_file_bytes{};
  std::uint32_t route_file_crc32{};
};

// Canonical binding frame used by the independent EMS route decision.
[[nodiscard]] std::vector<std::uint8_t> pair_binding_v3_frame(
    const PairBindingV3& binding);
[[nodiscard]] std::optional<PairBindingV3> parse_pair_binding_v3_frame(
    const std::vector<std::uint8_t>& bytes);

enum class PairRecoveryStatus : std::uint8_t {
  Ready, WriterBusy, IoError, CorruptJournal, MissingBinding, BindingMismatch
};
enum class PairOpenMode : std::uint8_t {
  CreateIfMissing, RecoverExisting, InspectExistingReadOnly
};

// Single-pair offline recovery prototype. Register before exposing the route.
class DurablePairRecovery {
  std::filesystem::path path_;
  int descriptor_{-1};
  bool healthy_{};
  bool read_only_{};
  bool checkpointed_{};
  PairRecoveryStatus status_{PairRecoveryStatus::IoError};
  PairBindingV1 binding_{};
  std::optional<PairBindingV2> scoped_binding_;
  std::optional<PairBindingV3> route_binding_;
  std::uint16_t version_{1};

  void fail(PairRecoveryStatus status) noexcept;
  void initialize(const std::optional<PairBindingV1>& requested,
                  const std::optional<PairBindingV2>& scoped,
                  const std::optional<PairBindingV3>& routed,
                  PairOpenMode mode);
  void recover(const std::optional<PairBindingV1>& requested,
               const std::optional<PairBindingV2>& scoped,
               const std::optional<PairBindingV3>& routed);
  [[nodiscard]] bool binding_prefix_matches() const;
  [[nodiscard]] bool verifies_routed_checkpoint(
      const PairBindingV3& evidence,
      const oms::DurableReservationLedger& oms,
      const execution::ExecutionIngressJournal& buy_ingress,
      const execution::ExecutionIngressJournal& sell_ingress,
      const DurableIngressSourceRegistry& registry,
      const DurableInternalPairRouteV1& route) const;
  [[nodiscard]] FlowStatus finish_reconcile(FlowStatus result);

public:
  explicit DurablePairRecovery(
      std::filesystem::path path,
      std::optional<PairBindingV1> requested = std::nullopt,
      PairOpenMode mode = PairOpenMode::CreateIfMissing);
  DurablePairRecovery(std::filesystem::path path, PairBindingV2 requested,
                      PairOpenMode mode = PairOpenMode::CreateIfMissing);
  DurablePairRecovery(std::filesystem::path path, PairBindingV3 requested,
                      PairOpenMode mode = PairOpenMode::CreateIfMissing);
  ~DurablePairRecovery();
  DurablePairRecovery(const DurablePairRecovery&) = delete;
  DurablePairRecovery& operator=(const DurablePairRecovery&) = delete;

  [[nodiscard]] bool healthy() const noexcept { return healthy_; }
  [[nodiscard]] const std::filesystem::path& path() const noexcept {
    return path_;
  }
  [[nodiscard]] bool checkpointed() const noexcept { return checkpointed_; }
  [[nodiscard]] std::uint16_t version() const noexcept { return version_; }
  [[nodiscard]] PairRecoveryStatus recovery_status() const noexcept {
    return status_;
  }
  [[nodiscard]] const PairBindingV1& binding() const noexcept { return binding_; }
  [[nodiscard]] const std::optional<PairBindingV2>& scoped_binding() const noexcept {
    return scoped_binding_;
  }
  [[nodiscard]] const std::optional<PairBindingV3>& route_binding() const noexcept {
    return route_binding_;
  }
  // Read-only proof for a completed V3 pair; does not append or replay OMS.
  [[nodiscard]] bool verifies_checkpoint(
      const oms::DurableReservationLedger& oms,
      const execution::ExecutionIngressJournal& buy_ingress,
      const execution::ExecutionIngressJournal& sell_ingress,
      const DurableIngressSourceRegistry& registry,
      const DurableInternalPairRouteV1& route) const;
  // Verify an already applied V1/V2 checkpoint against an independently
  // retained EMS decision and its original cut. Does not apply or migrate it.
  [[nodiscard]] bool verifies_legacy_checkpoint(
      const PairBindingV3& archived_evidence,
      const oms::DurableReservationLedger& oms,
      const execution::ExecutionIngressJournal& buy_ingress,
      const execution::ExecutionIngressJournal& sell_ingress,
      const DurableIngressSourceRegistry& registry,
      const DurableInternalPairRouteV1& route) const;
  [[nodiscard]] FlowStatus reconcile(
      oms::DurableReservationLedger& oms,
      const execution::ExecutionIngressJournal& ingress);
  [[nodiscard]] FlowStatus reconcile(
      oms::DurableReservationLedger& oms,
      const execution::ExecutionIngressJournal& buy_ingress,
      const execution::ExecutionIngressJournal& sell_ingress);
  [[nodiscard]] FlowStatus reconcile(
      oms::DurableReservationLedger& oms,
      const execution::ExecutionIngressJournal& buy_ingress,
      const execution::ExecutionIngressJournal& sell_ingress,
      const DurableIngressSourceRegistry& registry,
      const DurableInternalPairRouteV1& route);
};

[[nodiscard]] std::filesystem::path pair_binding_path(
    const std::filesystem::path& directory,
    std::uint64_t tenant_id, std::uint64_t command_id);
[[nodiscard]] std::filesystem::path pair_binding_path(
    const std::filesystem::path& directory, const PairBindingV1& binding);

struct PairDirectoryEntry {
  std::filesystem::path path;
  PairRecoveryStatus recovery_status{PairRecoveryStatus::IoError};
  std::optional<FlowStatus> flow_status;
  bool checkpointed{};
};
struct PairDirectoryScan {
  bool scanned{};
  std::vector<PairDirectoryEntry> entries;
};

// Enumerate one local directory before applying any pair. A failed scan
// applies none; individual corrupt bindings remain visible in the report.
[[nodiscard]] PairDirectoryScan reconcile_pair_directory(
    const std::filesystem::path& directory,
    oms::DurableReservationLedger& oms,
    const execution::ExecutionIngressJournal& ingress);
[[nodiscard]] PairDirectoryScan reconcile_pair_directory(
    const std::filesystem::path& directory,
    oms::DurableReservationLedger& oms,
    const std::vector<std::reference_wrapper<
        const execution::ExecutionIngressJournal>>& sources);
[[nodiscard]] PairDirectoryScan reconcile_pair_directory(
    const std::filesystem::path& directory,
    oms::DurableReservationLedger& oms,
    const std::vector<std::reference_wrapper<
        const execution::ExecutionIngressJournal>>& sources,
    const DurableIngressSourceRegistry& registry,
    const std::filesystem::path& route_directory);

} // namespace gtrader::execution_flow
