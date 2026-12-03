#include <gtrader/strategy_sim/promoted_route_evidence_v1.hpp>

namespace gtrader::strategy_sim {
namespace {
bool same_intent(const contracts::ExecutionIntentV1& a,
                 const contracts::ExecutionIntentV1& b) noexcept {
  return a.intent_id==b.intent_id && a.tenant_id==b.tenant_id &&
      a.account_id==b.account_id && a.book_id==b.book_id &&
      a.venue_id==b.venue_id && a.instrument_id==b.instrument_id &&
      a.side==b.side && a.limit_price_ticks==b.limit_price_ticks &&
      a.open_quantity_lots==b.open_quantity_lots &&
      a.risk_admission_token==b.risk_admission_token;
}
bool same_outcome(const PluginDecisionOutcomeV1& a,
                  const PluginDecisionOutcomeV1& b) noexcept {
  return a.qd_index==b.qd_index && a.qd_frame_crc==b.qd_frame_crc &&
      a.quote_sequence==b.quote_sequence &&
      a.evaluation_time_ns==b.evaluation_time_ns &&
      a.rollout_generation==b.rollout_generation && a.signal==b.signal &&
      a.intent && b.intent && same_intent(*a.intent,*b.intent);
}
}

std::optional<PluginDecisionOutcomeV1> read_promoted_candidate_pair_v1(
    const std::filesystem::path& promotion_path,
    const PluginDecisionBindingV1& binding,
    const StrategyIntentConfigV1& config,
    const std::filesystem::path& reference_path,
    const TrustedPromotedDecisionReceiptV1& promoted,
    const TrustedDurableQuoteRecordReceiptV1& raw) {
  if (!promoted.fingerprint() || binding.qd_path.empty()) return {};
  const auto original=DurableQuoteDecisionV1::read_quote_record_prefix(
      binding.qd_path,config,reference_path,raw);
  const auto outcome=DurablePluginDecisionV1::read_candidate_prefix(
      promotion_path,binding,promoted);
  const auto policy=outcome ? DurableRolloutPolicyV1::approved_policy_for(
      binding.scope,binding.approval,outcome->quote_sequence) :
      std::optional<RolloutPolicyV1>{};
  if (!original || !outcome ||
      !policy || policy->stage!=RolloutStageV1::OfflinePromoted ||
      policy->generation!=outcome->rollout_generation ||
      policy->expected_artifact_sha256!=binding.artifact ||
      !cohort_selects(*policy,outcome->quote_sequence) ||
      original->device!=binding.qd_device ||
      original->inode!=binding.qd_inode ||
      original->record_index!=outcome->qd_index ||
      original->frame_crc!=outcome->qd_frame_crc ||
      original->record.quote.sequence!=outcome->quote_sequence ||
      original->record.evaluation_time_ns!=outcome->evaluation_time_ns)
    return {};
  const auto derived=derive_promoted_quote_decision_v1(
      config,original->record.quote,original->record.decision,outcome->signal);
  const auto second=DurablePluginDecisionV1::read_candidate_prefix(
      promotion_path,binding,promoted);
  if (derived.status!=QuoteDecisionStatusV1::Candidate ||
      !derived.intent || !outcome->intent ||
      !same_intent(*derived.intent,*outcome->intent) ||
      !promoted.matches_candidate(outcome->qd_index,*derived.intent) ||
      !DurableQuoteDecisionV1::read_quote_record_prefix(
          binding.qd_path,config,reference_path,raw) ||
      !second || !same_outcome(*second,*outcome))
    return {};
  return outcome;
}

std::optional<PluginDecisionOutcomeV1> read_recovered_promoted_pair_v1(
    const RecoveredQuoteHistoryViewV1& raw,
    const RecoveredPluginDecisionHistoryViewV1& promoted,
    const StrategyIntentConfigV1& config,std::uint64_t qd_index) {
  if (!qd_index || qd_index>raw.record_count()) return {};
  const auto& binding=promoted.binding();
  const auto& source=raw.source();
  if (binding.qd_path!=source.path || binding.qd_device!=source.device ||
      binding.qd_inode!=source.inode ||
      binding.scope.tenant!=config.source.tenant ||
      binding.scope.feed!=config.source.feed ||
      binding.scope.partition!=config.source.partition ||
      binding.scope.epoch!=config.source.epoch ||
      binding.scope.venue!=config.venue ||
      binding.scope.instrument!=config.instrument)
    return {};
  const auto decision=raw.decision(static_cast<std::size_t>(qd_index-1));
  const auto outcome=promoted.outcome(qd_index);
  if (!decision || !outcome ||
      decision->record_index!=outcome->qd_index ||
      decision->frame_crc!=outcome->qd_frame_crc ||
      decision->record.quote.sequence!=outcome->quote_sequence ||
      decision->record.evaluation_time_ns!=outcome->evaluation_time_ns)
    return {};
  const auto derived=derive_promoted_quote_decision_v1(config,
      decision->record.quote,decision->record.decision,outcome->signal);
  if (derived.status!=QuoteDecisionStatusV1::Candidate ||
      !derived.intent || !outcome->intent ||
      !same_intent(*derived.intent,*outcome->intent)) return {};
  return outcome;
}

std::optional<PromotedRouteEvidenceV1> read_promoted_route_evidence_v1(
    const std::filesystem::path& promotion_path,
    const PluginDecisionBindingV1& binding,
    const StrategyIntentConfigV1& config,
    const std::filesystem::path& reference_path,
    const TrustedPromotedDecisionReceiptV1& promoted,
    const TrustedDurableQuoteRecordReceiptV1& raw) {
  const auto outcome=read_promoted_candidate_pair_v1(promotion_path,binding,
      config,reference_path,promoted,raw);
  const auto original=DurableQuoteDecisionV1::read_quote_record_prefix(
      binding.qd_path,config,reference_path,raw);
  if (!outcome || !outcome->intent || !original ||
      original->record_index!=outcome->qd_index ||
      original->frame_crc!=outcome->qd_frame_crc ||
      !promoted.fingerprint()) return {};
  return PromotedRouteEvidenceV1{
      {binding.qd_path,original->device,original->inode,
       original->record_index,original->frame_crc,
       original->reference_cut,*outcome->intent},
      promoted.fingerprint()};
}

std::optional<PromotedRouteEvidenceV1> read_recovered_route_evidence_v1(
    const RecoveredQuoteHistoryViewV1& raw,
    const RecoveredPluginDecisionHistoryViewV1& promoted,
    const StrategyIntentConfigV1& config,std::uint64_t qd_index) {
  const auto outcome=read_recovered_promoted_pair_v1(raw,promoted,config,qd_index);
  const auto original=qd_index ? raw.decision(static_cast<std::size_t>(qd_index-1)) :
      std::optional<RecoveredQuoteDecisionV1>{};
  const auto fingerprint=promoted.fingerprint(qd_index);
  if (!outcome || !outcome->intent || !original || !fingerprint ||
      !*fingerprint || original->record_index!=outcome->qd_index ||
      original->frame_crc!=outcome->qd_frame_crc) return {};
  const auto& source=raw.source();
  return PromotedRouteEvidenceV1{
      {source.path,source.device,source.inode,original->record_index,
       original->frame_crc,source.reference_cut,*outcome->intent},
      *fingerprint};
}
} // namespace gtrader::strategy_sim
