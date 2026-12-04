#pragma once

#include <gtrader/runtime/durable_plugin_approval_v1.hpp>
#include <gtrader/runtime/plugin_process_v1.hpp>

#include <chrono>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace gtrader::runtime {

struct PluginApprovalExpectationV1 {
  std::array<std::uint8_t,32> scope_digest{},configuration_digest{};
  PluginCapabilityV1 capability{};
  std::uint32_t input_schema_version{},output_schema_version{};
  std::uint32_t input_bytes{},output_bytes{};
};

struct ApprovedPluginEvaluationV1 {
  PluginApprovalTipV1 approval{};
  std::uint64_t source_sequence{};
  std::vector<std::uint8_t> payload;
};

// Offline worker-side activation of an exact approval chain. The result is a
// candidate payload only; the domain owner validates it and retains authority.
class ApprovedPluginSessionV1 {
  std::filesystem::path module_,helper_;
  std::vector<std::filesystem::path> approval_paths_;
  PluginApprovalTipV1 tip_;
  PluginProcessV1 process_;
  ApprovedPluginSessionV1(std::filesystem::path module,
      std::filesystem::path helper,
      std::vector<std::filesystem::path> approval_paths,
      PluginApprovalTipV1 tip)
      :module_(std::move(module)),helper_(std::move(helper)),
       approval_paths_(std::move(approval_paths)),tip_(std::move(tip)) {}
public:
  [[nodiscard]] static std::unique_ptr<ApprovedPluginSessionV1> load(
      const std::filesystem::path& module,
      const std::filesystem::path& helper,
      std::span<const std::filesystem::path> approval_paths,
      const PluginApprovalExpectationV1& expected) noexcept;
  [[nodiscard]] const PluginRolloutManifestV1& manifest() const noexcept {
    return tip_.manifest;
  }
  [[nodiscard]] std::optional<std::vector<std::uint8_t>> evaluate(
      std::uint64_t source_sequence,std::span<const std::uint8_t> input,
      std::chrono::milliseconds timeout) noexcept;
  // The exact approved generation observed before and after one evaluation.
  // The domain must bind this witness to its durable effect proof and recheck
  // the current approval at each effect boundary.
  [[nodiscard]] std::optional<ApprovedPluginEvaluationV1>
  evaluate_with_evidence(std::uint64_t source_sequence,
      std::span<const std::uint8_t> input,
      std::chrono::milliseconds timeout) noexcept;
};

} // namespace gtrader::runtime
