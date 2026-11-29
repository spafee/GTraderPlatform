#pragma once

#include <gtrader/trading_sim/async_risk_oms_journal_v1.hpp>
#include <gtrader/trading_sim/grc2_causal_frame_v1.hpp>

#include <cstdint>
#include <atomic>
#include <memory>
#include <optional>
#include <span>
#include <thread>

namespace gtrader::trading_sim {

struct Grc1WorkerPortV1 {
  void* context{};
  Grc1IdentityV1 (*identity)(void*) noexcept{};
  Grc1FileIdentityV1 (*file_identity)(void*) noexcept{};
  std::span<const Grc1RecoveryEntryV1> (*recovered)(void*) noexcept{};
  Grc1ReserveStatusV1 (*reserve)(void*,const Grc1RecordV1&) noexcept{};
  void (*publish_reserved)(void*) noexcept{};
  std::optional<Grc1AckV1> (*poll_ack)(void*) noexcept{};
  std::optional<Grc1WorkerErrorV1> (*poll_error)(void*) noexcept{};
  bool (*operational)(void*) noexcept{};
};
[[nodiscard]] Grc1WorkerPortV1 make_grc1_worker_port(
    AsyncRiskOmsJournalWorkerV1& worker) noexcept;

enum class CommitGateInitStatusV1 : std::uint8_t {
  Ready,WrongThread,ConfigMismatch,StateNotPristine,ReplayMismatch,InvalidPort,
  AlreadyInitialized
};
enum class CommitGateSubmitStatusV1 : std::uint8_t {
  TransportAccepted,Busy,Backpressure,Replay,Unrecordable,
  Faulted,WrongThread
};
enum class CommitGatePrepareStatusV1 : std::uint8_t {
  Ready,RetryLater,Replay,Unrecordable,Fatal,WrongThread
};
struct CommitGateSubmitResultV1 {
  CommitGateSubmitStatusV1 status{CommitGateSubmitStatusV1::Faulted};
  RiskOmsStatusV1 prepared_status{RiskOmsStatusV1::Invalid};
};

class CommitGateV1;
class ReplayedRiskOmsReceiptV1 {
  friend class CommitGateV1;
  const CommitGateV1* issuer_{};
  std::uint64_t issuer_id_{};
  Grc1AckV1 ack_{};
  RiskOmsCommandV1 command_{};
  risk::AdmissionV1 admission_{};
  oms::ReservationView hold_{};
  ReplayedRiskOmsReceiptV1(const CommitGateV1* issuer,
      std::uint64_t issuer_id,Grc1AckV1 ack,RiskOmsCommandV1 command,
      risk::AdmissionV1 admission,oms::ReservationView hold) noexcept
      :issuer_(issuer),issuer_id_(issuer_id),ack_(ack),command_(command),
       admission_(admission),hold_(hold) {}
public:
  [[nodiscard]] const Grc1AckV1& ack() const noexcept { return ack_; }
  [[nodiscard]] const RiskOmsCommandV1& command() const noexcept {
    return command_;
  }
  [[nodiscard]] const risk::AdmissionV1& admission() const noexcept {
    return admission_;
  }
  [[nodiscard]] const oms::ReservationView& hold() const noexcept {
    return hold_;
  }
};
class VerifiedRiskOmsCutV1 {
  friend class CommitGateV1;
  const CommitGateV1* issuer_{};
  std::uint64_t issuer_id_{};
  Grc1AckV1 ack_{};
  RiskOmsCommandV1 command_{};
  risk::AdmissionV1 admission_{};
  oms::ReservationView hold_{};
  VerifiedRiskOmsCutV1(const CommitGateV1* issuer,std::uint64_t issuer_id,
      Grc1AckV1 ack,RiskOmsCommandV1 command,
      risk::AdmissionV1 admission,oms::ReservationView hold) noexcept
      :issuer_(issuer),issuer_id_(issuer_id),ack_(ack),command_(command),
       admission_(admission),hold_(hold) {}
public:
  VerifiedRiskOmsCutV1(const VerifiedRiskOmsCutV1&)=default;
  VerifiedRiskOmsCutV1& operator=(const VerifiedRiskOmsCutV1&)=default;
  [[nodiscard]] const Grc1AckV1& ack() const noexcept { return ack_; }
  [[nodiscard]] const RiskOmsCommandV1& command() const noexcept {
    return command_;
  }
  [[nodiscard]] const risk::AdmissionV1& admission() const noexcept {
    return admission_;
  }
  [[nodiscard]] const oms::ReservationView& hold() const noexcept {
    return hold_;
  }
};

// Held by the background Outbox through Gateway queue publication. Dropping
// it releases the lease on every claim outcome, including exceptions.
class RouteClaimLeaseV1 {
  friend class CommitGateV1;
  std::atomic<std::uint32_t>* state_{};
  explicit RouteClaimLeaseV1(std::atomic<std::uint32_t>* state) noexcept
      :state_(state) {}
public:
  RouteClaimLeaseV1(const RouteClaimLeaseV1&)=delete;
  RouteClaimLeaseV1& operator=(const RouteClaimLeaseV1&)=delete;
  RouteClaimLeaseV1(RouteClaimLeaseV1&& other) noexcept
      :state_(other.state_) { other.state_=nullptr; }
  RouteClaimLeaseV1& operator=(RouteClaimLeaseV1&&)=delete;
  ~RouteClaimLeaseV1() {
    if (state_) state_->fetch_sub(1U,std::memory_order_release);
  }
};

enum class CommitGatePollStatusV1 : std::uint8_t {
  Idle,Pending,BusinessApplied,Faulted,WrongThread
};
struct CommitGatePollResultV1 {
  CommitGatePollStatusV1 status{CommitGatePollStatusV1::Idle};
  RiskOmsResultV1 business{};
  std::optional<VerifiedRiskOmsCutV1> cut;
};

// One owner, one pending economic command. A replayed GRC1 record never
// yields a fresh VerifiedRiskOmsCutV1.
class CommitGateV1 {
  [[nodiscard]] static std::uint64_t next_instance_id() noexcept;
  [[nodiscard]] static PreallocatedRiskOmsV1& require_state(
      const std::shared_ptr<PreallocatedRiskOmsV1>& state);
  [[nodiscard]] static Grc1WorkerPortV1 require_worker(
      const std::shared_ptr<AsyncRiskOmsJournalWorkerV1>& worker);
  struct Pending {
    Grc1RecordV1 record{};
    PreparedRiskOmsV1 prepared{};
    std::uint32_t frame_crc{};
    bool published{};
  };
  std::shared_ptr<PreallocatedRiskOmsV1> state_owner_;
  std::shared_ptr<AsyncRiskOmsJournalWorkerV1> worker_owner_;
  PreallocatedRiskOmsV1& state_;
  Grc1WorkerPortV1 port_{};
  const std::uint64_t instance_id_{next_instance_id()};
  std::uint64_t partition_{},epoch_{},next_sequence_{1},last_cut_{},
      file_device_{},file_inode_{};
  std::uint32_t crc_running_{0xffffffffU};
  std::thread::id owner_{};
  std::optional<Pending> pending_;
  RiskOmsStatusV1 last_prepared_status_{RiskOmsStatusV1::Invalid};
  bool initialized_{};
  bool causal_frozen_{};
  std::atomic<bool> faulted_{};
  [[nodiscard]] std::optional<RouteClaimLeaseV1>
  acquire_route_claim() const noexcept;
  void fail() noexcept {
    faulted_.store(true,std::memory_order_release);
    pending_.reset();
  }
public:
  CommitGateV1(PreallocatedRiskOmsV1& state,Grc1WorkerPortV1 port,
      std::uint64_t partition,std::uint64_t epoch) noexcept
      :state_(state),port_(port),partition_(partition),epoch_(epoch) {}
  // Async consumers use this owner-bearing constructor so a borrowed
  // worker port and state cannot expire before the Gate itself.
  CommitGateV1(std::shared_ptr<PreallocatedRiskOmsV1> state,
      std::shared_ptr<AsyncRiskOmsJournalWorkerV1> worker,
      std::uint64_t partition,std::uint64_t epoch)
      :state_owner_(std::move(state)),worker_owner_(std::move(worker)),
       state_(require_state(state_owner_)),
       port_(require_worker(worker_owner_)),
       partition_(partition),epoch_(epoch) {}
  [[nodiscard]] bool owns_dependencies() const noexcept {
    return state_owner_ && worker_owner_;
  }
  [[nodiscard]] CommitGateInitStatusV1 initialize() noexcept;
  [[nodiscard]] CommitGateSubmitResultV1 submit(
      const RiskOmsCommandV1& command) noexcept;
  [[nodiscard]] CommitGatePrepareStatusV1 prepare_submission(
      const RiskOmsCommandV1& command) noexcept;
  // Valid after Ready on this owner; publishes the reserved request once.
  void publish_prepared() noexcept;
  [[nodiscard]] CommitGatePollResultV1 poll() noexcept;
  // Atomically revoke GRC1 route claims and admissions. The returned
  // predecessor is immutable and can seed a GRC2 transition anchor.
  [[nodiscard]] std::optional<Grc1PredecessorCutV1>
  freeze_for_causal() noexcept;
  // Recovery evidence only; never authorizes a fresh send without a
  // separately recovered durable Outbox Ready and external reconciliation.
  [[nodiscard]] std::optional<ReplayedRiskOmsReceiptV1> replayed_receipt(
      std::uint64_t sequence) const noexcept;
  [[nodiscard]] bool faulted() const noexcept {
    return faulted_.load(std::memory_order_acquire);
  }
  // Call on the owner before the first execution fill. No GRC1 request may
  // remain prepared or awaiting its durable ACK at that transition.
  [[nodiscard]] bool quiescent() const noexcept {
    return initialized_ && !faulted() &&
        owner_==std::this_thread::get_id() && !pending_ &&
        !state_.grc1_pending_ &&
        port_.operational && port_.operational(port_.context);
  }
  [[nodiscard]] bool operational() const noexcept {
    return instance_id_ && initialized_ && !faulted() &&
        state_.grc1_compatible() && port_.operational &&
        port_.operational(port_.context);
  }
  [[nodiscard]] bool operational_for(
      const VerifiedRiskOmsCutV1& cut) const noexcept {
    return operational() && cut.issuer_==this &&
        cut.issuer_id_==instance_id_;
  }
  [[nodiscard]] bool operational_for(
      const ReplayedRiskOmsReceiptV1& receipt) const noexcept {
    return operational() && receipt.issuer_==this &&
        receipt.issuer_id_==instance_id_;
  }
  [[nodiscard]] std::optional<RouteClaimLeaseV1> try_route_claim(
      const VerifiedRiskOmsCutV1& cut) const noexcept;
  [[nodiscard]] std::optional<RouteClaimLeaseV1> try_route_claim(
      const ReplayedRiskOmsReceiptV1& receipt) const noexcept;
};

} // namespace gtrader::trading_sim
