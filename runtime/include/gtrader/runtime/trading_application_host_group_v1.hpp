#pragma once

#include <gtrader/runtime/trading_application_host_v1.hpp>

#include <atomic>

namespace gtrader::runtime {

struct TradingApplicationOwnerCallbacksV1 {
  void* context{};
  // Construct or register owner-local loops. Return the registration failure
  // if a loop cannot be added. Preparation starts only after group preflight.
  TradingApplicationStatusV1 (*configure)(void*,TradingApplicationHostV1&) noexcept{};
  // Observe visits and consume application completions on this owner. This
  // callback is bounded, nonblocking and called inside the hot-path I/O scope.
  // The span is borrowed for this call. The callback cannot drive the Host.
  void (*on_visits)(void*,std::span<const PartitionVisitV1>) noexcept{};
  // Optional owner-side release of configuration resources after the local
  // Host has been destroyed, including on startup abort.
  void (*release_configuration)(void*) noexcept{};
};

// Process-local admission for one owner generation in one group.
class TradingApplicationOwnerTicketV1 {
  friend class TradingApplicationHostGroupV1;
  std::uint64_t group_id_;
  std::size_t index_;
  std::uint64_t admission_;

  TradingApplicationOwnerTicketV1(std::uint64_t group_id,
      std::size_t index,std::uint64_t admission) noexcept
      :group_id_(group_id),index_(index),admission_(admission) {}
};

// Holds admission for one producer operation in an owner generation. The
// group stays alive until its owners join, which waits for outstanding guards.
class TradingApplicationSubmissionGuardV1 {
  friend class TradingApplicationHostGroupV1;
  std::atomic<std::uint64_t>* admission_;

  explicit TradingApplicationSubmissionGuardV1(std::atomic<std::uint64_t>& admission) noexcept
      :admission_(&admission) {}

public:
  TradingApplicationSubmissionGuardV1(const TradingApplicationSubmissionGuardV1&)=delete;
  TradingApplicationSubmissionGuardV1& operator=(const TradingApplicationSubmissionGuardV1&)=delete;
  TradingApplicationSubmissionGuardV1(TradingApplicationSubmissionGuardV1&& other) noexcept;
  TradingApplicationSubmissionGuardV1& operator=(TradingApplicationSubmissionGuardV1&&)=delete;
  ~TradingApplicationSubmissionGuardV1() noexcept;
};

// A fixed group of owner threads in one process. The construction thread
// controls its lifecycle and destroys the group after its threads are joined
// and all producers have finished using it, including admission attempts.
// Each owner retains the ADR-0023 Host lifecycle.
class TradingApplicationHostGroupV1 {
  enum class Phase : std::uint8_t {Launch,Configure,Prepare,Run,Abort,Stop};
  enum class RestartPhase : std::uint8_t {
    Idle,Preparing,Prepared,Released,CancelRequested,Failed,Cancelled
  };
  static constexpr std::size_t kCapacity=16;
  static constexpr std::uint64_t kInFlightMask=(std::uint64_t{1}<<16)-1;
  static constexpr std::uint64_t kAdmissionOpen=kInFlightMask+1;
  static constexpr std::uint64_t kAdmissionStep=kAdmissionOpen*2;
  static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
  using OwnerMask=std::size_t;
  static constexpr OwnerMask owner_bit(std::size_t index) noexcept {
    return OwnerMask{1}<<index;
  }
  struct Owner {
    TradingApplicationOwnerCallbacksV1 callbacks{};
    std::size_t budget{};
    std::array<PartitionKeyV1,TradingApplicationHostV1::kCapacity> keys{};
    std::size_t key_count{};
    TradingApplicationStatusV1 configured{TradingApplicationStatusV1::Pending};
    TradingApplicationStatusV1 prepared{TradingApplicationStatusV1::Pending};
    std::atomic<TradingApplicationStatusV1> result{TradingApplicationStatusV1::Pending};
    // High bits identify the generation, followed by the open bit and the
    // count of admitted operations. One CAS admits an operation or loses to stop.
    std::atomic<std::uint64_t> admission{};
    std::atomic<RestartPhase> restart_phase{RestartPhase::Idle};
    std::atomic<bool> fault_observed{};
    std::thread thread;
  };
  const std::thread::id controller_{std::this_thread::get_id()};
  const std::uint64_t group_id_;
  std::array<Owner,kCapacity> owners_{};
  std::size_t size_{};
  TradingApplicationStateV1 state_{TradingApplicationStateV1::Configuring};
  std::atomic<Phase> phase_{Phase::Launch};
  std::atomic<std::size_t> configured_{},prepared_{};
  std::atomic<OwnerMask> accepting_owners_{};
  bool prior_owner_fault_{};

