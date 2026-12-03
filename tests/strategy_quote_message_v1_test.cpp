#include <gtrader/strategy_sim/quote_message_v1.hpp>

#include <array>
#include <cassert>
#include <cstdint>
#include <limits>

int main() {
  using namespace gtrader::strategy_sim;
  const NormalizedTopOfBookV1 quote{
      {7,22,5,0x0102030405060708},101,4,111,109,110,{2,3,20241201},
      -2,std::numeric_limits<std::int64_t>::max(),9,14};
  std::array<std::uint8_t,kQuoteMessagePayloadSizeV1> bytes{};
  const auto message=encode_quote_message_v1(77,quote,112,bytes);
  assert(message && message->kind==kQuoteMessageKindV1 &&
         message->envelope.event_id==77 && message->envelope.producer_sequence==101 &&
         message->payload.data()==bytes.data());
  assert(bytes[0]==1 && bytes[7]==8 && bytes[59]==0x31 &&
         bytes[60]==0xff && bytes[67]==0xfe && bytes[68]==0x7f &&
         bytes[99]==112);
  const auto decoded=decode_quote_message_v1(*message);
  assert(decoded && decoded->quote==quote && decoded->evaluation_time_ns==112);

  auto wrong=*message;
  wrong.kind+=1;
  assert(!decode_quote_message_v1(wrong));
  wrong=*message;
  wrong.envelope.producer_sequence=0;
  assert(!decode_quote_message_v1(wrong));
  wrong=*message;
  wrong.payload=wrong.payload.first(99);
  assert(!decode_quote_message_v1(wrong));
  const auto valid_bytes=bytes;
  assert(!encode_quote_message_v1(0,quote,112,bytes) && bytes==valid_bytes);
}
