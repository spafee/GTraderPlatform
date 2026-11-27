#include <gtrader/crossing/crossing.hpp>

#include <algorithm>
#include <utility>

namespace gtrader::crossing {
namespace {

bool valid_intent(const contracts::ExecutionIntentV1& intent) {
  return intent.intent_id && intent.tenant_id && intent.account_id &&
         intent.book_id && intent.venue_id && intent.instrument_id &&
         intent.limit_price_ticks > 0 && intent.open_quantity_lots > 0 &&
         (intent.side == contracts::Side::Buy || intent.side == contracts::Side::Sell);
}

bool permitted(const PolicySnapshotV1& policy,
               const contracts::ExecutionIntentV1& a,
               const contracts::ExecutionIntentV1& b) {
  return std::any_of(policy.permitted_pairs.begin(), policy.permitted_pairs.end(),
    [&](const AuthorizedPairV1& pair) {
      return pair.tenant_id == a.tenant_id && pair.venue_id == a.venue_id &&
             pair.instrument_id == a.instrument_id &&
             ((pair.account_a == a.account_id && pair.account_b == b.account_id) ||
              (pair.account_b == a.account_id && pair.account_a == b.account_id));
    });
}

} // namespace

Result propose(const contracts::ExecutionIntentV1& first,
               const contracts::ExecutionIntentV1& second,
               const PolicySnapshotV1& policy,
               const ReferencePriceV1& reference,
               const runtime::EventEnvelopeV1& envelope) {
  if (!valid_intent(first) || !valid_intent(second) ||
      first.intent_id == second.intent_id || !envelope.valid() ||
      envelope.tenant_id != first.tenant_id ||
      envelope.partition_key != first.instrument_id) {
    return {Decision::InvalidInput, std::nullopt};
  }
  if (first.tenant_id != second.tenant_id) {
    return {Decision::ScopeMismatch, std::nullopt};
  }
  if (first.account_id == second.account_id) {
    return {Decision::SameAccount, std::nullopt};
  }
  if (first.venue_id != second.venue_id ||
      first.instrument_id != second.instrument_id) {
    return {Decision::InstrumentMismatch, std::nullopt};
  }
  if (first.side == second.side) {
    return {Decision::SameSide, std::nullopt};
  }
  if (first.risk_admission_token == 0 || second.risk_admission_token == 0) {
    return {Decision::RiskNotAdmitted, std::nullopt};
  }
  if (policy.version == 0 || !permitted(policy, first, second)) {
    return {Decision::UnauthorizedPair, std::nullopt};
  }
  if (reference.price_ticks <= 0 || reference.snapshot_id == 0 ||
      reference.venue_id != first.venue_id ||
      reference.instrument_id != first.instrument_id ||
      reference.approved_policy_version != policy.version) {
    return {Decision::InvalidReferencePrice, std::nullopt};
  }
  const auto& buy = first.side == contracts::Side::Buy ? first : second;
  const auto& sell = first.side == contracts::Side::Sell ? first : second;
  if (buy.limit_price_ticks < reference.price_ticks ||
      sell.limit_price_ticks > reference.price_ticks) {
    return {Decision::NotMarketable, std::nullopt};
  }
  return {Decision::Candidate,
          ProposalV1{envelope, buy.tenant_id, buy.account_id, sell.account_id,
                     buy.venue_id, buy.instrument_id, buy.intent_id, sell.intent_id,
                     std::min(buy.open_quantity_lots, sell.open_quantity_lots),
                     reference.price_ticks, reference.snapshot_id, policy.version}};
}

} // namespace gtrader::crossing
