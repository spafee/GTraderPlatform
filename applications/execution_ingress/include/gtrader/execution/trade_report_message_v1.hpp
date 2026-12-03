#pragma once

#include <gtrader/execution/fact_ledger.hpp>
#include <gtrader/runtime/message_wire_v1.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace gtrader::execution {

inline constexpr std::uint32_t kTradeReportMessageKindV1=0x54525031; // TRP1
inline constexpr std::size_t kTradeReportMessagePayloadSizeV1=81;

struct TransportedTradeReportV1 {
  TradeReportV1 report;
  std::uint64_t source_epoch{};
};

// The encoded view borrows the caller's payload buffer.
[[nodiscard]] std::optional<runtime::RuntimeMessageViewV1>
encode_trade_report_message_v1(const TradeReportV1& report,std::uint64_t source_epoch,
    std::span<std::uint8_t,kTradeReportMessagePayloadSizeV1> payload) noexcept;

// Decode framing and source epoch. Economic validation belongs to Ingress.
[[nodiscard]] std::optional<TransportedTradeReportV1> decode_trade_report_message_v1(
    const runtime::RuntimeMessageViewV1& message) noexcept;

} // namespace gtrader::execution
