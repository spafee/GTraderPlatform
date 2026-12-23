#include <gtrader/source_retirement/cumulative_materialized_baseline_v2.hpp>
#include <gtrader/runtime/retirement_publication_fence.hpp>

#include <algorithm>
#include <tuple>
#include <type_traits>

namespace gtrader::source_retirement {
namespace {
auto stream_key(const execution::IngressStreamV1& source) {
  return std::tuple{source.tenant_id,source.producer_id,
                    source.partition_key,source.epoch};
}
bool valid_path(const std::filesystem::path& path) {
  return !path.empty() && path.is_absolute() &&
      path.lexically_normal()==path && path.native().size()<=4096;
}
std::optional<std::vector<execution_flow::HistoricalArchiveSourceInputV1>>
archive_inputs(const RetirementReadinessInputsV1& current) {
  if (current.sources.size()!=current.registry.sources().size() ||
      current.risk_corrections.size()!=
          current.position_corrections.size()) return std::nullopt;
  std::vector<execution_flow::HistoricalArchiveSourceInputV1> result;
  for (const auto* source:current.sources) {
    if (!source) return std::nullopt;
    result.push_back({source,nullptr});
  }
  for (const auto& location:current.position_corrections) {
    const auto source=std::find_if(result.begin(),result.end(),
        [&](const auto& input) {
          return stream_key(input.ingress->stream())==
                 stream_key(location.stream);
        });
    const auto correction=std::find_if(current.risk_corrections.begin(),
        current.risk_corrections.end(),[&](const auto& evidence) {
          return evidence.first && evidence.second &&
              evidence.first->path()==location.correction_path &&
              evidence.second->path()==location.checkpoint_path;
        });
    if (source==result.end() || source->corrections ||
        correction==current.risk_corrections.end()) return std::nullopt;
    source->corrections=correction->first;
  }
  return result;
}
using Published=std::pair<execution_flow::CumulativeBaselineFormatV2,
                          execution_flow::HistoricalBaselineReferenceV1>;
template<class Predecessor>
std::optional<Published> publish_origin(
    const CumulativePublicationPathsV2& paths,
    const Predecessor& predecessor,
    bool refresh,
    const DurableSuccessorManifestV1& retired,
    const DurableCurrentLineageAnchorV1& anchor,
    const DurableRetirementTransitionV1& transition,
    const RetirementHistoryInputsV1& history,
    const RetirementReadinessInputsV1& current,
    CumulativePublicationHooksV2 hooks) {
  runtime::RetirementPublicationFenceV1 publication_guard;
  if (!valid_path(paths.archive) || !valid_path(paths.baseline) ||
      !valid_path(paths.cumulative) ||
      paths.archive==paths.baseline ||
      paths.archive==paths.cumulative ||
      paths.baseline==paths.cumulative) return std::nullopt;
  const auto readiness=RetirementReadinessV1::capture(current);
  const auto inputs=archive_inputs(current);
  if (!readiness || !inputs) return std::nullopt;
  const auto archive=execution_flow::HistoricalFactArchiveV1::publish(
      paths.archive,current.registry,current.manifest,*inputs,
      std::move(hooks.archive_before_sync));
  if (!archive) return std::nullopt;
  const auto baseline=MaterializedBaselineV1::publish(
      paths.baseline,retired,anchor,transition,history,current,*archive,
      std::move(hooks.baseline_before_sync));
  if (!baseline || !readiness->matches_exact(current)) return std::nullopt;
  const auto post_seal_check=[&]() {
    const auto proof=execution_flow::RetiredLineageProofV1::recover(
        transition.path(),retired.path(),anchor.path(),*archive,
        current.registry,current.manifest,anchor.bound_cut());
    return proof && MaterializedBaselineV1::recover(
        paths.baseline,baseline->reference().baseline_cut,*proof,*archive,
        current) && readiness->matches_exact(current);
  };
  std::optional<execution_flow::CumulativeBaselineFormatV2> cumulative;
  if constexpr (std::is_same_v<Predecessor,
                 execution_flow::HistoricalBaselineReferenceV1>) {
    if (refresh) return std::nullopt;
    cumulative=execution_flow::CumulativeBaselineFormatV2::publish_extend(
        paths.cumulative,predecessor,baseline->reference(),
        current.registry,current.manifest,current.sources,
        std::move(hooks.cumulative_before_sync),post_seal_check);
  } else {
    if (refresh) {
      cumulative=execution_flow::CumulativeBaselineFormatV2::publish_refresh(
          paths.cumulative,predecessor,baseline->reference(),
          current.registry,current.manifest,current.sources,
          std::move(hooks.cumulative_before_sync),post_seal_check);
    } else {
      cumulative=execution_flow::CumulativeBaselineFormatV2::publish_extend(
          paths.cumulative,predecessor,baseline->reference(),
          current.registry,current.manifest,current.sources,
          std::move(hooks.cumulative_before_sync),post_seal_check);
    }
  }
  if (!cumulative) return std::nullopt;
  return Published{*cumulative,baseline->reference()};
}
} // namespace

std::optional<CumulativeMaterializedBaselineV2>
CumulativeMaterializedBaselineV2::publish_extend(
    const CumulativePublicationPathsV2& paths,
    const execution_flow::HistoricalBaselineReferenceV1& predecessor,
    const DurableSuccessorManifestV1& retired,
    const DurableCurrentLineageAnchorV1& anchor,
    const DurableRetirementTransitionV1& transition,
    const RetirementHistoryInputsV1& history,
    const RetirementReadinessInputsV1& current,
    CumulativePublicationHooksV2 hooks) {
  auto published=publish_origin(paths,predecessor,false,retired,anchor,
                                transition,history,current,std::move(hooks));
  if (!published) return std::nullopt;
  CumulativeMaterializedBaselineV2 result;
  result.cumulative_=std::move(published->first);
  result.latest_=std::move(published->second);
  return result;
}

std::optional<CumulativeMaterializedBaselineV2>
CumulativeMaterializedBaselineV2::publish_extend(
    const CumulativePublicationPathsV2& paths,
    const execution_flow::HistoricalBaselineReferenceV2& predecessor,
    const DurableSuccessorManifestV1& retired,
    const DurableCurrentLineageAnchorV1& anchor,
    const DurableRetirementTransitionV1& transition,
    const RetirementHistoryInputsV1& history,
    const RetirementReadinessInputsV1& current,
    CumulativePublicationHooksV2 hooks) {
  auto published=publish_origin(paths,predecessor,false,retired,anchor,
                                transition,history,current,std::move(hooks));
  if (!published) return std::nullopt;
  CumulativeMaterializedBaselineV2 result;
  result.cumulative_=std::move(published->first);
  result.latest_=std::move(published->second);
  return result;
}

std::optional<CumulativeMaterializedBaselineV2>
CumulativeMaterializedBaselineV2::publish_refresh(
    const CumulativePublicationPathsV2& paths,
    const execution_flow::HistoricalBaselineReferenceV2& predecessor,
    const DurableSuccessorManifestV1& retired,
    const DurableCurrentLineageAnchorV1& anchor,
    const DurableRetirementTransitionV1& transition,
    const RetirementHistoryInputsV1& history,
    const RetirementReadinessInputsV1& current,
    CumulativePublicationHooksV2 hooks) {
  if (hooks.refresh_admission)
    *hooks.refresh_admission=BaselineRefreshAdmissionV2::Unavailable;
  // Serialize refresh callers as before. Never wait for trading while
  // holding the publication fence. Defer before creating even the anchor.
  runtime::RetirementPublicationFenceV1 publication_guard;
  using Window=runtime::BaselineRefreshWindowV1;
  const Window window(Window::Use::Refresh);
  if (!window.acquired()) {
    if (hooks.refresh_admission)
      *hooks.refresh_admission=BaselineRefreshAdmissionV2::TradingActive;
    return std::nullopt;
  }
  if (hooks.refresh_admission)
    *hooks.refresh_admission=BaselineRefreshAdmissionV2::Admitted;
  std::optional<DurableCurrentLineageAnchorV1> fresh_anchor;
  if (anchor.manifest_path()!=current.manifest.path()) {
    if (!valid_path(paths.anchor) || paths.anchor==anchor.path() ||
        paths.anchor==paths.archive || paths.anchor==paths.baseline ||
        paths.anchor==paths.cumulative) return std::nullopt;
    fresh_anchor=DurableCurrentLineageAnchorV1::publish(
        paths.anchor,retired,transition,history,current);
    if (!fresh_anchor) return std::nullopt;
  }
  const auto& current_anchor=fresh_anchor ? *fresh_anchor : anchor;
  auto published=publish_origin(paths,predecessor,true,retired,current_anchor,
                                transition,history,current,std::move(hooks));
  if (!published) return std::nullopt;
  CumulativeMaterializedBaselineV2 result;
  result.cumulative_=std::move(published->first);
  result.latest_=std::move(published->second);
  return result;
}

} // namespace gtrader::source_retirement
