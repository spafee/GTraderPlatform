#pragma once

#include <gtrader/runtime/plugin_process_v1.hpp>
#include <gtrader/runtime/approved_plugin_session_v1.hpp>
#include <gtrader/strategy_sim/in_memory_quote_evaluator_v1.hpp>

#include <array>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace gtrader::strategy_sim {

[[nodiscard]] bool common_quote_plugin_digests_v1(
    const StrategyIntentConfigV1& config,
    std::array<std::uint8_t,32>& scope_digest,
    std::array<std::uint8_t,32>& configuration_digest) noexcept;

class DurableCommonPluginDecisionV1;
class CommonQuoteSignalPluginV1;

class CommonQuoteSignalEvidenceV1 {
  NormalizedTopOfBookV1 input_;
  StrategyIntentConfigV1 config_;
  std::uint64_t evaluated_{};
  bool signal{};
  runtime::ApprovedPluginEvaluationV1 evaluation;
  CommonQuoteSignalEvidenceV1(const NormalizedTopOfBookV1& input,
      const StrategyIntentConfigV1& config,std::uint64_t evaluated,bool value,
      runtime::ApprovedPluginEvaluationV1 approved)
      :input_(input),config_(config),evaluated_(evaluated),signal(value),evaluation(std::move(approved)) {}
  friend class CommonQuoteSignalPluginV1;
  friend class DurableCommonPluginDecisionV1;
public:
  [[nodiscard]] bool matches(const NormalizedTopOfBookV1& input,
      const StrategyIntentConfigV1& config,std::uint64_t evaluated) const noexcept {
    return input_==input && config_==config && evaluated_==evaluated;
  }
  [[nodiscard]] bool signal_value() const noexcept { return signal; }
  [[nodiscard]] const runtime::ApprovedPluginEvaluationV1&
  approved_evaluation() const noexcept { return evaluation; }
  CommonQuoteSignalEvidenceV1(const CommonQuoteSignalEvidenceV1&)=default;
  CommonQuoteSignalEvidenceV1(CommonQuoteSignalEvidenceV1&&)=default;
  CommonQuoteSignalEvidenceV1& operator=(const CommonQuoteSignalEvidenceV1&)=default;
  CommonQuoteSignalEvidenceV1& operator=(CommonQuoteSignalEvidenceV1&&)=default;
};

// Preview adapter for offline comparison only. It does not bind GPR1 approval
// or grant any Strategy route authority.
class CommonQuoteSignalPluginV1 {
  std::filesystem::path module_,helper_;
  std::array<std::uint8_t,32> module_digest_{},helper_digest_{};
  std::optional<StrategyIntentConfigV1> approved_config_;
  std::unique_ptr<runtime::ApprovedPluginSessionV1> approved_;
  runtime::PluginProcessV1 process_;
  CommonQuoteSignalPluginV1(std::filesystem::path module,
      std::filesystem::path helper,std::array<std::uint8_t,32> module_digest,
      std::array<std::uint8_t,32> helper_digest)
      :module_(std::move(module)),helper_(std::move(helper)),
       module_digest_(module_digest),helper_digest_(helper_digest) {}
public:
  [[nodiscard]] static std::unique_ptr<CommonQuoteSignalPluginV1> load(
      const std::filesystem::path& module,const std::filesystem::path& helper,
      std::array<std::uint8_t,32> module_digest,
      std::array<std::uint8_t,32> helper_digest) noexcept;
  [[nodiscard]] static std::unique_ptr<CommonQuoteSignalPluginV1> load_approved(
      const std::filesystem::path& module,const std::filesystem::path& helper,
      std::span<const std::filesystem::path> approval_paths,
      const StrategyIntentConfigV1& config) noexcept;
  [[nodiscard]] std::optional<bool> evaluate(
      const NormalizedTopOfBookV1& quote,const StrategyIntentConfigV1& config,
      std::uint64_t evaluation_time_ns) noexcept;
  // Only an approved GPA2 session can return a witness. This remains a
  // worker-side candidate and does not authorize an economic route.
  [[nodiscard]] std::optional<CommonQuoteSignalEvidenceV1>
  evaluate_approved_with_evidence(const NormalizedTopOfBookV1& quote,
      const StrategyIntentConfigV1& config,
      std::uint64_t evaluation_time_ns) noexcept;
};

} // namespace gtrader::strategy_sim
