#pragma once

#include <gtrader/runtime/plugin_abi_v1.h>

#include <cstdint>

namespace gtrader::runtime {

struct PluginCapabilityV1 {
  std::uint64_t high{};
  std::uint64_t low{};
  bool operator==(const PluginCapabilityV1&) const = default;
};

enum class PluginDescriptorStatusV1 {
  Ok,
  WrongVersion,
  WrongLayout,
  WrongCapability,
  WrongBounds
};

[[nodiscard]] inline PluginDescriptorStatusV1 validate_plugin_descriptor_v1(
    const gtrader_plugin_api_v1& api,PluginCapabilityV1 expected,
    std::uint32_t input_bytes,std::uint32_t output_bytes) noexcept {
  if (api.abi_version!=GTRADER_PLUGIN_ABI_V1)
    return PluginDescriptorStatusV1::WrongVersion;
  if (api.struct_size!=sizeof(api) || !api.evaluate)
    return PluginDescriptorStatusV1::WrongLayout;
  if (api.capability.high!=expected.high || api.capability.low!=expected.low)
    return PluginDescriptorStatusV1::WrongCapability;
  if (!input_bytes || !output_bytes || api.max_input_bytes<input_bytes ||
      api.max_output_bytes<output_bytes)
    return PluginDescriptorStatusV1::WrongBounds;
  return PluginDescriptorStatusV1::Ok;
}

} // namespace gtrader::runtime
