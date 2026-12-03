#include <gtrader/strategy_sim/quote_message_v1.hpp>

#include <bit>

namespace gtrader::strategy_sim {
namespace {

static_assert(kQuoteMessagePayloadSizeV1==12*sizeof(std::uint64_t)+sizeof(std::uint32_t));

template<class UInt>
void put(std::span<std::uint8_t>& output,UInt value) noexcept {
  for (std::size_t i=sizeof(UInt);i>0;--i) {
    output[i-1]=static_cast<std::uint8_t>(value);
    value=static_cast<UInt>(value>>8);
  }
  output=output.subspan(sizeof(UInt));
}

template<class UInt>
UInt take(std::span<const std::uint8_t>& input) noexcept {
  UInt value{};
  for (const auto byte : input.first(sizeof(UInt)))
    value=static_cast<UInt>((value<<8)|byte);
  input=input.subspan(sizeof(UInt));
  return value;
}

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
  put(fields,source.epoch);
  put(fields,quote.venue);
  put(fields,quote.instrument);
  put(fields,quote.exchange_time_ns);
  put(fields,quote.receive_time_ns);
  put(fields,quote.trading_day.calendar_id);
  put(fields,quote.trading_day.calendar_revision);
  put(fields,quote.trading_day.yyyymmdd);
  put(fields,std::bit_cast<std::uint64_t>(quote.bid_ticks));
  put(fields,std::bit_cast<std::uint64_t>(quote.ask_ticks));
  put(fields,quote.bid_lots);
  put(fields,quote.ask_lots);
  put(fields,evaluation_time_ns);
  return runtime::RuntimeMessageViewV1{event,kQuoteMessageKindV1,payload};
}

std::optional<QuoteObservationV1> decode_quote_message_v1(
    const runtime::RuntimeMessageViewV1& message) noexcept {
  const auto& event=message.envelope;
  if (message.kind!=kQuoteMessageKindV1 || !event.valid() ||
      message.payload.size()!=kQuoteMessagePayloadSizeV1) return {};
  auto fields=message.payload;
  const NormalizedTopOfBookV1 quote{
      {event.tenant_id,event.producer_id,event.partition_key,take<std::uint64_t>(fields)},
      event.producer_sequence,
      take<std::uint64_t>(fields),take<std::uint64_t>(fields),
      take<std::uint64_t>(fields),take<std::uint64_t>(fields),
      {take<std::uint64_t>(fields),take<std::uint64_t>(fields),take<std::uint32_t>(fields)},
      std::bit_cast<std::int64_t>(take<std::uint64_t>(fields)),
      std::bit_cast<std::int64_t>(take<std::uint64_t>(fields)),
      take<std::uint64_t>(fields),take<std::uint64_t>(fields)};
  return QuoteObservationV1{quote,take<std::uint64_t>(fields)};
}

} // namespace gtrader::strategy_sim
