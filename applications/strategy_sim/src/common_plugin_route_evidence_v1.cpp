#include <gtrader/strategy_sim/common_plugin_route_evidence_v1.hpp>

namespace gtrader::strategy_sim {

std::optional<CommonPluginRouteEvidenceV1>
read_common_plugin_route_evidence_v1(
    const std::filesystem::path& common_path,
    const CommonPluginDecisionHeaderV1& header,
    const StrategyIntentConfigV1& config,
    const std::filesystem::path& reference_path,
    std::span<const std::filesystem::path> approval_paths,
    const std::filesystem::path& module_path,
    const std::filesystem::path& helper_path,
    const TrustedCommonPluginDecisionReceiptV1& common,
    const TrustedDurableQuoteRecordReceiptV1& raw) {
  std::array<std::uint8_t,32> scope{},configuration{};
  if (!common_quote_plugin_digests_v1(config,scope,configuration) ||
      scope!=header.scope_digest ||
      configuration!=header.configuration_digest ||
      header.selected.manifest.stage!=
          runtime::PluginRolloutStageV1::PromotionCandidate)
    return {};
  const runtime::PluginApprovalExpectationV1 expected{
      scope,configuration,header.selected.manifest.capability,
      header.selected.manifest.input_schema_version,
      header.selected.manifest.output_schema_version,
      header.selected.manifest.input_bytes,
      header.selected.manifest.output_bytes};
  const auto deployment=runtime::ApprovedPluginSessionV1::load(
      module_path,helper_path,approval_paths,expected);
  if (!deployment || deployment->manifest()!=header.selected.manifest)
    return {};
  const auto outcome=DurableCommonPluginDecisionV1::read_candidate_prefix(
      common_path,header,config,reference_path,approval_paths,common,raw);
  const auto original=DurableQuoteDecisionV1::read_quote_record_prefix(
      header.qd_path,config,reference_path,raw);
  if (!outcome || !outcome->intent || !original ||
      !common.fingerprint() ||
      original->record_index!=outcome->qd_index ||
      original->frame_crc!=outcome->qd_frame_crc ||
      original->record.quote.sequence!=outcome->quote_sequence ||
      original->record.evaluation_time_ns!=outcome->evaluation_time_ns)
    return {};
  if (runtime::DurablePluginApprovalV1::recover(
          approval_paths,scope,expected.capability)!=header.selected)
    return {};
  return CommonPluginRouteEvidenceV1{
      {header.qd_path,original->device,original->inode,
       original->record_index,original->frame_crc,
       original->reference_cut,*outcome->intent},
      common.fingerprint()};
}

} // namespace gtrader::strategy_sim
