#include <gtrader/runtime/plugin_abi_v1.h>

#include <cstdint>
#include <unistd.h>

namespace {
std::int32_t evaluate(const std::uint8_t* input,std::uint32_t input_size,
    std::uint8_t* output,std::uint32_t output_capacity,
    std::uint32_t* output_size) {
  if (!input || input_size!=2 || !output || output_capacity<1 || !output_size)
    return -1;
#ifdef GTRADER_PLUGIN_FIXTURE_CRASH
  *static_cast<volatile int*>(nullptr)=1;
#endif
#ifdef GTRADER_PLUGIN_FIXTURE_HANG
  for (;;) ::pause();
#endif
  output[0]=static_cast<std::uint8_t>(input[0]+input[1]);
  *output_size=1;
  return GTRADER_PLUGIN_OK;
}
}

extern "C" std::int32_t gtrader_plugin_query_v1(std::uint32_t version,
    std::uint32_t capacity,gtrader_plugin_api_v1* api) {
  if (version!=GTRADER_PLUGIN_ABI_V1 || capacity<sizeof(*api) || !api)
    return -1;
#ifdef GTRADER_PLUGIN_FIXTURE_SECOND_DOMAIN
  constexpr gtrader_plugin_capability_v1 capability{0x455845435f5f5631ULL,
      0x434845434b5f5f31ULL};
#else
  constexpr gtrader_plugin_capability_v1 capability{0x51554f54455f5631ULL,
      0x5349474e414c5f31ULL};
#endif
  *api={GTRADER_PLUGIN_ABI_V1,sizeof(*api),capability,2,1,&evaluate};
#ifdef GTRADER_PLUGIN_FIXTURE_WRONG_ABI
  api->abi_version=GTRADER_PLUGIN_ABI_V1+1;
#endif
  return GTRADER_PLUGIN_OK;
}
