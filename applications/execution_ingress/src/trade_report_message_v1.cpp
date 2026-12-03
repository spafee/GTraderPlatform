#include <gtrader/execution/trade_report_message_v1.hpp>
#include <gtrader/runtime/detail/message_byte_order_v1.hpp>

#include <bit>

namespace gtrader::execution {
namespace {
using runtime::detail::put_be;
using runtime::detail::take_be;
static_assert(kTradeReportMessagePayloadSizeV1==10*sizeof(std::uint64_t)+1);
}

std::optional<runtime::RuntimeMessageViewV1> encode_trade_report_message_v1(
    const TradeReportV1& report,std::uint64_t source_epoch,
    std::span<std::uint8_t,kTradeReportMessagePayloadSizeV1> payload) noexcept {
  if (!report.envelope.valid() || !source_epoch) return {};

  std::span<std::uint8_t> fields=payload;
  put_be(fields,source_epoch);
  put_be(fields,report.execution_id);
  put_be(fields,report.order_id);
  put_be(fields,report.order_revision);
  put_be(fields,report.account_id);
  put_be(fields,report.venue_session_id);
  put_be(fields,report.venue_id);
  put_be(fields,report.instrument_id);
  put_be(fields,static_cast<std::uint8_t>(report.side));
  put_be(fields,report.quantity_lots);
  put_be(fields,std::bit_cast<std::uint64_t>(report.price_ticks));
  return runtime::RuntimeMessageViewV1{report.envelope,kTradeReportMessageKindV1,payload};
}

std::optional<TransportedTradeReportV1> decode_trade_report_message_v1(
    const runtime::RuntimeMessageViewV1& message) noexcept {
  if (message.kind!=kTradeReportMessageKindV1 || !message.envelope.valid() ||
      message.payload.size()!=kTradeReportMessagePayloadSizeV1) return {};
  auto fields=message.payload;
  const auto epoch=take_be<std::uint64_t>(fields);
  if (!epoch) return {};
  const TradeReportV1 report{
      message.envelope,take_be<std::uint64_t>(fields),take_be<std::uint64_t>(fields),
      take_be<std::uint64_t>(fields),take_be<std::uint64_t>(fields),
      take_be<std::uint64_t>(fields),take_be<std::uint64_t>(fields),
      take_be<std::uint64_t>(fields),static_cast<contracts::Side>(take_be<std::uint8_t>(fields)),
      take_be<std::uint64_t>(fields),std::bit_cast<std::int64_t>(take_be<std::uint64_t>(fields))};
  return TransportedTradeReportV1{report,epoch};
}

} // namespace gtrader::execution
