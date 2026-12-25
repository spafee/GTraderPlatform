#pragma once
#include <gtrader/execution_projection/memory_business_group_v1.hpp>
#include <gtrader/runtime/authenticated_tcp_port_v1.hpp>

namespace gtrader::execution_projection {

// Single-use transport for the replica worker. Keep the relay and its
// authenticated sender alive through finish_replica(). Never attach it to
// the primary writer. Sending a seal is not a remote acknowledgment.
class MemoryArchiveRelayV1 final {
  using U=std::uint64_t;
  using Deadline=std::chrono::steady_clock::time_point;
  runtime::AuthenticatedTcpSenderV1& sender_;
  runtime::ReplayScopeV1 scope_;
  Deadline deadline_;
  U offset_{},sequence_{1};
  bool closed_{};
  bool send(std::span<const std::uint8_t>,U) noexcept;
  static ssize_t forward(void*,int,const std::uint8_t*,std::size_t) noexcept;
public:
  static constexpr std::uint32_t kind=0x47415231; // GAR1
  MemoryArchiveRelayV1(runtime::AuthenticatedTcpSenderV1& sender,
                       runtime::ReplayScopeV1 scope,Deadline deadline)
      :sender_(sender),scope_(scope),deadline_(deadline) {}
  MemoryArchiveRelayV1(const MemoryArchiveRelayV1&)=delete;
  [[nodiscard]] runtime::JournalCommitIoV1 replica_io() noexcept {
    return {this,forward,nullptr};
  }
  // Only after joining the replica worker. A missing final frame leaves
  // an untrusted file on the receiver, never a recoverable cut.
  [[nodiscard]] bool finish(const runtime::ReplaySealV1&) noexcept;
  // Cold, exclusive destination. Verify against independently supplied
  // business configuration before publishing the receiver's own file cut.
  [[nodiscard]] static std::optional<runtime::ReplaySealV1> receive(
      runtime::AuthenticatedTcpReceiverV1&,const BusinessGroupConfigV1&,
      const std::filesystem::path&,U byte_budget,Deadline);
};
}
