#include <gtrader/risk/quantity_risk_ledger_v1.hpp>
#include <gtrader/execution/ingress_journal.hpp>
#include <gtrader/oms/durable_reservation_ledger.hpp>

#include <algorithm>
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
                    Active{admission,intent.open_quantity_lots,0,{},0,0,0});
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

bool QuantityRiskLedgerV1::route_matches(
    std::uint64_t token,std::uint64_t order_id,
    std::uint64_t order_revision,std::uint64_t reservation_id) const {
  const auto found=active_.find(token);
  return found!=active_.end() && order_id && order_revision &&
         reservation_id && found->second.order_id==order_id &&
         found->second.order_revision==order_revision &&
         found->second.reservation_id==reservation_id;
}

std::vector<BoundRiskAdmissionV1>
QuantityRiskLedgerV1::bound_admissions() const {
  std::vector<BoundRiskAdmissionV1> result;
  for (const auto& [token,active] : active_) {
    (void)token;
    if (active.order_id)
      result.push_back({active.admission,active.order_id,
                        active.order_revision,active.reservation_id});
  }
  return result;
}

std::optional<bool> QuantityRiskLedgerV1::fill_match(
    std::uint64_t token,std::uint64_t tenant,std::uint64_t venue,
    std::uint64_t session,std::uint64_t execution_id,
    std::uint64_t lots) const {
  const auto found=fills_.find({tenant,venue,session,execution_id});
  if (found==fills_.end()) return false;
  if (found->second!=std::pair{token,lots}) return std::nullopt;
  return true;
}

bool QuantityRiskLedgerV1::oms_consistent(
    const oms::DurableReservationLedger& oms) const {
  if (!oms.path_identity_matches()) return false;
  for (const auto& [token,active] : active_) {
    (void)token;
    if (!active.order_id) continue;
    const auto& intent=active.admission.intent;
    const auto hold=oms.snapshot_hold(intent.tenant_id,active.reservation_id);
    const auto order=oms.snapshot(intent.tenant_id,active.order_id);
    if (!hold || !order || hold->route!=oms::Route::External ||
        hold->order!=active.order_id ||
        hold->revision!=active.order_revision ||
        hold->lots!=active.remaining ||
        hold->cancelled_lots!=active.cancelled_pending_late_fill ||
        order->order.revision!=active.order_revision ||
        order->order.account!=intent.account_id ||
        order->order.venue!=intent.venue_id ||
        order->order.instrument!=intent.instrument_id ||
        order->order.side!=intent.side) return false;
  }
  for (const auto& [identity,fill] : fills_) {
    const auto active=active_.find(fill.first);
    if (active==active_.end() || !active->second.reservation_id ||
        !oms.external_fill_recorded(
            std::get<0>(identity),std::get<1>(identity),
            std::get<2>(identity),std::get<3>(identity),
            active->second.reservation_id,fill.second))
      return false;
  }
  return oms.path_identity_matches();
}

