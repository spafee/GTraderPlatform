#pragma once

#include <gtrader/oms/reservation_ledger.hpp>
#include <gtrader/risk/quantity_risk_types_v1.hpp>
#include <gtrader/execution/fact_ledger.hpp>
#include <gtrader/execution/correction_v2.hpp>

#include <cstddef>
#include <cstdint>
#include <atomic>
#include <optional>
#include <thread>
#include <vector>

namespace gtrader::execution_projection {
class Grc2CommitGateV1;
class InMemoryExecutionV1;
class CausalRecoveryV1;
}

namespace gtrader::trading_sim {

enum class RiskOmsStatusV1 : std::uint8_t {
  // These numeric codes are persisted by GRC1; append only.
  Ready=0,Applied=1,Replay=2,Invalid=3,MissingLimit=4,MissingOrder=5,
  StaleRevision=6,ScopeMismatch=7,LimitExceeded=8,NoCapacity=9,
  ReservationExists=10,IdempotencyConflict=11,Backpressure=12,
  TokenExhausted=13,WrongThread=14,Unsealed=15,StalePrepared=16,
  CausalCutRequired=17
};

// The caller must supply this binding from a durable HandoffUnknown route
// record. This value alone does not prove durability or authorize a send.
struct BoundTradeV1 {
  execution::TradeReportV1 report{};
  std::uint64_t route_plan_id{},expected_venue_session_id{};
  std::uint64_t risk_token{},reservation_id{};
  // Bound by the storage resolver to the exact durable Ingress source epoch.
  execution::SourceEventKeyV2 source_key{};
};

enum class TradeApplyStatusV1 : std::uint8_t {
  Ready,Applied,Replay,Invalid,Unsealed,WrongThread,StalePrepared,
  MissingAdmission,ScopeMismatch,Overfill,Backpressure,
  IdempotencyConflict,ArithmeticOverflow,Grc1Pending,ClaimInFlight
};

enum class CancelRequestStatusV1 : std::uint8_t {
  Accepted,Replay,Invalid,WrongThread,MissingReservation,AlreadyFinal,Conflict,
  Backpressure
};
enum class CancelApplyStatusV1 : std::uint8_t {
  Applied,Replay,Invalid,WrongThread,MissingReservation,NotPending,
  StaleResidual,Conflict,Backpressure
};
enum class CorrectionApplyStatusV1 : std::uint8_t {
  Ready,Applied,Replay,Invalid,WrongThread,StalePrepared,MissingExecution,
  ScopeMismatch,AuthorizedQuantityExceeded,
  IdempotencyConflict,OldRevision,Overfill,Backpressure,ArithmeticOverflow
};

struct RiskOmsCommandV1 {
  std::uint64_t risk_command_id{},oms_command_id{};
  contracts::ExecutionIntentV1 intent{};
  std::uint64_t order_id{},order_revision{},reservation_id{};
};

struct RiskOmsResultV1 {
  RiskOmsStatusV1 status{RiskOmsStatusV1::Invalid};
  std::optional<risk::AdmissionV1> admission;
  std::optional<oms::ReservationView> hold;
};

class PreallocatedRiskOmsV1;

class PreparedTradeV1 {
  friend class PreallocatedRiskOmsV1;
  const PreallocatedRiskOmsV1* owner_{};
  BoundTradeV1 trade_{};
  TradeApplyStatusV1 status_{TradeApplyStatusV1::Invalid};
  std::uint64_t generation_{};
  std::size_t limit_slot_{},order_slot_{},hold_slot_{},
      position_slot_{},execution_slot_{};
public:
  [[nodiscard]] TradeApplyStatusV1 status() const noexcept { return status_; }
};

class PreparedRiskOmsV1 {
  friend class PreallocatedRiskOmsV1;
  const PreallocatedRiskOmsV1* owner_{};
  RiskOmsCommandV1 command_{};
  RiskOmsResultV1 result_{};
  std::uint64_t generation_{};
  std::size_t limit_slot_{},order_slot_{},admission_slot_{},
      hold_slot_{},receipt_slot_{};
  bool recordable_{};
  std::optional<std::uint64_t> prospective_token_;
public:
  [[nodiscard]] RiskOmsStatusV1 status() const noexcept {
    return result_.status;
  }
  [[nodiscard]] bool recordable() const noexcept {
    return recordable_;
  }
  [[nodiscard]] std::optional<std::uint64_t>
  prospective_token() const noexcept {
    return prospective_token_;
  }
};

class PreparedCorrectionV1 {
  friend class PreallocatedRiskOmsV1;
  const PreallocatedRiskOmsV1* owner_{};
  execution::ExecutionCorrectionV2 correction_{};
  CorrectionApplyStatusV1 status_{CorrectionApplyStatusV1::Invalid};
  std::uint64_t generation_{},effective_lots_{};
  std::size_t limit_slot_{},order_slot_{},hold_slot_{},position_slot_{},
      execution_slot_{};
  std::uint64_t consume_active_{},consume_cancelled_{},restore_lots_{};
  std::int64_t next_position_lots_{};
public:
  [[nodiscard]] CorrectionApplyStatusV1 status() const noexcept {
    return status_;
  }
};

// One owner-thread, volatile simulation authority. No durable commit ACK or
// Gateway send authority is implied by an Applied result.
class PreallocatedRiskOmsV1 {
  friend class CommitGateV1;
  friend class execution_projection::Grc2CommitGateV1;
  friend class execution_projection::InMemoryExecutionV1;
  friend class execution_projection::CausalRecoveryV1;
  static constexpr std::uint32_t kRouteFrozen=1U<<31;
  struct LimitSlot {
    risk::QuantityRiskScopeV1 scope{};
    std::uint64_t maximum{},reserved{};
    bool used{};
  };
  struct OrderSlot {
    oms::View view{};
    bool used{};
  };
  struct AdmissionSlot {
    risk::AdmissionV1 admission{};
    bool used{};
  };
  struct HoldSlot {
    std::uint64_t tenant{},reservation{};
    oms::ReservationView view{};
    std::optional<contracts::ExternalCancelConfirmedV1> cancel_fact;
    bool used{};
  };
  struct ReceiptSlot {
    RiskOmsCommandV1 command{};
    RiskOmsResultV1 result{};
    bool used{};
  };
  struct PositionSlot {
    std::uint64_t tenant{},account{},instrument{};
    std::int64_t lots{};
    bool used{};
  };
  struct ExecutionSlot {
    BoundTradeV1 trade{};
    std::optional<execution::ExecutionCorrectionV2> correction;
    std::uint64_t effective_lots{};
    bool used{};
  };
  std::vector<LimitSlot> limits_;
  std::vector<OrderSlot> orders_;
  std::vector<AdmissionSlot> admissions_;
  std::vector<HoldSlot> holds_;
  std::vector<ReceiptSlot> receipts_;
  std::vector<PositionSlot> positions_;
  std::vector<ExecutionSlot> executions_;
  std::thread::id owner_{};
  std::uint64_t generation_{1},next_token_{1},first_token_{1};
  bool valid_{},sealed_{},token_exhausted_{},grc1_pending_{},
      causal_transition_frozen_{},unbound_correction_applied_{};
  // Low bits count in-flight Outbox claims; high bit permanently revokes
  // GRC1 route authority before the first applied fill.
  std::atomic<std::uint32_t> route_claim_state_{};
  [[nodiscard]] bool on_owner() const noexcept;
  [[nodiscard]] PreparedRiskOmsV1 prepare_impl(
      const RiskOmsCommandV1& command,bool causal) const noexcept;
  [[nodiscard]] PreparedRiskOmsV1 prepare_causal(
      const RiskOmsCommandV1& command) const noexcept;
  [[nodiscard]] std::optional<RiskOmsResultV1> original_result_for(
      const RiskOmsCommandV1& command) const noexcept;
public:
  PreallocatedRiskOmsV1(std::size_t limit_capacity,
      std::size_t order_capacity,std::size_t admission_capacity,
      std::size_t hold_capacity,std::size_t receipt_capacity,
      std::uint64_t first_token=1,
      std::size_t execution_capacity=0,
      std::size_t position_capacity=0);
  PreallocatedRiskOmsV1(const PreallocatedRiskOmsV1&)=delete;
  PreallocatedRiskOmsV1& operator=(const PreallocatedRiskOmsV1&)=delete;
  [[nodiscard]] bool healthy() const noexcept { return valid_; }
  [[nodiscard]] bool preload_limit(risk::QuantityRiskScopeV1 scope,
      std::uint64_t maximum) noexcept;
  [[nodiscard]] bool preload_order(const oms::Order& order) noexcept;
  [[nodiscard]] bool seal() noexcept;
  [[nodiscard]] std::optional<std::uint64_t> preload_fingerprint(
      std::uint64_t partition,std::uint64_t epoch) const noexcept;
  [[nodiscard]] bool pristine_for_replay() const noexcept;
  [[nodiscard]] bool grc1_compatible() const noexcept;
  [[nodiscard]] PreparedRiskOmsV1 prepare(
      const RiskOmsCommandV1& command) const noexcept;
  [[nodiscard]] RiskOmsResultV1 apply(
      const PreparedRiskOmsV1& prepared) noexcept;
  [[nodiscard]] PreparedTradeV1 prepare_trade(
      const BoundTradeV1& trade) const noexcept;
  [[nodiscard]] TradeApplyStatusV1 apply_trade(
      const PreparedTradeV1& prepared) noexcept;
  // Applies one revision to volatile simulation state only. The caller must
  // obtain the ordered correction after durable Risk/OMS verification.
  [[nodiscard]] PreparedCorrectionV1 prepare_correction(
      const execution::ExecutionCorrectionV2& correction,
      std::uint64_t expected_risk_token=0) const noexcept;
  [[nodiscard]] CorrectionApplyStatusV1 apply_correction(
      const PreparedCorrectionV1& prepared) noexcept;
  [[nodiscard]] CancelRequestStatusV1 begin_external_cancel(
      std::uint64_t tenant,std::uint64_t reservation,
      std::uint64_t cancel_request_id) noexcept;
  [[nodiscard]] CancelApplyStatusV1 apply_external_cancel(
      const contracts::ExternalCancelConfirmedV1& fact) noexcept;
  // Credential path: preflight the exact route and residual before making a
  // pending-cancel mutation, so a rejected evidence value leaves no half-state.
  [[nodiscard]] CancelApplyStatusV1 apply_external_cancel_credential(
      const contracts::ExternalCancelConfirmedV1& fact) noexcept;
  [[nodiscard]] std::optional<std::uint64_t> reserved_lots(
      risk::QuantityRiskScopeV1 scope) const noexcept;
  [[nodiscard]] std::optional<oms::View> order_view(
      std::uint64_t tenant,std::uint64_t order) const noexcept;
  [[nodiscard]] std::optional<oms::ReservationView> hold_view(
      std::uint64_t tenant,std::uint64_t reservation) const noexcept;
  [[nodiscard]] std::optional<std::int64_t> position_lots(
      std::uint64_t tenant,std::uint64_t account,
      std::uint64_t instrument) const noexcept;
  [[nodiscard]] bool has_position_record(std::uint64_t tenant,
      std::uint64_t account,std::uint64_t instrument) const noexcept;
};

} // namespace gtrader::trading_sim
