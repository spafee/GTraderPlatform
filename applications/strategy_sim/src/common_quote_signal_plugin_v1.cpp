#include <gtrader/strategy_sim/common_quote_signal_plugin_v1.hpp>
#include <gtrader/strategy_sim/quote_signal_plugin.h>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace gtrader::strategy_sim {
namespace {
constexpr runtime::PluginCapabilityV1 kQuoteCapability{
    0x51554f54455f5631ULL,0x5349474e414c5f31ULL};
static_assert(static_cast<std::uint32_t>(contracts::Side::Buy)==
    GTRADER_QUOTE_SIGNAL_BUY);
static_assert(static_cast<std::uint32_t>(contracts::Side::Sell)==
    GTRADER_QUOTE_SIGNAL_SELL);

std::array<std::uint8_t,sizeof(gtrader_quote_signal_input_v1)> encode(
    const gtrader_quote_signal_input_v1& input) noexcept {
  std::array<std::uint8_t,sizeof(input)> bytes{};
  const auto copy=[&](std::size_t offset,const auto& field) {
    std::memcpy(bytes.data()+offset,&field,sizeof(field));
  };
  copy(offsetof(gtrader_quote_signal_input_v1,struct_size),input.struct_size);
  copy(offsetof(gtrader_quote_signal_input_v1,side),input.side);
  copy(offsetof(gtrader_quote_signal_input_v1,sequence),input.sequence);
  copy(offsetof(gtrader_quote_signal_input_v1,evaluation_time_ns),
      input.evaluation_time_ns);
  copy(offsetof(gtrader_quote_signal_input_v1,bid_ticks),input.bid_ticks);
  copy(offsetof(gtrader_quote_signal_input_v1,ask_ticks),input.ask_ticks);
  copy(offsetof(gtrader_quote_signal_input_v1,threshold_ticks),
      input.threshold_ticks);
  copy(offsetof(gtrader_quote_signal_input_v1,bid_lots),input.bid_lots);
  copy(offsetof(gtrader_quote_signal_input_v1,ask_lots),input.ask_lots);
  return bytes;
}
}

std::unique_ptr<CommonQuoteSignalPluginV1> CommonQuoteSignalPluginV1::load(
    const std::filesystem::path& module,const std::filesystem::path& helper,
    std::array<std::uint8_t,32> module_digest,
    std::array<std::uint8_t,32> helper_digest) noexcept {
  if (runtime::HotPathIoScopeV1::active() || !module.is_absolute() ||
      !helper.is_absolute() ||
      std::all_of(module_digest.begin(),module_digest.end(),
          [](std::uint8_t byte) { return byte==0; }) ||
      std::all_of(helper_digest.begin(),helper_digest.end(),
          [](std::uint8_t byte) { return byte==0; })) return {};
  try {
    return std::unique_ptr<CommonQuoteSignalPluginV1>(
        new CommonQuoteSignalPluginV1(module,helper,module_digest,helper_digest));
  } catch (...) { return {}; }
}

std::optional<bool> CommonQuoteSignalPluginV1::evaluate(
    const NormalizedTopOfBookV1& quote,const StrategyIntentConfigV1& config,
    std::uint64_t evaluation_time_ns) noexcept {
  const gtrader_quote_signal_input_v1 input{
      sizeof(gtrader_quote_signal_input_v1),
      static_cast<std::uint32_t>(config.side),quote.sequence,evaluation_time_ns,
      quote.bid_ticks,quote.ask_ticks,config.threshold_ticks,
      quote.bid_lots,quote.ask_lots};
  const auto bytes=encode(input);
  const auto output=process_.run_pinned(helper_.c_str(),module_.c_str(),
      kQuoteCapability,helper_digest_,module_digest_,bytes,1,
      std::chrono::seconds(2));
  if (!output || output->size()!=1 || (*output)[0]>1) return {};
  return (*output)[0]!=0;
}

} // namespace gtrader::strategy_sim
