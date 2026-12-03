#pragma once

#include <gtrader/strategy_sim/quote_intent_v1.hpp>
#include <gtrader/strategy_sim/quote_signal_plugin.h>

#include <filesystem>
#include <array>
#include <memory>
#include <optional>
#include <sys/types.h>
#include <utility>

namespace gtrader::strategy_sim {

using QuoteSignalArtifactSha256V1=std::array<std::uint8_t,32>;
struct QuoteSignalArtifactRequirementV1 {
  bool require_sha256{};
  std::optional<QuoteSignalArtifactSha256V1> expected_sha256;
};

// One worker owns the evaluator and reaps the helpers it spawns. Native
// module code runs in the helper at the trusted absolute executable path.
class QuoteSignalPluginV1 {
  std::filesystem::path plugin_path_,helper_path_;
  QuoteSignalArtifactRequirementV1 artifact_;
  pid_t pending_child_{};
  QuoteSignalPluginV1(std::filesystem::path plugin,std::filesystem::path helper,
      QuoteSignalArtifactRequirementV1 artifact)
      :plugin_path_(std::move(plugin)),helper_path_(std::move(helper)),
       artifact_(std::move(artifact)) {}

public:
  ~QuoteSignalPluginV1();
  QuoteSignalPluginV1(const QuoteSignalPluginV1&)=delete;
  QuoteSignalPluginV1& operator=(const QuoteSignalPluginV1&)=delete;

  [[nodiscard]] static std::unique_ptr<QuoteSignalPluginV1> load(
      const std::filesystem::path& trusted_path,
      const std::filesystem::path& trusted_helper_path,
      QuoteSignalArtifactRequirementV1 artifact={}) noexcept;
  [[nodiscard]] std::optional<bool> evaluate(const NormalizedTopOfBookV1& quote,
      const StrategyIntentConfigV1& config,
      std::uint64_t evaluation_time_ns) noexcept;
};

} // namespace gtrader::strategy_sim