ConsumeStatusV1 QuantityRiskLedgerV1::consume_fill(
    std::uint64_t token,const execution::TradeReportV1& report,
    const execution::ExecutionIngressJournal& ingress) {
  if (!token || !report.venue_id || !report.venue_session_id ||
      !report.execution_id || !report.quantity_lots)
    return ConsumeStatusV1::Invalid;
  auto active=active_.find(token);
  if (active==active_.end()) return ConsumeStatusV1::MissingAdmission;
  const auto& intent=active->second.admission.intent;
  if (!active->second.order_id ||
      report.envelope.tenant_id!=intent.tenant_id ||
      report.account_id!=intent.account_id ||
      report.venue_id!=intent.venue_id ||
      report.instrument_id!=intent.instrument_id ||
      report.side!=intent.side ||
      report.order_id!=active->second.order_id ||
      report.order_revision!=active->second.order_revision ||
      report.price_ticks<=0 ||
      (intent.side==contracts::Side::Buy &&
       report.price_ticks>intent.limit_price_ticks) ||
      (intent.side==contracts::Side::Sell &&
       report.price_ticks<intent.limit_price_ticks))
    return ConsumeStatusV1::ScopeMismatch;
  if (!ingress.healthy() || !ingress.path_identity_matches())
    return ConsumeStatusV1::UnconfirmedFact;
  const auto fact=ingress.ledger().find(runtime::identity_of(report.envelope));
  if (!fact ||
      fact->envelope.event_id!=report.envelope.event_id ||
      fact->envelope.tenant_id!=report.envelope.tenant_id ||
      fact->envelope.producer_id!=report.envelope.producer_id ||
      fact->envelope.partition_key!=report.envelope.partition_key ||
      fact->envelope.producer_sequence!=
          report.envelope.producer_sequence ||
      fact->envelope.correlation_id!=report.envelope.correlation_id ||
      fact->envelope.causation_id!=report.envelope.causation_id ||
      fact->envelope.schema_version!=report.envelope.schema_version ||
      fact->execution_id!=report.execution_id ||
      fact->venue_session_id!=report.venue_session_id ||
      fact->order_id!=report.order_id ||
      fact->order_revision!=report.order_revision ||
      fact->account_id!=report.account_id ||
      fact->venue_id!=report.venue_id ||
      fact->instrument_id!=report.instrument_id ||
      fact->side!=report.side ||
      fact->quantity_lots!=report.quantity_lots ||
      fact->price_ticks!=report.price_ticks)
    return ConsumeStatusV1::UnconfirmedFact;
  const auto key=std::tuple{intent.tenant_id,report.venue_id,
                            report.venue_session_id,report.execution_id};
  if (const auto old=fills_.find(key);old!=fills_.end())
    return old->second==std::pair{token,report.quantity_lots} ? ConsumeStatusV1::Replay
                                              : ConsumeStatusV1::IdempotencyConflict;
  if (report.quantity_lots>active->second.remaining+
                           active->second.cancelled_pending_late_fill)
    return ConsumeStatusV1::Overfill;
  auto& limit=limits_.at(scope_of(active->second.admission.intent));
  const auto from_active=std::min(report.quantity_lots,active->second.remaining);
  active->second.remaining-=from_active;
  active->second.cancelled_pending_late_fill-=
      report.quantity_lots-from_active;
  limit.reserved-=report.quantity_lots;
  fills_.emplace(key,std::pair{token,report.quantity_lots});
  return ConsumeStatusV1::Applied;
}

CancelStatusV1 QuantityRiskLedgerV1::transfer_cancel(
    std::uint64_t token,
    const contracts::ExternalCancelConfirmedV1& fact) {
  if (!token || !fact.valid()) return CancelStatusV1::Invalid;
  const auto found=active_.find(token);
  if (found==active_.end()) return CancelStatusV1::MissingAdmission;
  auto& active=found->second;
  if (active.cancel_fact)
    return *active.cancel_fact==fact ? CancelStatusV1::Replay :
                                      CancelStatusV1::IdempotencyConflict;
  const auto& intent=active.admission.intent;
  if (!active.order_id ||
      fact.envelope.tenant_id!=intent.tenant_id ||
      fact.account_id!=intent.account_id ||
      fact.venue_id!=intent.venue_id ||
      fact.instrument_id!=intent.instrument_id ||
      fact.side!=intent.side ||
      fact.order_id!=active.order_id ||
      fact.order_revision!=active.order_revision ||
      fact.reservation_id!=active.reservation_id)
    return CancelStatusV1::ScopeMismatch;
  if (active.remaining!=fact.cancelled_lots)
    return CancelStatusV1::StaleResidual;
  active.cancelled_pending_late_fill=active.remaining;
  active.remaining=0;
  active.cancel_fact=fact;
  return CancelStatusV1::Applied;
}

bool QuantityRiskLedgerV1::cancel_transferred(std::uint64_t token) const {
  const auto found=active_.find(token);
  return found!=active_.end() && found->second.cancel_fact.has_value();
}

std::uint64_t QuantityRiskLedgerV1::reserved_lots(
    QuantityRiskScopeV1 scope) const {
  const auto found=limits_.find(scope);
  return found==limits_.end() ? 0 : found->second.reserved;
}

} // namespace gtrader::risk