  void publish(Phase phase) noexcept;
  [[nodiscard]] Phase wait_for_change(Phase phase) const noexcept;
  [[nodiscard]] TradingApplicationStatusV1 configuration_status() const noexcept;
  [[nodiscard]] TradingApplicationStatusV1 run_owner(Owner& owner,bool restarting) noexcept;
  void owner_main(std::size_t owner_index,bool restarting) noexcept;
  [[nodiscard]] static bool restart_pending(RestartPhase phase) noexcept;
  static void cancel_restart(Owner& owner) noexcept;
  static void finish_unreleased_restart(Owner& owner) noexcept;
  void join_owners() noexcept;
  [[nodiscard]] TradingApplicationStatusV1 fail_start(TradingApplicationStatusV1 status) noexcept;

public:
  TradingApplicationHostGroupV1() noexcept;
  ~TradingApplicationHostGroupV1();
  TradingApplicationHostGroupV1(const TradingApplicationHostGroupV1&)=delete;
  TradingApplicationHostGroupV1& operator=(const TradingApplicationHostGroupV1&)=delete;

  // Add an owner in configuration order. The callback context remains valid
  // until its owner is joined by finish_owner or finish, or until start fails.
  [[nodiscard]] TradingApplicationStatusV1 add_owner(std::size_t visit_budget,
      TradingApplicationOwnerCallbacksV1 callbacks) noexcept;
  [[nodiscard]] TradingApplicationStatusV1 start() noexcept;
  // Close admission and request local drain for the owner at this registration
  // index. The remaining owners keep their existing admission and visit budgets.
  [[nodiscard]] TradingApplicationStatusV1 request_owner_stop(
      std::size_t owner_index) noexcept;
  // Join a stopped owner and return its result. Pending covers drain, producer
  // detachment and owner cleanup. A controller can join during global shutdown.
  [[nodiscard]] TradingApplicationStatusV1 finish_owner(
      std::size_t owner_index) noexcept;
  // Start a fresh local Host after this owner has joined. The prepared Host
  // must register the same partitions and uses the original visit budget.
  // The new callback context remains valid until the owner joins or this
  // call returns a terminal startup failure. This convenience call waits
  // for preparation and publication.
  [[nodiscard]] TradingApplicationStatusV1 restart_owner(
      std::size_t owner_index,TradingApplicationOwnerCallbacksV1 callbacks) noexcept;
  // Launch preparation without waiting for its callbacks. A successful
  // request keeps admissions closed until finish_owner_restart releases
  // the generation. Keep the callback context alive until owner join.
  [[nodiscard]] TradingApplicationStatusV1 request_owner_restart(
      std::size_t owner_index,TradingApplicationOwnerCallbacksV1 callbacks) noexcept;
  // Publish a prepared generation, or join a failed or cancelled attempt.
  // Pending covers preparation and cleanup. Local or group stop cancels an
  // unreleased attempt. A running callback must return before rollback.
  [[nodiscard]] TradingApplicationStatusV1 finish_owner_restart(
      std::size_t owner_index) noexcept;
  [[nodiscard]] TradingApplicationStatusV1 request_stop() noexcept;
  [[nodiscard]] TradingApplicationStatusV1 finish() noexcept;
  [[nodiscard]] std::optional<TradingApplicationStateV1> state() const noexcept;
  // Reports whether a scheduled visit on this owner has observed a partition
  // fault in any of its generations. The flag is set before the visit callback
  // and stays set through shutdown. Returns nullopt for other threads, unknown
  // indexes, or before successful startup. Indexes follow registration order.
  [[nodiscard]] std::optional<bool> owner_has_faulted_partition(
      std::size_t owner_index) const noexcept;
  // The most recent generation's terminal result is available after its join.
  [[nodiscard]] std::optional<TradingApplicationStatusV1> owner_result(
      std::size_t owner_index) const noexcept;

  // Observe whether any owner currently admits producers.
  [[nodiscard]] bool accepting_submissions() const noexcept;
  // Observe admission for the original owner registered at this index.
  [[nodiscard]] bool owner_accepting_submissions(std::size_t owner_index) const noexcept;
  // The controller acquires a ticket for the current owner and gives it to
  // the producer for that owner's endpoints.
  [[nodiscard]] std::optional<TradingApplicationOwnerTicketV1> owner_submission_ticket(
      std::size_t owner_index) const noexcept;
  // Producers check their ticket before binding or submitting. Quiescence
  // covers the complete operation, including a true observation before stop.
  [[nodiscard]] bool owner_accepting_submissions(TradingApplicationOwnerTicketV1 ticket) const noexcept;
  // Pin one bind or submit call while its ticket is open. This bounded
  // attempt can fail on contention. Release the guard before waiting for
  // work or detaching a producer. The endpoint's own result and the
  // application's producer-quiescence contract still apply.
  [[nodiscard]] std::optional<TradingApplicationSubmissionGuardV1> try_begin_submission(
      TradingApplicationOwnerTicketV1 ticket) noexcept;
};

} // namespace gtrader::runtime
