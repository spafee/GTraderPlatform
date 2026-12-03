#include <gtrader/strategy_sim/quote_signal_plugin_v1.hpp>

#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <bit>
#include <dlfcn.h>
#include <new>
#include <sys/stat.h>

namespace gtrader::strategy_sim {
namespace {
constexpr char kQuerySymbol[]="gtrader_quote_signal_query_v1";
using Query=decltype(&gtrader_quote_signal_query_v1);
static_assert(sizeof(Query)==sizeof(void*));
static_assert(static_cast<std::uint32_t>(contracts::Side::Buy)==GTRADER_QUOTE_SIGNAL_BUY);
static_assert(static_cast<std::uint32_t>(contracts::Side::Sell)==GTRADER_QUOTE_SIGNAL_SELL);

bool owns_entry_point(void* symbol,const struct stat& requested) noexcept {
  Dl_info location{};
  struct stat module{};
  return symbol && ::dladdr(symbol,&location)!=0 && location.dli_fname &&
         ::stat(location.dli_fname,&module)==0 &&
         requested.st_dev==module.st_dev && requested.st_ino==module.st_ino;
}
}

QuoteSignalPluginV1::~QuoteSignalPluginV1() {
  if (module_) ::dlclose(module_);
}

std::unique_ptr<QuoteSignalPluginV1> QuoteSignalPluginV1::load(
    const std::filesystem::path& trusted_path) noexcept {
  if (runtime::HotPathIoScopeV1::active() || !trusted_path.is_absolute() ||
      trusted_path.native().find('\0')!=std::filesystem::path::string_type::npos)
    return {};
  struct stat requested{};
  if (::stat(trusted_path.c_str(),&requested)!=0 || !S_ISREG(requested.st_mode))
    return {};
  void* module=::dlopen(trusted_path.c_str(),RTLD_NOW|RTLD_LOCAL);
  if (!module) return {};
  std::unique_ptr<QuoteSignalPluginV1> plugin(new(std::nothrow) QuoteSignalPluginV1(module));
  if (!plugin) {
    ::dlclose(module);
    return {};
  }
  const auto symbol=::dlsym(module,kQuerySymbol);
  if (!owns_entry_point(symbol,requested)) return {};
  const auto query=std::bit_cast<Query>(symbol);
  gtrader_quote_signal_api_v1 api{};
  if (query(GTRADER_QUOTE_SIGNAL_ABI_V1,sizeof(api),&api)!=GTRADER_QUOTE_SIGNAL_OK ||
      api.abi_version!=GTRADER_QUOTE_SIGNAL_ABI_V1 || api.struct_size!=sizeof(api) ||
      !api.evaluate) return {};
  plugin->evaluate_=api.evaluate;
  return plugin;
}

std::optional<bool> QuoteSignalPluginV1::evaluate(
    const NormalizedTopOfBookV1& quote,const StrategyIntentConfigV1& config,
    std::uint64_t evaluation_time_ns) const noexcept {
  if (runtime::HotPathIoScopeV1::active()) return {};
  const gtrader_quote_signal_input_v1 input{
      sizeof(gtrader_quote_signal_input_v1),static_cast<std::uint32_t>(config.side),
      quote.sequence,evaluation_time_ns,quote.bid_ticks,quote.ask_ticks,
      config.threshold_ticks,quote.bid_lots,quote.ask_lots};
  std::uint32_t signal=2;
  if (evaluate_(&input,&signal)!=GTRADER_QUOTE_SIGNAL_OK || signal>1) return {};
  return signal==1;
}

} // namespace gtrader::strategy_sim
