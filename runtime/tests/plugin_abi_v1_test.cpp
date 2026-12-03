#include <gtrader/runtime/plugin_abi_v1.hpp>

#include <cassert>
#include <cstdint>

namespace {
std::int32_t evaluate(const std::uint8_t*,std::uint32_t,
    std::uint8_t*,std::uint32_t,std::uint32_t*) { return 0; }
}

int main() {
  using gtrader::runtime::PluginCapabilityV1;
  using gtrader::runtime::PluginDescriptorStatusV1;
  using gtrader::runtime::validate_plugin_descriptor_v1;
  constexpr PluginCapabilityV1 quote_capability{0x51554f54455f5631ULL,
      0x5349474e414c5f31ULL};
  constexpr PluginCapabilityV1 other_capability{0x455845435f5f5631ULL,
      0x434845434b5f5f31ULL};
  gtrader_plugin_api_v1 api{GTRADER_PLUGIN_ABI_V1,sizeof(gtrader_plugin_api_v1),
      {quote_capability.high,quote_capability.low},32,8,&evaluate};
  assert(validate_plugin_descriptor_v1(api,quote_capability,32,8)==
      PluginDescriptorStatusV1::Ok);
  assert(validate_plugin_descriptor_v1(api,other_capability,32,8)==
      PluginDescriptorStatusV1::WrongCapability);
  api.abi_version=2;
  assert(validate_plugin_descriptor_v1(api,quote_capability,32,8)==
      PluginDescriptorStatusV1::WrongVersion);
  api.abi_version=GTRADER_PLUGIN_ABI_V1;
  api.struct_size=sizeof(api)-1;
  assert(validate_plugin_descriptor_v1(api,quote_capability,32,8)==
      PluginDescriptorStatusV1::WrongLayout);
  api.struct_size=sizeof(api);
  api.evaluate=nullptr;
  assert(validate_plugin_descriptor_v1(api,quote_capability,32,8)==
      PluginDescriptorStatusV1::WrongLayout);
  api.evaluate=&evaluate;
  api.max_input_bytes=31;
  assert(validate_plugin_descriptor_v1(api,quote_capability,32,8)==
      PluginDescriptorStatusV1::WrongBounds);
}
