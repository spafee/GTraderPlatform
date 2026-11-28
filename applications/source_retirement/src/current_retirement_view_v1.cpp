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

std::optional<CurrentRetirementReadV1>
CurrentRetirementViewV1::read_combined(
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const oms::DurableReservationLedger& oms,
    const risk::DurableQuantityRiskLedgerV1& risk,
    const risk::DurableRiskConsumerCheckpointV1& risk_checkpoint,
    const positions::DurablePositionCheckpointV2& position_checkpoint,
    const execution_flow::HistoricalFactArchiveV1& archive,
    const execution_flow::HistoricalBaselineReferenceV1& reference,
    const execution_flow::RetiredLineageProofV1& proof,
    const std::vector<const execution::ExecutionIngressJournal*>& active,
    const risk::RiskCorrectionCheckpointInputsV1& risk_corrections,
    risk::QuantityRiskScopeV1 scope) {
  runtime::RetirementPublicationFenceV1 publication_guard;
  if (!scope.tenant_id || !scope.account_id || !scope.instrument_id ||
      !manifest.matches(registry) || !oms.healthy() ||
      !registry.path_identity_matches()) return std::nullopt;
  const auto registry_cut=registry.capture_cut();
  const auto oms_cut=oms.journal_position();
  const auto risk_cut=risk.journal_position();
  const auto grcp_cut=risk_checkpoint.validated_checkpoint_file_cut();
  const auto gpc_cut=position_checkpoint.validated_checkpoint_file_cut();
  std::vector<std::pair<std::uint64_t,std::uint32_t>> active_cuts;
  for (const auto* source:active) {
    if (!source) return std::nullopt;
    const auto cut=source->validated_wal_cut();
    if (!cut) return std::nullopt;
    active_cuts.push_back(*cut);
  }
  if (!registry_cut || !oms_cut || !risk_cut || !grcp_cut || !gpc_cut ||
      !registry.verify_cut(*registry_cut,
          execution_flow::SourceCutMatchMode::Exact)) return std::nullopt;
  const auto live=execution_flow::RetiredLineageProofV1::recover(
      proof.transition_path(),proof.history_path(),proof.current_path(),
      archive,registry,manifest,proof.current_cut(),{},
      execution_flow::RetiredWalAccessV1::MetadataOnly);
  if (!live || live->history_cut()!=proof.history_cut() ||
      live->transition_cut()!=proof.transition_cut() ||
      live->archive_source_index()!=proof.archive_source_index() ||
      reference.archive_path!=archive.path() ||
      reference.archive_cut!=archive.bound_cut() ||
      !risk_checkpoint.verify_baseline(manifest,registry,risk,oms,reference,
                                        active,risk_corrections) ||
      !position_checkpoint.verify_baseline(manifest,registry,oms,archive,
                                            reference,*live,active))
    return std::nullopt;
  auto position=positions::PositionDeltaProjectionV2::rebuild_from_baseline(
      manifest,registry,oms,archive,reference,*live,active);
  const auto reserved=risk.reserved_lots(scope);
  if (!position || !position->snapshot_token() || !reserved)
    return std::nullopt;
  std::vector<RetirementSourceObservationV1> states;
  states.reserve(manifest.required().size());
  for (const auto& source:manifest.required())
    states.push_back({key(source)==key(live->retired_stream())
                          ? RetirementSourceStateV1::RetiredHistory
                          : RetirementSourceStateV1::Active,
                      source,RetirementSourceReasonV1::None,{}});
  std::vector<std::uint8_t> evidence{'G','C','R','B',1};
  const auto append_u64=[&](std::uint64_t value) {
    for (int shift=56;shift>=0;shift-=8)
      evidence.push_back(static_cast<std::uint8_t>(value>>shift));
  };
  const auto append_cut=[&](const auto& cut) {
    for (const auto value:cut) append_u64(value);
  };
  append_u64(manifest.generation());
  const auto [manifest_device,manifest_inode]=manifest.file_identity();
  append_u64(manifest_device);append_u64(manifest_inode);
  append_u64(registry_cut->device);append_u64(registry_cut->inode);
  append_u64(registry_cut->byte_size);
  append_u64(registry_cut->prefix_crc32);
  append_cut(live->transition_cut());
  append_cut(live->history_cut());
  append_cut(live->current_cut());
  append_cut(reference.archive_cut);
  append_cut(reference.baseline_cut);
  append_cut(*oms_cut);append_cut(*risk_cut);
  append_cut(*grcp_cut);
  append_cut(*gpc_cut);
  append_u64(active_cuts.size());
  for (const auto& cut:active_cuts) {
    append_u64(cut.first);append_u64(cut.second);
  }
  if (!manifest.matches(registry) ||
      !registry.verify_cut(*registry_cut,
          execution_flow::SourceCutMatchMode::Exact) ||
      oms.journal_position()!=oms_cut || risk.journal_position()!=risk_cut ||
      risk_checkpoint.validated_checkpoint_file_cut()!=grcp_cut ||
      position_checkpoint.validated_checkpoint_file_cut()!=gpc_cut ||
      !risk_checkpoint.verify_baseline(manifest,registry,risk,oms,reference,
                                        active,risk_corrections) ||
      !position_checkpoint.verify_baseline(manifest,registry,oms,archive,
                                            reference,*live,active) ||
      !position->snapshot_token() || risk.reserved_lots(scope)!=reserved)
    return std::nullopt;
  for (std::size_t i=0;i<active.size();++i)
    if (active[i]->validated_wal_cut()!=active_cuts[i])
      return std::nullopt;
  return CurrentRetirementReadV1{
      {std::move(*position),scope,*reserved,live->history_cut(),*risk_cut,
       *grcp_cut,*gpc_cut},std::move(evidence),std::move(states),
      CurrentRetirementEvidenceKindV1::MaterializedBaseline};
}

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
