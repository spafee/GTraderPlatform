#pragma once

#include <gtrader/contracts/execution_v1.hpp>
#include <gtrader/runtime/event_envelope.hpp>

#include <cstdint>
#include <tuple>

namespace gtrader::contracts {

// In-process offline contract; the Ingress WAL defines its own wire format.
struct ExternalCancelConfirmedV1 {
  runtime::EventEnvelopeV1 envelope{};
  std::uint64_t venue_id{},venue_session_id{},cancel_ack_id{};
  std::uint64_t cancel_request_id{},account_id{},order_id{};
  std::uint64_t order_revision{},reservation_id{},instrument_id{};
  Side side{};
  std::uint64_t cancelled_lots{};

  [[nodiscard]] bool valid() const noexcept {
    return envelope.valid() && venue_id && venue_session_id &&
        cancel_ack_id && cancel_request_id && account_id && order_id &&
        order_revision && reservation_id && instrument_id &&
        cancelled_lots && (side==Side::Buy || side==Side::Sell);
  }

  [[nodiscard]] auto tie() const noexcept {
    return std::tie(envelope.event_id,envelope.tenant_id,
        envelope.partition_key,envelope.producer_id,
        envelope.producer_sequence,envelope.correlation_id,
        envelope.causation_id,envelope.schema_version,venue_id,
        venue_session_id,cancel_ack_id,cancel_request_id,account_id,
        order_id,order_revision,reservation_id,instrument_id,side,
        cancelled_lots);
  }
  [[nodiscard]] bool operator==(const ExternalCancelConfirmedV1& other)
      const noexcept { return tie()==other.tie(); }
};

} // namespace gtrader::contracts
