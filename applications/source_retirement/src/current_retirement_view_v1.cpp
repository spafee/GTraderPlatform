#include <gtrader/source_retirement/current_retirement_view_v1.hpp>
#include <gtrader/runtime/retirement_publication_fence.hpp>

#include <algorithm>
#include <tuple>
#include <utility>

namespace gtrader::source_retirement {
namespace {
auto key(const execution::IngressStreamV1& source) {
  return std::tuple{source.tenant_id,source.producer_id,
                    source.partition_key,source.epoch};
}
bool same_inputs(const RetirementHistoryInputsV1& history,
                 const RetirementReadinessInputsV1& current) {
  return &history.registry==&current.registry &&
      &history.retiring_source==&current.retiring_source &&
      &history.terminal==&current.terminal &&
      &history.producer==&current.producer &&
      history.current_sources==current.sources;
}
std::optional<RetirementReadinessV1> current_cut(
    const DurableSuccessorManifestV1& retired,
    const DurableRetirementTransitionV1& transition,
    const RetirementHistoryInputsV1& history,
    const RetirementReadinessInputsV1& current) {
  if (!same_inputs(history,current) ||
      !retired.validates_historical_prefix(transition,history) ||
      !history.predecessor.validates_registered_prefix(current.registry) ||
      !current.manifest.contains_ancestor(history.predecessor) ||
      !current.manifest.matches(current.registry)) return std::nullopt;
  const auto old=std::find_if(current.manifest.required().begin(),
      current.manifest.required().end(),[&](const auto& source) {
        return key(source)==key(history.retiring_source.stream());
      });
  if (old==current.manifest.required().end()) return std::nullopt;
  return RetirementReadinessV1::capture(current);
}
} // namespace

RetirementSourceObservationV1 CurrentRetirementViewV1::inspect(
    const DurableSuccessorManifestV1& retired,
    const DurableRetirementTransitionV1& transition,
    const RetirementHistoryInputsV1& history,
    const RetirementReadinessInputsV1& current,
    const execution::IngressStreamV1& source) {
  runtime::RetirementPublicationFenceV1 publication_guard;
  if (!retired.validates_historical_prefix(transition,history))
    return {RetirementSourceStateV1::Unavailable,source,
        RetirementSourceReasonV1::HistoricalEvidenceInvalid,
        transition.path()};
  const auto cut=current_cut(retired,transition,history,current);
  if (!cut) return {RetirementSourceStateV1::Unavailable,source,
      RetirementSourceReasonV1::CurrentInputsInvalid,current.manifest.path()};
  const auto found=std::find_if(current.manifest.required().begin(),
      current.manifest.required().end(),[&](const auto& item) {
        return key(item)==key(source);
      });
  if (found==current.manifest.required().end())
    return {RetirementSourceStateV1::Unavailable,source,
        RetirementSourceReasonV1::SourceNotRegistered,
        current.manifest.path()};
  if (!cut->matches_exact(current) ||
      !retired.validates_historical_prefix(transition,history))
    return {RetirementSourceStateV1::Unavailable,source,
        RetirementSourceReasonV1::CurrentInputsInvalid,
        current.manifest.path()};
  return {key(source)==key(history.retiring_source.stream())
              ? RetirementSourceStateV1::RetiredHistory
              : RetirementSourceStateV1::Active,
          source,RetirementSourceReasonV1::None,{}};
}

std::optional<CurrentRetirementReadV1> CurrentRetirementViewV1::read_combined(
    const DurableSuccessorManifestV1& retired,
    const DurableRetirementTransitionV1& transition,
    const RetirementHistoryInputsV1& history,
    const RetirementReadinessInputsV1& current,
    risk::QuantityRiskScopeV1 scope,
    const std::vector<positions::OpenedCorrectionSourceV2>&
        opened_corrections) {
  runtime::RetirementPublicationFenceV1 publication_guard;
  if (!scope.tenant_id || !scope.account_id || !scope.instrument_id)
    return std::nullopt;
  const auto cut=current_cut(retired,transition,history,current);
  if (!cut) return std::nullopt;
  auto position=positions::PositionDeltaProjectionV2::rebuild_opened(
      current.manifest,current.registry,current.oms,
      current.position_corrections,current.sources,opened_corrections);
  const auto reserved=current.risk.reserved_lots(scope);
  const auto risk_position=current.risk.journal_position();
  const auto risk_checkpoint=
      current.risk_checkpoint.validated_checkpoint_file_cut();
  const auto position_checkpoint=
      current.position_checkpoint.validated_checkpoint_file_cut();
  if (!position || !position->snapshot_token() || !reserved ||
      !risk_position || !risk_checkpoint || !position_checkpoint ||
      !cut->matches_exact(current) ||
      !retired.validates_historical_prefix(transition,history) ||
      !current.manifest.matches(current.registry)) return std::nullopt;
  std::vector<RetirementSourceObservationV1> states;
  states.reserve(current.manifest.required().size());
  for (const auto& source:current.manifest.required())
    states.push_back({key(source)==key(history.retiring_source.stream())
                          ? RetirementSourceStateV1::RetiredHistory
                          : RetirementSourceStateV1::Active,
                      source,RetirementSourceReasonV1::None,{}});
  if (!cut->matches_exact(current) ||
      !retired.validates_historical_prefix(transition,history))
    return std::nullopt;
  return CurrentRetirementReadV1{
      {std::move(*position),scope,*reserved,retired.bound_cut(),
       *risk_position,*risk_checkpoint,*position_checkpoint},
      cut->evidence(),std::move(states)};
}

} // namespace gtrader::source_retirement
