#pragma once

#include <gtrader/execution_projection/causal_settlement_evidence_v1.hpp>
#include <gtrader/execution_projection/ingress_projection_bridge_v1.hpp>
#include <gtrader/execution_projection/partition_storage_owner_v1.hpp>
#include <gtrader/execution_projection/grc2_route_permit_v1.hpp>

#include <cstdint>
#include <memory>
#include <optional>
#include <vector>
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
// Owner-side reservation state at the indicated Ingress and GRC2 cuts.
struct Grc2ReplayReservationV1 {
  std::uint64_t reservation_id{};
  oms::ReservationView hold{};
  trading_sim::Grc2IngressCutV1 observed_ingress{};
  std::uint64_t grc2_sequence{};
};
struct Grc2GateSubmitResultV1 {
  Grc2GateSubmitStatusV1 status{Grc2GateSubmitStatusV1::Faulted};
  trading_sim::RiskOmsStatusV1 prepared_status{
      trading_sim::RiskOmsStatusV1::Invalid};
  std::optional<trading_sim::RiskOmsResultV1> business;
  // Present on an accepted external replay with a supplied current cut.
  std::optional<Grc2ReplayReservationV1> replay_reservation{};
};
enum class Grc2GateCompletionStatusV1 : std::uint8_t {
  Ignored,BusinessApplied,RetryCut,Faulted,WrongThread
};
struct Grc2GateCompletionResultV1 {
  Grc2GateCompletionStatusV1 status{
      Grc2GateCompletionStatusV1::Faulted};
  std::optional<trading_sim::RiskOmsResultV1> business;
  std::optional<trading_sim::Grc2JournalAckV1> ack;
  std::optional<Grc2RoutePermitV1> route_permit;
};

enum class Grc2PositionQueryStatusV1 : std::uint8_t {
  Available,NotReady,WrongThread,Pending,SourceUnavailable,StaleCut,
  UnknownPosition
};
enum class Grc2PositionSnapshotScopeV1 : std::uint8_t {
  SingleIngressGrc2Prefix,SingleIngressGrc2WithVerifiedCorrections
};
using Grc2PositionCorrectionEvidenceV1=CausalCorrectionEvidenceV1;

struct Grc2PositionSnapshotV1 {
  Grc2PositionSnapshotScopeV1 scope{
      Grc2PositionSnapshotScopeV1::SingleIngressGrc2Prefix};
  std::int64_t position_lots{};
  AppliedIngressCutV1 applied_ingress_cut{};
  trading_sim::Grc2IdentityV1 identity{};
  trading_sim::Grc1PredecessorCutV1 predecessor{};
  std::uint64_t grc2_sequence{},grc2_byte_size{},grc2_device{},grc2_inode{};
  std::uint32_t grc2_prefix_crc32{};
  // Immutable, bounded by the recovered source capacity and shared by value.
  std::shared_ptr<const CausalCorrectionEvidenceV1> corrections;
};
struct Grc2PositionQueryResultV1 {
  Grc2PositionQueryStatusV1 status{
      Grc2PositionQueryStatusV1::NotReady};
  std::optional<Grc2PositionSnapshotV1> snapshot;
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
  [[nodiscard]] bool ready_for(const AsyncPartitionStorageOwnerV1& storage,
      const AppliedIngressProjectionV1& projection) const noexcept {
    return initialized_ && owner_==std::this_thread::get_id() &&
           !faulted_ && !pending_ && &storage_==&storage &&
           &projection_==&projection;
  }
  [[nodiscard]] bool ready_from_recovered_source(
      const AsyncPartitionStorageOwnerV1& storage,
      const AppliedIngressProjectionV1& projection) const noexcept;
  // A drained owner adapter may be replaced on the same owner thread while
  // continuing from the source cut already applied through this storage and
  // projection. A missing cut is never accepted.
  // @param storage The storage owner already bound to this gate.
  // @param projection The projection already bound to this gate.
  [[nodiscard]] bool ready_from_applied_source(
      const AsyncPartitionStorageOwnerV1& storage,
      const AppliedIngressProjectionV1& projection) const noexcept;
  [[nodiscard]] Grc2GateSubmitResultV1 submit(
      const trading_sim::RiskOmsCommandV1& command,
      std::optional<AppliedIngressCutV1> cut) noexcept;
  [[nodiscard]] Grc2GateCompletionResultV1 on_completion(
      const PartitionStorageCompletionV1& completion) noexcept;
  [[nodiscard]] PartitionStorageSubmitStatusV1 submit_correction(
      const execution::ExecutionCorrectionV2& event,std::uint64_t risk_token) noexcept;
  [[nodiscard]] ApplyIngressResultV1 on_correction_completion(
      std::uint64_t event_id) noexcept;
  // Owner-only, read-only position at one exact applied Ingress cut and one
  // durable GRC2 command prefix. It is unavailable while either source is
  // uncertain or a command is awaiting its durable completion.
  [[nodiscard]] Grc2PositionQueryResultV1 query_position(
      risk::QuantityRiskScopeV1 scope,
      std::optional<AppliedIngressCutV1> expected_cut=std::nullopt) const noexcept;
  [[nodiscard]] bool pending() const noexcept { return pending_.has_value(); }
  [[nodiscard]] bool faulted() const noexcept { return faulted_; }
};

} // namespace gtrader::execution_projection
