#pragma once

#include <gtrader/oms/reservation_ledger.hpp>
#include <gtrader/runtime/fixed_index_v1.hpp>
#include <gtrader/risk/quantity_risk_types_v1.hpp>
#include <gtrader/execution/fact_ledger.hpp>
#include <gtrader/execution/correction_v2.hpp>

#include <cstddef>
#include <cstdint>
#include <atomic>
#include <optional>
#include <thread>
#include <vector>

namespace family_admission { class OfflineSeries; }

namespace gtrader::client::v1 { class OfflineTraderImpl; }

namespace gtrader::execution_projection {
class InMemoryExecutionV1;
class MemoryBusinessGroupV1;
class ContinuousTradingV1;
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

namespace detail {
// A gate may freeze admissions without advancing the business generation.
// These fields are private preparation evidence, never journal payload.
struct PreparationOriginV1 {
  std::uint64_t instance{},generation{};
  const PreallocatedRiskOmsV1* owner{};
  bool causal_frozen{};
  bool operator==(const PreparationOriginV1&) const noexcept =default;
};
}

class PreparedTradeV1 {
  friend class PreallocatedRiskOmsV1;
  detail::PreparationOriginV1 origin_{};
  BoundTradeV1 trade_{};
  TradeApplyStatusV1 status_{TradeApplyStatusV1::Invalid};
  std::size_t limit_slot_{},order_slot_{},hold_slot_{},
      position_slot_{},execution_slot_{};
public:
  [[nodiscard]] TradeApplyStatusV1 status() const noexcept { return status_; }
};

class PreparedRiskOmsV1 {
  friend class PreallocatedRiskOmsV1;
  detail::PreparationOriginV1 origin_{};
  RiskOmsCommandV1 command_{};
  RiskOmsResultV1 result_{};
  std::size_t limit_slot_{},order_slot_{},hold_slot_{},receipt_slot_{};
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
  detail::PreparationOriginV1 origin_{};
  execution::ExecutionCorrectionV2 correction_{};
  CorrectionApplyStatusV1 status_{CorrectionApplyStatusV1::Invalid};
  std::uint64_t effective_lots_{};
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
  friend class ::family_admission::OfflineSeries;
  friend class execution_projection::InMemoryExecutionV1;
  friend class execution_projection::MemoryBusinessGroupV1;
  friend class gtrader::client::v1::OfflineTraderImpl;
  // The group owns the sole dispatch flag and has verified no delivery.
  bool withdraw_unsent(std::uint64_t tenant,std::uint64_t reservation,std::uint64_t lots) noexcept;
  // Only the grouped owner has the complete ordered event/revision index.
  PreparedCorrectionV1 prepare_revision(const execution::ExecutionCorrectionV2&,
      std::uint64_t token,bool ordered) const noexcept;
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
  struct HoldSlot {
    std::uint64_t tenant{},reservation{};
    oms::ReservationView view{};
    std::optional<contracts::ExternalCancelConfirmedV1> cancel_fact;
    std::size_t receipt_slot{};
    bool used{};
  };
  struct ReceiptSlot {
    RiskOmsCommandV1 command{};
    RiskOmsResultV1 result{};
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
  };
  std::vector<LimitSlot> limits_;
  std::vector<OrderSlot> orders_;
  const std::size_t admission_capacity_;
  std::vector<HoldSlot> holds_;
  std::vector<ReceiptSlot> receipts_;
  std::vector<PositionSlot> positions_;
  std::vector<ExecutionSlot> executions_;
  // Slot identities survive terminal status and corrections. Each table
  // has space for at most one entry per source slot, including rejections.
  runtime::FixedIndexV1<3> limit_index_,position_index_;
  runtime::FixedIndexV1<2> order_index_,hold_index_,risk_command_index_,
      oms_command_index_,intent_index_,cancel_request_index_;
  runtime::FixedIndexV1<4> execution_index_,trade_event_index_,
      cancel_ack_index_,cancel_event_index_,correction_index_;
  runtime::FixedIndexV1<5> correction_source_index_;
  friend class gtrader::execution_projection::ContinuousTradingV1;
  std::thread::id owner_{};
  const std::uint64_t instance_;
  std::uint64_t generation_{1},next_token_{1},first_token_{1};
  std::atomic<bool> valid_{};
  bool sealed_{},token_exhausted_{},grc1_pending_{},
      causal_transition_frozen_{},unbound_correction_applied_{};
  // Low bits count in-flight simulation claims; high bit permanently revokes
  // GRC1 route authority before the first applied fill.
  std::atomic<std::uint32_t> route_claim_state_{};
  [[nodiscard]] bool on_owner() const noexcept;
  // One owner-only lookup of both sides of the reservation. Return values,
  // never pointers into slots that the next command can mutate.
  struct OrderQuantities {
    std::uint64_t reserved,executed;
  };
  [[nodiscard]] std::optional<OrderQuantities> order_quantities(
      std::uint64_t tenant,std::uint64_t reservation,std::uint64_t order) const noexcept;
  [[nodiscard]] detail::PreparationOriginV1 preparation_origin() const noexcept {
    return {instance_,generation_,this,causal_transition_frozen_};
  }
  [[nodiscard]] const ReceiptSlot* admission_receipt(std::uint64_t token) const noexcept;
  [[nodiscard]] CancelApplyStatusV1 apply_cancel_impl(
      const contracts::ExternalCancelConfirmedV1& fact,bool credential) noexcept;
  [[nodiscard]] PreparedRiskOmsV1 prepare_impl(
      const RiskOmsCommandV1& command,bool causal) const noexcept;
  [[nodiscard]] PreparedRiskOmsV1 prepare_causal(
      const RiskOmsCommandV1& command) const noexcept;
  [[nodiscard]] std::optional<RiskOmsResultV1> original_result_for(
      const RiskOmsCommandV1& command) const noexcept;
  // Only the protected memory owner may reserve a second, replay-only
  // generation. Public Risk/OMS and durable users keep the original limit.
  struct ReplayCapacity {
    std::size_t lots,orders=65536,executions=65536;
  };
  PreallocatedRiskOmsV1(ReplayCapacity replay,std::size_t limit_capacity,
      std::size_t order_capacity,std::size_t admission_capacity,
      std::size_t hold_capacity,std::size_t receipt_capacity,
      std::uint64_t first_token,std::size_t execution_capacity,std::size_t position_capacity);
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
