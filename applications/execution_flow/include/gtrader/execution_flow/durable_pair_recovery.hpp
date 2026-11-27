#pragma once

#include <gtrader/execution_flow/confirmed_pair.hpp>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <vector>

namespace gtrader::execution_flow {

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

enum class PairRecoveryStatus : std::uint8_t {
  Ready, WriterBusy, IoError, CorruptJournal, MissingBinding, BindingMismatch
};
enum class PairOpenMode : std::uint8_t { CreateIfMissing, RecoverExisting };

// Single-pair offline recovery prototype. Register before exposing the route.
class DurablePairRecovery {
  std::filesystem::path path_;
  int descriptor_{-1};
  bool healthy_{};
  bool checkpointed_{};
  PairRecoveryStatus status_{PairRecoveryStatus::IoError};
  PairBindingV1 binding_{};
  std::optional<PairBindingV2> scoped_binding_;
  std::uint16_t version_{1};

  void fail(PairRecoveryStatus status) noexcept;
  void initialize(const std::optional<PairBindingV1>& requested,
                  const std::optional<PairBindingV2>& scoped,
                  PairOpenMode mode);
  void recover(const std::optional<PairBindingV1>& requested,
               const std::optional<PairBindingV2>& scoped);
  [[nodiscard]] FlowStatus finish_reconcile(FlowStatus result);

public:
  explicit DurablePairRecovery(
      std::filesystem::path path,
      std::optional<PairBindingV1> requested = std::nullopt,
      PairOpenMode mode = PairOpenMode::CreateIfMissing);
  DurablePairRecovery(std::filesystem::path path, PairBindingV2 requested,
                      PairOpenMode mode = PairOpenMode::CreateIfMissing);
  ~DurablePairRecovery();
  DurablePairRecovery(const DurablePairRecovery&) = delete;
  DurablePairRecovery& operator=(const DurablePairRecovery&) = delete;

  [[nodiscard]] bool healthy() const noexcept { return healthy_; }
  [[nodiscard]] bool checkpointed() const noexcept { return checkpointed_; }
  [[nodiscard]] PairRecoveryStatus recovery_status() const noexcept {
    return status_;
  }
  [[nodiscard]] const PairBindingV1& binding() const noexcept { return binding_; }
  [[nodiscard]] const std::optional<PairBindingV2>& scoped_binding() const noexcept {
    return scoped_binding_;
  }
  [[nodiscard]] FlowStatus reconcile(
      oms::DurableReservationLedger& oms,
      const execution::ExecutionIngressJournal& ingress);
  [[nodiscard]] FlowStatus reconcile(
      oms::DurableReservationLedger& oms,
      const execution::ExecutionIngressJournal& buy_ingress,
      const execution::ExecutionIngressJournal& sell_ingress);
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

} // namespace gtrader::execution_flow
