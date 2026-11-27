#include <gtrader/risk/quantity_risk_ledger_v1.hpp>

#include <limits>

namespace gtrader::risk {
namespace {
bool equal(const contracts::ExecutionIntentV1& a,
           const contracts::ExecutionIntentV1& b) {
  return std::tie(a.intent_id,a.tenant_id,a.account_id,a.book_id,
                  a.venue_id,a.instrument_id,a.side,a.limit_price_ticks,
                  a.open_quantity_lots,a.risk_admission_token)==
         std::tie(b.intent_id,b.tenant_id,b.account_id,b.book_id,
                  b.venue_id,b.instrument_id,b.side,b.limit_price_ticks,
                  b.open_quantity_lots,b.risk_admission_token);
}
QuantityRiskScopeV1 scope_of(const contracts::ExecutionIntentV1& intent) {
  return {intent.tenant_id,intent.account_id,intent.instrument_id};
}
bool valid(const contracts::ExecutionIntentV1& intent) {
  return intent.intent_id && intent.tenant_id && intent.account_id &&
         intent.book_id && intent.venue_id && intent.instrument_id &&
         intent.limit_price_ticks>0 && intent.open_quantity_lots &&
         !intent.risk_admission_token &&
         (intent.side==contracts::Side::Buy ||
          intent.side==contracts::Side::Sell);
}
} // namespace

bool QuantityRiskLedgerV1::set_limit(QuantityRiskScopeV1 scope,
                                    std::uint64_t maximum) {
  if (!scope.tenant_id || !scope.account_id || !scope.instrument_id ||
      !maximum) return false;
  return limits_.emplace(scope,Limit{maximum,0}).second;
}

AdmissionResultV1 QuantityRiskLedgerV1::admit(
    std::uint64_t command_id,const contracts::ExecutionIntentV1& intent) {
  if (!command_id || !valid(intent)) return {AdmissionStatusV1::Invalid,{}};
  const auto key=std::pair{intent.tenant_id,command_id};
  if (const auto old=attempts_.find(key);old!=attempts_.end()) {
    if (!equal(old->second.intent,intent))
      return {AdmissionStatusV1::IdempotencyConflict,{}};
    auto result=old->second.result;
    if (result.status==AdmissionStatusV1::Accepted)
      result.status=AdmissionStatusV1::Replay;
    return result;
  }
  const auto intent_key=std::pair{intent.tenant_id,intent.intent_id};
  if (intent_commands_.contains(intent_key))
    return {AdmissionStatusV1::IdempotencyConflict,{}};
  AdmissionResultV1 result;
  auto limit=limits_.find(scope_of(intent));
  if (limit==limits_.end()) result.status=AdmissionStatusV1::MissingLimit;
  else if (intent.open_quantity_lots>
           limit->second.maximum-limit->second.reserved)
    result.status=AdmissionStatusV1::LimitExceeded;
  else if (next_token_==std::numeric_limits<std::uint64_t>::max())
    result.status=AdmissionStatusV1::Invalid;
  else {
    const AdmissionV1 admission{next_token_++,command_id,intent};
    limit->second.reserved+=intent.open_quantity_lots;
    active_.emplace(admission.token,
                    Active{admission,intent.open_quantity_lots,0,0,0});
    result={AdmissionStatusV1::Accepted,admission};
  }
  attempts_.emplace(key,Attempt{intent,result});
  intent_commands_.emplace(intent_key,command_id);
  return result;
}

bool QuantityRiskLedgerV1::verifies(
    const AdmissionV1& admission,
    const contracts::ExecutionIntentV1& intent) const {
  const auto found=active_.find(admission.token);
  if (found==active_.end() || !found->second.remaining ||
      admission.command_id!=found->second.admission.command_id ||
      !equal(admission.intent,found->second.admission.intent)) return false;
  auto expected=admission.intent;
  expected.risk_admission_token=admission.token;
  return equal(intent,expected) &&
         intent.open_quantity_lots==found->second.remaining;
}

bool QuantityRiskLedgerV1::bind_route(
    std::uint64_t token,std::uint64_t order_id,
    std::uint64_t order_revision,std::uint64_t reservation_id) {
  if (!token || !order_id || !order_revision || !reservation_id)
    return false;
  auto found=active_.find(token);
  if (found==active_.end() || !found->second.remaining) return false;
  auto& active=found->second;
  if (active.order_id)
    return active.order_id==order_id &&
           active.order_revision==order_revision &&
           active.reservation_id==reservation_id;
  active.order_id=order_id;
  active.order_revision=order_revision;
  active.reservation_id=reservation_id;
  return true;
}

ConsumeStatusV1 QuantityRiskLedgerV1::consume_fill(
    std::uint64_t token,std::uint64_t venue_id,
    std::uint64_t venue_session_id,std::uint64_t execution_id,
    std::uint64_t lots) {
  if (!token || !venue_id || !venue_session_id || !execution_id || !lots)
    return ConsumeStatusV1::Invalid;
  auto active=active_.find(token);
  if (active==active_.end()) return ConsumeStatusV1::MissingAdmission;
  if (active->second.admission.intent.venue_id!=venue_id)
    return ConsumeStatusV1::IdempotencyConflict;
  const auto key=std::tuple{active->second.admission.intent.tenant_id,
                            venue_id,venue_session_id,execution_id};
  if (const auto old=fills_.find(key);old!=fills_.end())
    return old->second==std::pair{token,lots} ? ConsumeStatusV1::Replay
                                              : ConsumeStatusV1::IdempotencyConflict;
  if (lots>active->second.remaining) return ConsumeStatusV1::Overfill;
  auto& limit=limits_.at(scope_of(active->second.admission.intent));
  active->second.remaining-=lots;
  limit.reserved-=lots;
  fills_.emplace(key,std::pair{token,lots});
  return ConsumeStatusV1::Applied;
}

std::uint64_t QuantityRiskLedgerV1::reserved_lots(
    QuantityRiskScopeV1 scope) const {
  const auto found=limits_.find(scope);
  return found==limits_.end() ? 0 : found->second.reserved;
}

} // namespace gtrader::risk
