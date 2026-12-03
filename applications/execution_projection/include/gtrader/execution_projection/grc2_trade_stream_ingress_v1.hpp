#pragma once

#include <gtrader/execution/trade_report_message_v1.hpp>
#include <gtrader/execution_projection/partition_storage_owner_v1.hpp>
#include <gtrader/runtime/bounded_spsc_queue_v1.hpp>
#include <gtrader/runtime/authenticated_tcp_port_v1.hpp>
#include <gtrader/runtime/source_bound_unix_receiver_v1.hpp>
#include <gtrader/runtime/stream_message_port_v1.hpp>

#include <array>
#include <cstddef>
#include <cstdint>

namespace gtrader::execution_projection {

enum class Grc2TradeStreamPollStatusV1 : std::uint8_t {
  Pending,Queued,Backpressure,Rejected,Closed,StreamError,Unavailable
};

enum class Grc2TradeTransferStatusV1 : std::uint8_t {
  Idle,Submitted,Backpressure,Rejected,NotReady,Unavailable
};

// Connects one worker-owned stream to one GRC2 partition owner. The caller
// owns the connection and supplies the TRP1 source scope from its authenticated
// channel configuration. The Unix overload checks peer credentials and source
// envelope before handoff; the adapter also checks source epoch and payload.
// Stop both callers before destroying the adapter.
class Grc2TradeStreamIngressV1 {
public:
  Grc2TradeStreamIngressV1(execution::IngressStreamV1 authorized_source,
                           std::size_t capacity);

  [[nodiscard]] runtime::QueueStatusV1 bind_worker() noexcept;
  [[nodiscard]] runtime::QueueStatusV1 bind_owner() noexcept;

  // The worker polls a single connected port. A full handoff stops reads.
  // Rejected consumes one invalid or out-of-scope TRP1 message.
  [[nodiscard]] Grc2TradeStreamPollStatusV1 poll_worker(
      runtime::StreamMessagePortV1& port) noexcept;
  // WrongSource closes the Unix connection before any frame is handed off.
  [[nodiscard]] Grc2TradeStreamPollStatusV1 poll_worker(
      runtime::SourceBoundUnixReceiverV1& port) noexcept;
  // The TCP receiver verifies handshake-bound source identity, ordinal and MAC
  // before the existing TRP1 epoch and payload checks run.
  [[nodiscard]] Grc2TradeStreamPollStatusV1 poll_worker(
      runtime::AuthenticatedTcpReceiverV1& port) noexcept;

  // The bound GRC2 owner can call this in its tick. Backpressure and NotReady
  // retain the frame. Submitted only means the storage queue accepted it.
  [[nodiscard]] Grc2TradeTransferStatusV1 transfer_one(
      AsyncPartitionStorageOwnerV1& owner) noexcept;

private:
  struct Frame {
    runtime::EventEnvelopeV1 envelope;
    std::array<std::uint8_t,execution::kTradeReportMessagePayloadSizeV1> payload;
  };

  const execution::IngressStreamV1 authorized_source_;
  runtime::BoundedSpscQueueV1<Frame> queue_;
  template<class Port>
  [[nodiscard]] Grc2TradeStreamPollStatusV1 poll_worker_port(Port& port) noexcept;
};

} // namespace gtrader::execution_projection
