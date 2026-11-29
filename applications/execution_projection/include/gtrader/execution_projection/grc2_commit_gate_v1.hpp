#pragma once

#include <gtrader/execution_projection/ingress_projection_bridge_v1.hpp>
#include <gtrader/execution_projection/partition_storage_owner_v1.hpp>

#include <cstdint>
#include <optional>
#include <thread>

namespace gtrader::execution_projection {
class CausalRecoveryV1;

enum class Grc2GateInitStatusV1 : std::uint8_t {
  Ready,AlreadyInitialized,WrongThread,InvalidBinding,StateMismatch,
  SourceMismatch,StorageUnavailable,RecoveryRequired
};
enum class Grc2GateSubmitStatusV1 : std::uint8_t {
  TransportAccepted,Busy,Backpressure,Replay,Unrecordable,StaleCut,
  Faulted,WrongThread
};
struct Grc2GateSubmitResultV1 {
  Grc2GateSubmitStatusV1 status{Grc2GateSubmitStatusV1::Faulted};
  trading_sim::RiskOmsStatusV1 prepared_status{
      trading_sim::RiskOmsStatusV1::Invalid};
  std::optional<trading_sim::RiskOmsResultV1> business;
};
enum class Grc2GateCompletionStatusV1 : std::uint8_t {
  Ignored,BusinessApplied,RetryCut,Faulted,WrongThread
};
// This process-local value is minted only after the owner applies a witnessed
// Ready command. The storage worker must still revalidate durable evidence.
class Grc2RoutePermitV1 {
  friend class Grc2CommitGateV1;
  friend class CausalRecoveryV1;
  trading_sim::Grc2JournalAckV1 ack_{};
  risk::AdmissionV1 admission_{};
  oms::ReservationView hold_{};
  Grc2RoutePermitV1(trading_sim::Grc2JournalAckV1 ack,
      risk::AdmissionV1 admission,oms::ReservationView hold) noexcept
      :ack_(ack),admission_(admission),hold_(hold) {}
public:
  [[nodiscard]] const trading_sim::Grc2JournalAckV1& ack() const noexcept {
    return ack_;
  }
  [[nodiscard]] const risk::AdmissionV1& admission() const noexcept {
    return admission_;
  }
  [[nodiscard]] const oms::ReservationView& hold() const noexcept {
    return hold_;
  }
};
struct Grc2GateCompletionResultV1 {
  Grc2GateCompletionStatusV1 status{
      Grc2GateCompletionStatusV1::Faulted};
  std::optional<trading_sim::RiskOmsResultV1> business;
  std::optional<trading_sim::Grc2JournalAckV1> ack;
  std::optional<Grc2RoutePermitV1> route_permit;
};

// Owner-thread gate. The caller routes every storage completion to exactly
// one consumer; Ingress completions remain with the projection bridge.
// A lost ACK never applies volatile business state and requires replay.
class Grc2CommitGateV1 {
  friend class CausalRecoveryV1;
  struct Pending {
    trading_sim::Grc2RecordV1 record{};
    trading_sim::PreparedRiskOmsV1 prepared{};
  };
  trading_sim::PreallocatedRiskOmsV1& state_;
  AppliedIngressProjectionV1& projection_;
  AsyncPartitionStorageOwnerV1& storage_;
  trading_sim::Grc2JournalBindingV1 binding_{};
  trading_sim::Grc1PredecessorCutV1 frozen_predecessor_{};
  std::thread::id owner_{};
  std::optional<Pending> pending_;
  std::uint64_t next_sequence_{1},byte_cut_{},file_device_{},file_inode_{};
  std::uint32_t crc_running_{0xffffffffU};
  bool initialized_{},faulted_{};
  [[nodiscard]] bool matches_current_cut(
      const std::optional<AppliedIngressCutV1>& cut,
      trading_sim::Grc2IngressCutV1& ingress) const noexcept;
  [[nodiscard]] bool resume_recovered(
      std::span<const trading_sim::Grc2JournalAckV1> recovered) noexcept;
  void fail() noexcept { faulted_=true; pending_.reset(); }
public:
  Grc2CommitGateV1(trading_sim::PreallocatedRiskOmsV1& state,
      AppliedIngressProjectionV1& projection,
      AsyncPartitionStorageOwnerV1& storage,
      trading_sim::Grc2JournalBindingV1 binding,
      trading_sim::Grc1PredecessorCutV1 frozen_predecessor) noexcept
      :state_(state),projection_(projection),storage_(storage),
       binding_(binding),frozen_predecessor_(frozen_predecessor) {}
  [[nodiscard]] Grc2GateInitStatusV1 initialize() noexcept;
  [[nodiscard]] Grc2GateSubmitResultV1 submit(
      const trading_sim::RiskOmsCommandV1& command,
      std::optional<AppliedIngressCutV1> cut) noexcept;
  [[nodiscard]] Grc2GateCompletionResultV1 on_completion(
      const PartitionStorageCompletionV1& completion) noexcept;
  [[nodiscard]] bool pending() const noexcept { return pending_.has_value(); }
  [[nodiscard]] bool faulted() const noexcept { return faulted_; }
};

} // namespace gtrader::execution_projection
