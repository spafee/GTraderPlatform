#include <gtrader/runtime/approved_plugin_session_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <string>

namespace gtrader::runtime {
namespace {
bool valid_path(const std::filesystem::path& path) {
  return path.is_absolute() && path.native().find('\0')==std::string::npos;
}
}

std::unique_ptr<ApprovedPluginSessionV1> ApprovedPluginSessionV1::load(
    const std::filesystem::path& module,const std::filesystem::path& helper,
    std::span<const std::filesystem::path> approval_paths,
    const PluginApprovalExpectationV1& expected) noexcept {
  if (HotPathIoScopeV1::active()) return {};
  try {
    if (!valid_path(module) || !valid_path(helper)) return {};
    auto tip=DurablePluginApprovalV1::recover(approval_paths,
        expected.scope_digest,expected.capability);
    if (!tip) return {};
    const auto& m=tip->manifest;
    if (m.abi_version!=GTRADER_PLUGIN_ABI_V1 ||
        m.configuration_digest!=expected.configuration_digest ||
        m.input_schema_version!=expected.input_schema_version ||
        m.output_schema_version!=expected.output_schema_version ||
        m.input_bytes!=expected.input_bytes ||
        m.output_bytes!=expected.output_bytes) return {};
    return std::unique_ptr<ApprovedPluginSessionV1>(
        new ApprovedPluginSessionV1(module,helper,
            {approval_paths.begin(),approval_paths.end()},std::move(*tip)));
  } catch (...) { return {}; }
}

std::optional<std::vector<std::uint8_t>> ApprovedPluginSessionV1::evaluate(
    std::uint64_t source_sequence,std::span<const std::uint8_t> input,
    std::chrono::milliseconds timeout) noexcept {
  if (HotPathIoScopeV1::active() ||
      !plugin_rollout_selects_v1(tip_.manifest,source_sequence) ||
      input.size()!=tip_.manifest.input_bytes) return {};
  const auto check=[&] {
    return DurablePluginApprovalV1::recover(approval_paths_,
        tip_.manifest.scope_digest,tip_.manifest.capability)==
        std::optional<PluginApprovalTipV1>(tip_);
  };
  if (!check()) return {};
  const auto result=process_.run_pinned(helper_.c_str(),module_.c_str(),
      tip_.manifest.capability,tip_.manifest.helper_digest,
      tip_.manifest.module_digest,input,tip_.manifest.output_bytes,timeout);
  return check() ? result : std::nullopt;
}

} // namespace gtrader::runtime
