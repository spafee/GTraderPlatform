#pragma once

#include <gtrader/strategy_sim/quote_intent_v1.hpp>
#include <gtrader/strategy_sim/quote_signal_plugin.h>

#include <filesystem>
#include <memory>
#include <optional>

namespace gtrader::strategy_sim {

// Owns a loaded module. An instance belongs to one worker, including
// destruction. Pass a trusted absolute path supplied by configuration.
class QuoteSignalPluginV1 {
  void* module_{};
  gtrader_quote_signal_evaluate_v1 evaluate_{};
  explicit QuoteSignalPluginV1(void* module) noexcept :module_(module) {}

public:
  ~QuoteSignalPluginV1();
  QuoteSignalPluginV1(const QuoteSignalPluginV1&)=delete;
  QuoteSignalPluginV1& operator=(const QuoteSignalPluginV1&)=delete;

  [[nodiscard]] static std::unique_ptr<QuoteSignalPluginV1> load(
      const std::filesystem::path& trusted_path) noexcept;
  [[nodiscard]] std::optional<bool> evaluate(const NormalizedTopOfBookV1& quote,
      const StrategyIntentConfigV1& config,
      std::uint64_t evaluation_time_ns) const noexcept;
};

} // namespace gtrader::strategy_sim
