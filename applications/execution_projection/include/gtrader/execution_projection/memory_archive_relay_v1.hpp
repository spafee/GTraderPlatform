#pragma once
#include <gtrader/execution_projection/memory_business_group_v1.hpp>
#include <gtrader/runtime/authenticated_tcp_port_v1.hpp>

namespace gtrader::execution_projection {

// Single-use transport for the replica worker. Keep the relay and its
// authenticated sender alive through finish_replica() or copy_prefix(). Do not attach it to
// the primary writer. Sending a seal is not a remote acknowledgment.
class MemoryArchiveRelayV1 final {
  using U=std::uint64_t;
  using Deadline=std::chrono::steady_clock::time_point;
  runtime::AuthenticatedTcpSenderV1& sender_;
  runtime::ReplayScopeV1 scope_;
  Deadline deadline_;
  U offset_{},sequence_{1};
  bool closed_{},awaiting_{};
  std::array<std::uint8_t,40> challenge_{};
  runtime::ReplaySealV1 sent_{};
  bool send(std::span<const std::uint8_t>,U) noexcept;
  static ssize_t forward(void*,int,const std::uint8_t*,std::size_t) noexcept;
public:
  static constexpr std::uint32_t kind=0x47415232; // GAR2
  static constexpr std::uint32_t receipt_kind=0x47414331; // GAC1
  MemoryArchiveRelayV1(runtime::AuthenticatedTcpSenderV1& sender,
                       runtime::ReplayScopeV1 scope,Deadline deadline)
      :sender_(sender),scope_(scope),deadline_(deadline) {}
  MemoryArchiveRelayV1(const MemoryArchiveRelayV1&)=delete;
  [[nodiscard]] runtime::JournalCommitIoV1 replica_io() noexcept {
    return {this,forward,nullptr};
  }
  // Only after the replica or prefix worker joins. A missing final frame leaves
  // an untrusted file on the receiver, never a recoverable cut.
  [[nodiscard]] bool finish(const runtime::ReplaySealV1&) noexcept;
  // Separate authenticated return channel. A single attempt after finish.
  // Failure leaves remote status unknown and cannot authorize a resend.
  [[nodiscard]] std::optional<runtime::ReplaySealV1> receipt(
      runtime::AuthenticatedTcpReceiverV1&) noexcept;
  // Cold, exclusive destination. Verify against independently supplied
  // business configuration before publishing the receiver's own file cut.
  [[nodiscard]] static std::optional<runtime::ReplaySealV1> receive(
      runtime::AuthenticatedTcpReceiverV1&,const BusinessGroupConfigV1&,
      const std::filesystem::path&,U byte_budget,Deadline,
      runtime::AuthenticatedTcpSenderV1* return_channel=nullptr,
      const MemoryBusinessGroupV1::Replay::BudgetPool* pool=nullptr);
  // Retain the validated replay on the receiving thread. The returned
  // image can reconcile or resume reports, never acquire sending rights.
  struct Snapshot {
    runtime::ReplaySealV1 seal;
    std::unique_ptr<MemoryBusinessGroupV1::Replay> image;
  };
  [[nodiscard]] static std::optional<Snapshot> receive_snapshot(
      runtime::AuthenticatedTcpReceiverV1&,const BusinessGroupConfigV1&,
      const std::filesystem::path&,U byte_budget,Deadline,
      runtime::AuthenticatedTcpSenderV1* return_channel=nullptr,
      const MemoryBusinessGroupV1::Replay::BudgetPool* pool=nullptr);
  // Consume a completed image on its owner. Match the entire prefix before
  // applying later reports. A receipt certifies the received file only.
  // A previously acknowledged immutable file on this host. The sender
  // checks the corresponding prefix before transmitting any suffix bytes.
  struct Base { std::filesystem::path path; runtime::ReplaySealV1 seal; };
  [[nodiscard]] std::optional<U> send_suffix(const Base& prior,const Base& final);
  struct Reports {
    runtime::ReplaySealV1 seal;
    std::unique_ptr<MemoryBusinessGroupV1> group;
  };
  [[nodiscard]] static std::optional<Reports> receive_reports(
      runtime::AuthenticatedTcpReceiverV1&,const BusinessGroupConfigV1&,
      std::unique_ptr<MemoryBusinessGroupV1::Replay>,const std::filesystem::path& received,
      const std::filesystem::path& next,U byte_budget,Deadline,
      runtime::AuthenticatedTcpSenderV1* return_channel=nullptr,const Base* prior=nullptr);
private:
  template<class Validate>
  static std::optional<runtime::ReplaySealV1> receive_impl(
      runtime::AuthenticatedTcpReceiverV1&,const BusinessGroupConfigV1&,
      const std::filesystem::path&,U,Deadline,runtime::AuthenticatedTcpSenderV1*,Validate,const Base* prior=nullptr);
};
}
