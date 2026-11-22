#pragma once

#include <gtrader/execution_flow/confirmed_pair.hpp>

#include <cstdint>
#include <filesystem>
#include <optional>

namespace gtrader::execution_flow {

struct PairBindingV1 {
  AdmittedPairV1 admitted{};
  runtime::EventIdentityV1 buy_event{};
  runtime::EventIdentityV1 sell_event{};
  std::uint64_t command_id{};
};

enum class PairRecoveryStatus : std::uint8_t {
  Ready, WriterBusy, IoError, CorruptJournal, MissingBinding, BindingMismatch
};

// Single-pair offline recovery prototype. Register before exposing the route.
class DurablePairRecovery {
  std::filesystem::path path_;
  int descriptor_{-1};
  bool healthy_{};
  bool checkpointed_{};
  PairRecoveryStatus status_{PairRecoveryStatus::IoError};
  PairBindingV1 binding_{};

  void fail(PairRecoveryStatus status) noexcept;
  void recover(const std::optional<PairBindingV1>& requested);

public:
  explicit DurablePairRecovery(
      std::filesystem::path path,
      std::optional<PairBindingV1> requested = std::nullopt);
  ~DurablePairRecovery();
  DurablePairRecovery(const DurablePairRecovery&) = delete;
  DurablePairRecovery& operator=(const DurablePairRecovery&) = delete;

  [[nodiscard]] bool healthy() const noexcept { return healthy_; }
  [[nodiscard]] bool checkpointed() const noexcept { return checkpointed_; }
  [[nodiscard]] PairRecoveryStatus recovery_status() const noexcept {
    return status_;
  }
  [[nodiscard]] const PairBindingV1& binding() const noexcept { return binding_; }
  [[nodiscard]] FlowStatus reconcile(
      oms::DurableReservationLedger& oms,
      const execution::ExecutionIngressJournal& ingress);
};

} // namespace gtrader::execution_flow
