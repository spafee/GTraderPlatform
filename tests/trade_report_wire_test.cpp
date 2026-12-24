#ifdef NDEBUG
#undef NDEBUG
#endif
#include <gtrader/execution/trade_report_message_v1.hpp>
#include <array>
#include <cassert>

using namespace gtrader;

int main() {
  const execution::TradeReportV1 original{
      {10,20,30,40,50,60,70},2,3,4,5,6,7,8,contracts::Side::Sell,9,-17};
  std::array<std::uint8_t,execution::kTradeReportMessagePayloadSizeV1> bytes{};
  constexpr std::array<std::uint8_t,execution::kTradeReportMessagePayloadSizeV1> golden{
      0,0,0,0,0,0,0,1,
      0,0,0,0,0,0,0,2,
      0,0,0,0,0,0,0,3,
      0,0,0,0,0,0,0,4,
      0,0,0,0,0,0,0,5,
      0,0,0,0,0,0,0,6,
      0,0,0,0,0,0,0,7,
      0,0,0,0,0,0,0,8,
      2,
      0,0,0,0,0,0,0,9,
      0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xef};
  const auto encoded=execution::encode_trade_report_message_v1(original,1,bytes);
  assert(encoded && bytes==golden);
  const auto decoded=execution::decode_trade_report_message_v1(
      {original.envelope,execution::kTradeReportMessageKindV1,golden});
  assert(decoded && decoded->source_epoch==1 &&
         decoded->report.venue_session_id==6 && decoded->report.price_ticks==-17 &&
         decoded->report.side==contracts::Side::Sell && decoded->report.quantity_lots==9 &&
         decoded->report.envelope.causation_id==70);
  auto invalid=*encoded;
  ++invalid.kind;
  assert(!execution::decode_trade_report_message_v1(invalid));
  invalid=*encoded;
  invalid.payload=invalid.payload.first(bytes.size()-1);
  assert(!execution::decode_trade_report_message_v1(invalid));
  assert(!execution::encode_trade_report_message_v1(original,0,bytes) && bytes==golden);
  bytes[7]=0;
  assert(!execution::decode_trade_report_message_v1(*encoded));
}
