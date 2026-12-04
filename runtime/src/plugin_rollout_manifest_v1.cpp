#include <gtrader/runtime/plugin_rollout_manifest_v1.hpp>

#include <algorithm>
#include <limits>

namespace gtrader::runtime {
namespace {
bool nonzero(const std::array<std::uint8_t,32>& digest) noexcept {
  return std::any_of(digest.begin(),digest.end(),
      [](std::uint8_t value) { return value!=0; });
}
bool same_cycle(const PluginRolloutManifestV1& a,
    const PluginRolloutManifestV1& b) noexcept {
  return a.capability.high==b.capability.high &&
      a.capability.low==b.capability.low &&
      a.abi_version==b.abi_version &&
      a.input_schema_version==b.input_schema_version &&
      a.output_schema_version==b.output_schema_version &&
      a.input_bytes==b.input_bytes && a.output_bytes==b.output_bytes &&
      a.scope_digest==b.scope_digest && a.module_digest==b.module_digest &&
      a.helper_digest==b.helper_digest &&
      a.configuration_digest==b.configuration_digest &&
      a.first_sequence==b.first_sequence &&
      a.last_sequence==b.last_sequence && a.every_nth==b.every_nth;
}
}

bool valid_plugin_rollout_next_v1(
    const PluginRolloutManifestV1& candidate,
    const std::optional<PluginRolloutManifestV1>& previous) noexcept {
  if (!candidate.generation || !candidate.effective_sequence ||
      (!candidate.capability.high && !candidate.capability.low) ||
      candidate.abi_version!=GTRADER_PLUGIN_ABI_V1 ||
      !candidate.input_schema_version || !candidate.output_schema_version ||
      !candidate.input_bytes || !candidate.output_bytes ||
      candidate.input_bytes>4096 || candidate.output_bytes>4096 ||
      !nonzero(candidate.scope_digest) ||
      !nonzero(candidate.module_digest) ||
      !nonzero(candidate.helper_digest) ||
      !nonzero(candidate.configuration_digest) ||
      !candidate.first_sequence ||
      candidate.last_sequence<candidate.first_sequence ||
      !candidate.every_nth ||
      candidate.stage<PluginRolloutStageV1::Shadow ||
      candidate.stage>PluginRolloutStageV1::Rollback) return false;
  if (!previous)
    return candidate.generation==1 &&
        candidate.stage==PluginRolloutStageV1::Shadow &&
        candidate.effective_sequence<=candidate.last_sequence;
  if (previous->generation==std::numeric_limits<std::uint64_t>::max() ||
      candidate.generation!=previous->generation+1 ||
      candidate.effective_sequence<=previous->effective_sequence ||
      candidate.scope_digest!=previous->scope_digest ||
      candidate.capability.high!=previous->capability.high ||
      candidate.capability.low!=previous->capability.low) return false;
  if (previous->stage==PluginRolloutStageV1::Rollback)
    return candidate.stage==PluginRolloutStageV1::Shadow &&
        candidate.effective_sequence<=candidate.last_sequence;
  if (!same_cycle(candidate,*previous)) return false;
  switch (previous->stage) {
    case PluginRolloutStageV1::Shadow:
      return candidate.stage==PluginRolloutStageV1::CanaryVetoOnly &&
          candidate.effective_sequence<=candidate.last_sequence;
    case PluginRolloutStageV1::CanaryVetoOnly:
      return (candidate.stage==PluginRolloutStageV1::PromotionCandidate &&
              candidate.effective_sequence<=candidate.last_sequence) ||
          candidate.stage==PluginRolloutStageV1::Rollback;
    case PluginRolloutStageV1::PromotionCandidate:
      return candidate.stage==PluginRolloutStageV1::Rollback;
    case PluginRolloutStageV1::Rollback:
      return false;
  }
  return false;
}

bool plugin_rollout_selects_v1(const PluginRolloutManifestV1& manifest,
    std::uint64_t source_sequence) noexcept {
  if ((manifest.stage!=PluginRolloutStageV1::Shadow &&
       manifest.stage!=PluginRolloutStageV1::CanaryVetoOnly &&
       manifest.stage!=PluginRolloutStageV1::PromotionCandidate) ||
      !manifest.first_sequence || !manifest.every_nth ||
      source_sequence<manifest.effective_sequence ||
      source_sequence<manifest.first_sequence ||
      source_sequence>manifest.last_sequence) return false;
  return (source_sequence-manifest.first_sequence)%manifest.every_nth==0;
}

} // namespace gtrader::runtime
