#pragma once

#include <gtrader/runtime/message_wire_v1.hpp>
#include <gtrader/strategy_sim/in_memory_quote_evaluator_v1.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace gtrader::strategy_sim {

inline constexpr std::uint32_t kQuoteMessageKindV1=0x51424f31; // QBO1
inline constexpr std::size_t kQuoteMessagePayloadSizeV1=100;

struct QuoteObservationV1 {
  NormalizedTopOfBookV1 quote;
  std::uint64_t evaluation_time_ns{};
};

// The returned message borrows the caller's buffer. The evaluation clock is
// supplied by the simulation producer and retained for deterministic replay.
[[nodiscard]] std::optional<runtime::RuntimeMessageViewV1> encode_quote_message_v1(
    std::uint64_t event_id,const NormalizedTopOfBookV1& quote,
    std::uint64_t evaluation_time_ns,
    std::span<std::uint8_t,kQuoteMessagePayloadSizeV1> payload) noexcept;

[[nodiscard]] std::optional<QuoteObservationV1> decode_quote_message_v1(
    const runtime::RuntimeMessageViewV1& message) noexcept;

} // namespace gtrader::strategy_sim
