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
bool equal(const execution::IngressStreamV1& a,
           const execution::IngressStreamV1& b) {
  return std::tie(a.tenant_id,a.producer_id,a.partition_key,a.epoch)==
         std::tie(b.tenant_id,b.producer_id,b.partition_key,b.epoch);
}
bool equal(const execution::TradeReportV1& a,
           const execution::TradeReportV1& b) {
  const auto& x=a.envelope;
  const auto& y=b.envelope;
  return std::tie(x.event_id,x.tenant_id,x.partition_key,x.producer_id,
                  x.producer_sequence,x.correlation_id,x.causation_id,
                  x.schema_version,a.execution_id,a.order_id,
                  a.order_revision,a.account_id,a.venue_session_id,
                  a.venue_id,a.instrument_id,a.side,a.quantity_lots,
                  a.price_ticks)==
         std::tie(y.event_id,y.tenant_id,y.partition_key,y.producer_id,
                  y.producer_sequence,y.correlation_id,y.causation_id,
                  y.schema_version,b.execution_id,b.order_id,
                  b.order_revision,b.account_id,b.venue_session_id,
                  b.venue_id,b.instrument_id,b.side,b.quantity_lots,
                  b.price_ticks);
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
  else if (limit->second.reserved>limit->second.maximum ||
           intent.open_quantity_lots>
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

RiskLiabilitySnapshotV1 QuantityRiskLedgerV1::liabilities_snapshot() const {
  RiskLiabilitySnapshotV1 result;
  result.scopes.reserve(limits_.size());
  result.tokens.reserve(active_.size());
  for (const auto& [scope,limit]:limits_)
    result.scopes.push_back({scope,limit.maximum,limit.reserved});
  for (const auto& [token,active]:active_) {
    (void)token;
    result.tokens.push_back({active.admission,active.remaining,
        active.cancelled_pending_late_fill,active.order_id,
        active.order_revision,active.reservation_id,active.cancel_fact});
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
    const auto correction=corrected_executions_.find(identity);
    const CorrectionState* state=nullptr;
    if (correction!=corrected_executions_.end()) {
      const auto found=corrections_.find(correction->second);
      if (found==corrections_.end()) return false;
      state=&found->second;
    }
    const auto effective=state &&
        state->event.kind==execution::CorrectionKindV2::Replace
        ? state->event.replacement->quantity_lots : fill.second;
    if (active==active_.end() || !active->second.reservation_id ||
        !oms.external_fill_recorded(
            std::get<0>(identity),std::get<1>(identity),
            std::get<2>(identity),std::get<3>(identity),
            active->second.reservation_id,effective))
      return false;
    if (state) {
      const auto& event=state->event;
      const auto& intent=active->second.admission.intent;
      const bool matched=event.kind==execution::CorrectionKindV2::Reverse
          ? oms.external_reverse_recorded(
                intent.tenant_id,std::get<3>(identity),event.correction_id,
                fill.second,active->second.order_id,
                active->second.order_revision,intent.account_id,
                intent.venue_id,intent.instrument_id,intent.side,
                std::get<2>(identity))
          : oms.external_replacement_recorded(
                state->oms_command_id,intent.tenant_id,
                std::get<1>(identity),std::get<2>(identity),
                std::get<3>(identity),event.correction_id,fill.second,
                state->original.price_ticks,*event.replacement);
      if (!matched) return false;
    }
  }
  return oms.path_identity_matches();
}

ConsumeStatusV1 QuantityRiskLedgerV1::consume_fill(
    std::uint64_t token,const execution::TradeReportV1& report,
    const execution::ExecutionIngressJournal& ingress) {
  return consume_confirmed_fill(token,report,ingress,nullptr);
}

ConsumeStatusV1 QuantityRiskLedgerV1::consume_confirmed_fill(
    std::uint64_t token,const execution::TradeReportV1& report,
    const execution::ExecutionIngressJournal& ingress,
    const execution::IngressReconciliationVerifierV1* verifier) {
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
  const auto wal_cut=ingress.validated_wal_cut();
  if (!wal_cut || !ingress.healthy() || !ingress.path_identity_matches())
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
  const auto authority=verify_fill_reservation(token,report,ingress,verifier);
  if (authority!=ConsumeStatusV1::Applied) return authority;
  if (ingress.validated_wal_cut()!=wal_cut)
    return ConsumeStatusV1::UnconfirmedFact;
  return consume_verified_fill(token,report,ingress.stream());
}

ConsumeStatusV1 QuantityRiskLedgerV1::verify_fill_reservation(
    std::uint64_t token,const execution::TradeReportV1& report,
    const execution::ExecutionIngressJournal& ingress,
    const execution::IngressReconciliationVerifierV1* verifier) const {
  if (!ingress.recovered_via_reconciliation(report.envelope.producer_sequence))
    return ConsumeStatusV1::Applied;
  const auto reservation=verifier
      ? ingress.reconciled_external_reservation(report,*verifier)
      : ingress.reconciled_external_reservation(report);
  if (!reservation) return ConsumeStatusV1::UnconfirmedFact;
  const auto active=active_.find(token);
  if (active==active_.end()) return ConsumeStatusV1::MissingAdmission;
  return active->second.reservation_id==*reservation
      ? ConsumeStatusV1::Applied : ConsumeStatusV1::ScopeMismatch;
}

ConsumeStatusV1 QuantityRiskLedgerV1::consume_verified_fill(
    std::uint64_t token,const execution::TradeReportV1& report,
    const execution::IngressStreamV1& stream) {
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
  const auto key=std::tuple{intent.tenant_id,report.venue_id,
                            report.venue_session_id,report.execution_id};
  if (const auto old=fills_.find(key);old!=fills_.end()) {
    const auto evidence=fill_evidence_.find(key);
    return old->second==std::pair{token,report.quantity_lots} &&
           evidence!=fill_evidence_.end() &&
           equal(evidence->second.report,report) &&
           equal(evidence->second.stream,stream)
        ? ConsumeStatusV1::Replay : ConsumeStatusV1::IdempotencyConflict;
  }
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
  fill_evidence_.emplace(key,FillEvidence{report,stream});
  return ConsumeStatusV1::Applied;
}

RiskCorrectionStatusV1 QuantityRiskLedgerV1::apply_correction(
    std::uint64_t token,const execution::TradeReportV1& original,
    const execution::IngressStreamV1& original_stream,
    const execution::ExecutionCorrectionV2& correction,
    std::uint64_t oms_command_id) {
  using Status=RiskCorrectionStatusV1;
  if (!token || !oms_command_id ||
      !execution::ExecutionCorrectionLedgerV2::valid_event(correction) ||
      correction.predecessor_revision!=0 || correction.revision!=1)
    return Status::Invalid;
  const ScopedIdentity execution_key{original.envelope.tenant_id,
      original.venue_id,original.venue_session_id,original.execution_id};
  const ScopedIdentity correction_key{correction.tenant_id,
      correction.venue_id,correction.target.venue_session_id,
      correction.correction_id};
  if (const auto old=corrections_.find(correction_key);
      old!=corrections_.end())
    return old->second.oms_command_id==oms_command_id &&
           equal(old->second.original,original) &&
           equal(old->second.original_stream,original_stream) &&
           old->second.event.tie()==correction.tie() &&
           corrected_executions_.find(execution_key)!=
               corrected_executions_.end() &&
           corrected_executions_.at(execution_key)==correction_key
        ? Status::Replay : Status::IdempotencyConflict;
  if (corrected_executions_.contains(execution_key))
    return Status::IdempotencyConflict;
  const auto fill=fills_.find(execution_key);
  if (fill==fills_.end()) return Status::MissingFill;
  const auto evidence=fill_evidence_.find(execution_key);
  if (evidence==fill_evidence_.end() ||
      !equal(evidence->second.report,original) ||
      !equal(evidence->second.stream,original_stream))
    return Status::ScopeMismatch;
  if (fill->second!=std::pair{token,original.quantity_lots})
    return Status::ScopeMismatch;
  const auto found=active_.find(token);
  if (found==active_.end()) return Status::ScopeMismatch;
  auto& active=found->second;
  const auto& intent=active.admission.intent;
  if (correction.target.tie()!=execution::ExecutionTargetKeyV2{
          original.envelope.tenant_id,original.venue_id,
          original.venue_session_id,original.execution_id}.tie() ||
      correction.target_source_key.tie()!=execution::SourceEventKeyV2{
          original_stream.tenant_id,original_stream.producer_id,
          original_stream.partition_key,original_stream.epoch,
          original.envelope.event_id}.tie() ||
      original_stream.tenant_id!=original.envelope.tenant_id ||
      original_stream.producer_id!=original.envelope.producer_id ||
      original_stream.partition_key!=original.envelope.partition_key ||
      original.envelope.tenant_id!=intent.tenant_id ||
      original.account_id!=intent.account_id ||
      original.venue_id!=intent.venue_id ||
      original.instrument_id!=intent.instrument_id ||
      original.side!=intent.side ||
      original.order_id!=active.order_id ||
      original.order_revision!=active.order_revision ||
      original.price_ticks<=0 || !original.quantity_lots)
    return Status::ScopeMismatch;
  if (correction.kind==execution::CorrectionKindV2::Replace) {
    const auto& replacement=*correction.replacement;
    if (replacement.account_id!=intent.account_id ||
        replacement.instrument_id!=intent.instrument_id ||
        replacement.side!=intent.side ||
        replacement.order_id!=active.order_id ||
        replacement.order_revision!=active.order_revision ||
        replacement.price_ticks<=0 ||
        (intent.side==contracts::Side::Buy &&
         replacement.price_ticks>intent.limit_price_ticks) ||
        (intent.side==contracts::Side::Sell &&
         replacement.price_ticks<intent.limit_price_ticks))
      return Status::ScopeMismatch;
  }
  auto& limit=limits_.at(scope_of(intent));
  const auto next=correction.kind==execution::CorrectionKindV2::Reverse
      ? 0 : correction.replacement->quantity_lots;
  if (next>original.quantity_lots) {
    const auto extra=next-original.quantity_lots;
    if (extra>active.remaining &&
        extra-active.remaining>active.cancelled_pending_late_fill)
      return Status::Overfill;
    if (limit.reserved<extra) return Status::Invalid;
    const auto from_active=std::min(extra,active.remaining);
    active.remaining-=from_active;
    active.cancelled_pending_late_fill-=extra-from_active;
    limit.reserved-=extra;
  } else {
    const auto restored=original.quantity_lots-next;
    if (restored>std::numeric_limits<std::uint64_t>::max()-limit.reserved ||
        restored>std::numeric_limits<std::uint64_t>::max()-
            (active.cancel_fact ? active.cancelled_pending_late_fill
                                : active.remaining))
      return Status::Invalid;
    if (active.cancel_fact)
      active.cancelled_pending_late_fill+=restored;
    else active.remaining+=restored;
    limit.reserved+=restored;
  }
  corrections_.emplace(correction_key,CorrectionState{
      correction,oms_command_id,original,original_stream});
  corrected_executions_.emplace(execution_key,correction_key);
  return Status::Applied;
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
