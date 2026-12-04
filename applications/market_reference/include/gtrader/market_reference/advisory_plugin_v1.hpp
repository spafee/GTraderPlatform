#pragma once

#include <gtrader/market_reference/durable_market_reference_v1.hpp>
#include <gtrader/runtime/plugin_process_v1.hpp>
#include <gtrader/runtime/approved_plugin_session_v1.hpp>

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <utility>

namespace gtrader::market_reference {

[[nodiscard]] bool reference_advisory_plugin_digests_v1(
    const TrustedMarketReferenceCutV1& cut,std::uint32_t max_tick_scale,
    std::array<std::uint8_t,32>& scope_digest,
    std::array<std::uint8_t,32>& configuration_digest) noexcept;

// Offline worker-side observation only. A plugin result cannot publish,
// replace or approve a MarketReference cut and carries no trading authority.
class ReferenceAdvisoryPluginV1 {
  std::filesystem::path module_,helper_;
  std::array<std::uint8_t,32> module_digest_{},helper_digest_{};
  std::optional<std::array<std::uint8_t,32>> approved_scope_digest_;
  std::optional<std::uint32_t> approved_max_tick_scale_;
  std::unique_ptr<runtime::ApprovedPluginSessionV1> approved_;
  runtime::PluginProcessV1 process_;
  ReferenceAdvisoryPluginV1(std::filesystem::path module,
      std::filesystem::path helper,std::array<std::uint8_t,32> module_digest,
      std::array<std::uint8_t,32> helper_digest)
      :module_(std::move(module)),helper_(std::move(helper)),
       module_digest_(module_digest),helper_digest_(helper_digest) {}
public:
  [[nodiscard]] static std::unique_ptr<ReferenceAdvisoryPluginV1> load(
      const std::filesystem::path& module,const std::filesystem::path& helper,
      std::array<std::uint8_t,32> module_digest,
      std::array<std::uint8_t,32> helper_digest) noexcept;
  [[nodiscard]] static std::unique_ptr<ReferenceAdvisoryPluginV1> load_approved(
      const std::filesystem::path& module,const std::filesystem::path& helper,
      std::span<const std::filesystem::path> approval_paths,
      const TrustedMarketReferenceCutV1& cut,
      std::uint32_t max_tick_scale) noexcept;
  // true requests operator review when the module judges the verified cut
  // against a configured maximum tick scale. Unavailable never means false.
  [[nodiscard]] std::optional<bool> evaluate(
      const TrustedMarketReferenceCutV1& cut,
      std::uint32_t max_tick_scale) noexcept;
};

} // namespace gtrader::market_reference
