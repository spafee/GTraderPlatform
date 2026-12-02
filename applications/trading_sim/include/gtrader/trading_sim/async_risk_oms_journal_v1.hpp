#pragma once

#include <gtrader/trading_sim/preallocated_risk_oms_v1.hpp>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <thread>
#include <vector>

namespace gtrader::trading_sim {

struct Grc1IdentityV1 {
  std::uint64_t partition{},epoch{},preload_fingerprint{};
  bool operator==(const Grc1IdentityV1&) const = default;
};
struct Grc1FileIdentityV1 {
  std::uint64_t device{},inode{};
  bool operator==(const Grc1FileIdentityV1&) const = default;
};

struct Grc1RecordV1 {
  Grc1IdentityV1 identity{};
  std::uint64_t sequence{};
  RiskOmsCommandV1 command{};
  RiskOmsStatusV1 prepared_status{RiskOmsStatusV1::Invalid};
  std::uint64_t prospective_token{};
};

using Grc1FrameV1=std::array<std::uint8_t,188>;

[[nodiscard]] std::optional<Grc1FrameV1> encode_grc1(
    const Grc1RecordV1& record) noexcept;
[[nodiscard]] std::optional<Grc1RecordV1> decode_grc1(
    std::span<const std::uint8_t> frame,Grc1IdentityV1 expected_identity,
    std::uint64_t expected_sequence) noexcept;

enum class Grc1WorkerStartStatusV1 : std::uint8_t {
  Ready,InvalidConfig,WriterBusy,IoError,Corrupt,CapacityExceeded,Retired
};
enum class Grc1SubmitStatusV1 : std::uint8_t {
  Accepted,Backpressure,WrongThread,InvalidRecord,SequenceGap,NotReady
};
enum class Grc1ReserveStatusV1 : std::uint8_t {
  Reserved,Backpressure,WrongThread,InvalidRecord,SequenceGap,
  NotReady,AlreadyReserved
};
struct Grc1AckV1 {
  Grc1IdentityV1 identity{};
  std::uint64_t sequence{},prospective_token{},byte_cut{},device{},inode{};
  RiskOmsStatusV1 prepared_status{RiskOmsStatusV1::Invalid};
  std::uint32_t frame_crc{},prefix_crc{};
};
// Background/control-plane only: reopen and validate the exact durable
// prefix represented by an ACK. A true result does not grant send authority.
[[nodiscard]] bool verify_grc1_durable_cut(
    const std::filesystem::path& path,const Grc1AckV1& ack,
    const RiskOmsCommandV1& command) noexcept;
struct Grc1RecoveryEntryV1 {
  Grc1RecordV1 record{};
  std::uint64_t byte_cut{},device{},inode{};
  std::uint32_t frame_crc{},prefix_crc{};
};
enum class Grc1WorkerErrorStatusV1 : std::uint8_t {
  IoError,InvalidRecord,SequenceMismatch
};
struct Grc1WorkerErrorV1 {
  std::uint64_t sequence{};
  Grc1WorkerErrorStatusV1 status{Grc1WorkerErrorStatusV1::IoError};
};

enum class Grc1IoPointV1 : std::uint8_t {
  Directory,Open,Lock,IdentityCheck,ParentSync,Append,DataSync
};
// Optional offline instrumentation. Borrowed pointers must outlive stop().
struct Grc1WorkerHooksV1 {
  void* context{};
  void (*before_io)(void*,Grc1IoPointV1) noexcept{};
  std::atomic<bool>* pause_before_pop{};
  std::size_t fail_write_after_bytes{};
  bool fail_data_sync{};
};

// Offline single-owner adapter. The owner only touches preallocated SPSC
// rings. Startup, shutdown and the worker thread own all filesystem calls.
// Quiesce the owner before stop(); an Accepted request racing with shutdown
// has no durability proof until a matching ACK or a verified restart replay.
class AsyncRiskOmsJournalWorkerV1 {
  enum class Access : std::uint8_t { Writable,ReplayOnly };
  std::filesystem::path path_;
  Grc1IdentityV1 identity_{};
  Grc1FileIdentityV1 file_identity_{};
  Grc1WorkerHooksV1 hooks_{};
  std::vector<Grc1RecordV1> requests_;
  std::vector<Grc1AckV1> acks_;
  std::vector<Grc1RecoveryEntryV1> recovered_;
  alignas(64) std::atomic<std::uint64_t> request_head_{};
  alignas(64) std::atomic<std::uint64_t> request_tail_{};
  alignas(64) std::atomic<std::uint64_t> ack_head_{};
  alignas(64) std::atomic<std::uint64_t> ack_tail_{};
  std::atomic<bool> stop_requested_{},startup_done_{},faulted_{},
      error_pending_{},started_{};
  Grc1WorkerErrorV1 error_{};
  std::atomic<Grc1WorkerStartStatusV1> start_status_{
      Grc1WorkerStartStatusV1::IoError};
  std::thread worker_;
  std::thread::id owner_{};
  std::uint64_t next_submit_sequence_{1};
  std::uint64_t reserved_tail_{};
  std::uint64_t worker_next_sequence_{1},worker_byte_cut_{};
  std::uint32_t worker_crc_running_{0xffffffffU};
  std::size_t recovered_count_{},receipt_capacity_{};
  bool owner_bound_{},ever_started_{},valid_{},reserved_{};
  Access access_{Access::Writable};
  void probe(Grc1IoPointV1 point) const noexcept;
  void run() noexcept;
public:
  AsyncRiskOmsJournalWorkerV1(std::filesystem::path path,
      Grc1IdentityV1 identity,std::size_t request_capacity,
      std::size_t ack_capacity,std::size_t receipt_capacity,
      Grc1WorkerHooksV1 hooks={});
  ~AsyncRiskOmsJournalWorkerV1();
  AsyncRiskOmsJournalWorkerV1(const AsyncRiskOmsJournalWorkerV1&)=delete;
  AsyncRiskOmsJournalWorkerV1& operator=(
      const AsyncRiskOmsJournalWorkerV1&)=delete;
  [[nodiscard]] Grc1WorkerStartStatusV1 start();
  // Startup coordinator only. Replay-only mode may read the durable GRC1
  // predecessor after its causal retirement marker exists, but cannot append.
  [[nodiscard]] bool configure_replay_only() noexcept {
    if (ever_started_ || started_.load(std::memory_order_acquire))
      return false;
    access_=Access::ReplayOnly;
    return true;
  }
  [[nodiscard]] Grc1IdentityV1 identity() const noexcept { return identity_; }
  [[nodiscard]] Grc1FileIdentityV1 file_identity() const noexcept {
    if (!startup_done_.load(std::memory_order_acquire) ||
        start_status_.load(std::memory_order_acquire)!=
            Grc1WorkerStartStatusV1::Ready) return {};
    return file_identity_;
  }
  [[nodiscard]] bool bind_owner() noexcept;
  [[nodiscard]] Grc1SubmitStatusV1 try_submit(
      const Grc1RecordV1& record) noexcept;
  [[nodiscard]] Grc1ReserveStatusV1 try_reserve(
      const Grc1RecordV1& record) noexcept;
  // Valid only after Reserved on this owner; publication cannot fail.
  void publish_reserved() noexcept;
  [[nodiscard]] std::optional<Grc1AckV1> try_poll() noexcept;
  // Diagnostic observation only; Gate::poll remains the ACK authority.
  [[nodiscard]] bool has_pending_ack() const noexcept {
    return ack_tail_.load(std::memory_order_acquire)!=
        ack_head_.load(std::memory_order_acquire);
  }
  [[nodiscard]] std::optional<Grc1WorkerErrorV1>
  try_poll_error() noexcept;
  [[nodiscard]] std::size_t pending_acks() const noexcept;
  [[nodiscard]] std::size_t pending_requests() const noexcept;
  [[nodiscard]] std::span<const Grc1RecoveryEntryV1> recovered() const noexcept;
  [[nodiscard]] bool faulted() const noexcept {
    return faulted_.load(std::memory_order_acquire);
  }
  [[nodiscard]] bool operational() const noexcept {
    return started_.load(std::memory_order_acquire) &&
        startup_done_.load(std::memory_order_acquire) &&
        start_status_.load(std::memory_order_acquire)==
            Grc1WorkerStartStatusV1::Ready &&
        !stop_requested_.load(std::memory_order_acquire) && !faulted();
  }
  void stop() noexcept;
};

} // namespace gtrader::trading_sim
