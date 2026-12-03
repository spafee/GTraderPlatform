#include <gtrader/runtime/plugin_abi_v1.h>
#include <gtrader/strategy_sim/quote_signal_plugin.h>

#include <cstdint>
#include <cstring>

namespace {
std::int32_t evaluate(const std::uint8_t* bytes,std::uint32_t size,
    std::uint8_t* output,std::uint32_t capacity,std::uint32_t* used) {
  if (!bytes || size!=sizeof(gtrader_quote_signal_input_v1) ||
      !output || capacity<1 || !used) return -1;
  gtrader_quote_signal_input_v1 input{};
  std::memcpy(&input,bytes,sizeof(input));
  if (input.struct_size!=sizeof(input) || !input.sequence ||
      !input.evaluation_time_ns ||
      (input.side!=GTRADER_QUOTE_SIGNAL_BUY &&
       input.side!=GTRADER_QUOTE_SIGNAL_SELL)) return -1;
  output[0]=static_cast<std::uint8_t>(input.side==GTRADER_QUOTE_SIGNAL_BUY ?
      input.ask_ticks<=input.threshold_ticks :
      input.bid_ticks>=input.threshold_ticks);
#ifdef COMMON_QUOTE_BAD_SIGNAL
  output[0]=2;
#endif
  *used=1;
  return GTRADER_PLUGIN_OK;
}
}

extern "C" std::int32_t gtrader_plugin_query_v1(std::uint32_t version,
    std::uint32_t capacity,gtrader_plugin_api_v1* api) {
  if (version!=GTRADER_PLUGIN_ABI_V1 || capacity<sizeof(*api) || !api)
    return -1;
  *api={GTRADER_PLUGIN_ABI_V1,sizeof(*api),
      {0x51554f54455f5631ULL,0x5349474e414c5f31ULL},
      sizeof(gtrader_quote_signal_input_v1),1,&evaluate};
  return GTRADER_PLUGIN_OK;
}
