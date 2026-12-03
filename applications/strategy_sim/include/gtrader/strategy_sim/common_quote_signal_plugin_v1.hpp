#pragma once

#include <gtrader/runtime/plugin_process_v1.hpp>
#include <gtrader/strategy_sim/quote_intent_v1.hpp>

#include <array>
#include <filesystem>
#include <memory>
#include <optional>
#include <utility>

namespace gtrader::strategy_sim {

// Preview adapter for offline comparison only. It does not bind GPR1 approval
// or grant any Strategy route authority.
class CommonQuoteSignalPluginV1 {
  std::filesystem::path module_,helper_;
  std::array<std::uint8_t,32> digest_{};
  runtime::PluginProcessV1 process_;
  CommonQuoteSignalPluginV1(std::filesystem::path module,
      std::filesystem::path helper,std::array<std::uint8_t,32> digest)
      :module_(std::move(module)),helper_(std::move(helper)),digest_(digest) {}
public:
  [[nodiscard]] static std::unique_ptr<CommonQuoteSignalPluginV1> load(
      const std::filesystem::path& module,const std::filesystem::path& helper,
      std::array<std::uint8_t,32> digest) noexcept;
  [[nodiscard]] std::optional<bool> evaluate(
      const NormalizedTopOfBookV1& quote,const StrategyIntentConfigV1& config,
      std::uint64_t evaluation_time_ns) noexcept;
};

} // namespace gtrader::strategy_sim
