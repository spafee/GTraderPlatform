#include <gtrader/strategy_sim/quote_message_v1.hpp>
#include <gtrader/runtime/detail/message_byte_order_v1.hpp>

#include <bit>

namespace gtrader::strategy_sim {
namespace {
using runtime::detail::put_be;
using runtime::detail::take_be;
static_assert(kQuoteMessagePayloadSizeV1==12*sizeof(std::uint64_t)+sizeof(std::uint32_t));

} // namespace

std::optional<runtime::RuntimeMessageViewV1> encode_quote_message_v1(
    std::uint64_t event_id,const NormalizedTopOfBookV1& quote,
    std::uint64_t evaluation_time_ns,
    std::span<std::uint8_t,kQuoteMessagePayloadSizeV1> payload) noexcept {
  const auto& source=quote.source;
  const runtime::EventEnvelopeV1 event{
      event_id,source.tenant,source.partition,source.feed,quote.sequence};
  if (!event.valid()) return {};

  std::span<std::uint8_t> fields=payload;
  put_be(fields,source.epoch);
  put_be(fields,quote.venue);
  put_be(fields,quote.instrument);
  put_be(fields,quote.exchange_time_ns);
  put_be(fields,quote.receive_time_ns);
  put_be(fields,quote.trading_day.calendar_id);
  put_be(fields,quote.trading_day.calendar_revision);
  put_be(fields,quote.trading_day.yyyymmdd);
  put_be(fields,std::bit_cast<std::uint64_t>(quote.bid_ticks));
  put_be(fields,std::bit_cast<std::uint64_t>(quote.ask_ticks));
  put_be(fields,quote.bid_lots);
  put_be(fields,quote.ask_lots);
  put_be(fields,evaluation_time_ns);
  return runtime::RuntimeMessageViewV1{event,kQuoteMessageKindV1,payload};
}

std::optional<QuoteObservationV1> decode_quote_message_v1(
    const runtime::RuntimeMessageViewV1& message) noexcept {
  const auto& event=message.envelope;
  if (message.kind!=kQuoteMessageKindV1 || !event.valid() ||
      message.payload.size()!=kQuoteMessagePayloadSizeV1) return {};
  auto fields=message.payload;
  const NormalizedTopOfBookV1 quote{
      {event.tenant_id,event.producer_id,event.partition_key,take_be<std::uint64_t>(fields)},
      event.producer_sequence,
      take_be<std::uint64_t>(fields),take_be<std::uint64_t>(fields),
      take_be<std::uint64_t>(fields),take_be<std::uint64_t>(fields),
      {take_be<std::uint64_t>(fields),take_be<std::uint64_t>(fields),take_be<std::uint32_t>(fields)},
      std::bit_cast<std::int64_t>(take_be<std::uint64_t>(fields)),
      std::bit_cast<std::int64_t>(take_be<std::uint64_t>(fields)),
      take_be<std::uint64_t>(fields),take_be<std::uint64_t>(fields)};
  return QuoteObservationV1{quote,take_be<std::uint64_t>(fields)};
}

} // namespace gtrader::strategy_sim
