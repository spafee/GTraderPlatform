#include <gtrader/market_reference/reference_advisory_plugin.h>
#include <gtrader/runtime/plugin_abi_v1.h>

#include <cstdint>
#include <cstring>

namespace {
std::int32_t evaluate(const std::uint8_t* bytes,std::uint32_t size,
    std::uint8_t* output,std::uint32_t capacity,std::uint32_t* used) {
  if (!bytes || size!=sizeof(gtrader_reference_advisory_input_v1) ||
      !output || capacity<1 || !used) return -1;
  gtrader_reference_advisory_input_v1 input{};
  std::memcpy(&input,bytes,sizeof(input));
  if (input.struct_size!=sizeof(input) || input.max_tick_scale>9 ||
      !input.publication_sequence || !input.tenant_id || !input.venue_id ||
      !input.instrument_id || input.tick_coefficient<=0 ||
      input.tick_scale>9 || input.reserved) return -1;
  output[0]=static_cast<std::uint8_t>(input.tick_scale>input.max_tick_scale);
  *used=1;
  return GTRADER_PLUGIN_OK;
}
}

extern "C" std::int32_t gtrader_plugin_query_v1(std::uint32_t version,
    std::uint32_t capacity,gtrader_plugin_api_v1* api) {
  if (version!=GTRADER_PLUGIN_ABI_V1 || capacity<sizeof(*api) || !api)
    return -1;
  *api={GTRADER_PLUGIN_ABI_V1,sizeof(*api),
      {GTRADER_REFERENCE_ADVISORY_CAPABILITY_HIGH,
       GTRADER_REFERENCE_ADVISORY_CAPABILITY_LOW},
      sizeof(gtrader_reference_advisory_input_v1),1,&evaluate};
  return GTRADER_PLUGIN_OK;
}
