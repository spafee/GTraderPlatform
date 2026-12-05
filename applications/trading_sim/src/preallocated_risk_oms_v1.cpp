#include <gtrader/trading_sim/preallocated_risk_oms_v1.hpp>

#include <limits>
#include <string_view>
#include <tuple>

namespace gtrader::trading_sim {
namespace {
bool capacity_ok(std::size_t capacity) noexcept {
  return capacity>=1 && capacity<=65536;
}
bool same_intent(const contracts::ExecutionIntentV1& a,
                 const contracts::ExecutionIntentV1& b) noexcept {
  return std::tie(a.intent_id,a.tenant_id,a.account_id,a.book_id,a.venue_id,
      a.instrument_id,a.side,a.limit_price_ticks,a.open_quantity_lots,
      a.risk_admission_token)==
      std::tie(b.intent_id,b.tenant_id,b.account_id,b.book_id,b.venue_id,
      b.instrument_id,b.side,b.limit_price_ticks,b.open_quantity_lots,
      b.risk_admission_token);
}
bool same_command(const RiskOmsCommandV1& a,
                  const RiskOmsCommandV1& b) noexcept {
  return a.risk_command_id==b.risk_command_id &&
      a.oms_command_id==b.oms_command_id &&
      same_intent(a.intent,b.intent) && a.order_id==b.order_id &&
      a.order_revision==b.order_revision &&
      a.reservation_id==b.reservation_id;
}
bool valid_intent(const contracts::ExecutionIntentV1& intent) noexcept {
  return intent.intent_id && intent.tenant_id && intent.account_id &&
      intent.book_id && intent.venue_id && intent.instrument_id &&
      intent.limit_price_ticks>0 && intent.open_quantity_lots &&
      intent.risk_admission_token==0 &&
      (intent.side==contracts::Side::Buy ||
       intent.side==contracts::Side::Sell);
}
bool same_trade(const BoundTradeV1& a,const BoundTradeV1& b) noexcept {
  const auto& x=a.report;
  const auto& y=b.report;
  // The source epoch is part of execution identity for correction proof.
  return a.route_plan_id==b.route_plan_id &&
      a.expected_venue_session_id==b.expected_venue_session_id &&
      a.risk_token==b.risk_token && a.reservation_id==b.reservation_id &&
      std::tie(x.envelope.event_id,x.envelope.tenant_id,
          x.envelope.partition_key,x.envelope.producer_id,
          x.envelope.producer_sequence,x.envelope.correlation_id,
          x.envelope.causation_id,x.envelope.schema_version,
          x.execution_id,x.order_id,x.order_revision,x.account_id,
          x.venue_session_id,x.venue_id,x.instrument_id,x.side,
          x.quantity_lots,x.price_ticks)==
      std::tie(y.envelope.event_id,y.envelope.tenant_id,
          y.envelope.partition_key,y.envelope.producer_id,
          y.envelope.producer_sequence,y.envelope.correlation_id,
          y.envelope.causation_id,y.envelope.schema_version,
          y.execution_id,y.order_id,y.order_revision,y.account_id,
          y.venue_session_id,y.venue_id,y.instrument_id,y.side,
          y.quantity_lots,y.price_ticks) &&
      a.source_key.tie()==b.source_key.tie();
}
void hash_u64(std::uint64_t& hash,std::uint64_t value) noexcept {
  for (int shift=56;shift>=0;shift-=8) {
    hash^=static_cast<std::uint8_t>(value>>shift);
    hash*=1099511628211ULL;
  }
}
}

PreallocatedRiskOmsV1::PreallocatedRiskOmsV1(
    std::size_t limit_capacity,std::size_t order_capacity,
    std::size_t admission_capacity,std::size_t hold_capacity,
    std::size_t receipt_capacity,std::uint64_t first_token,
    std::size_t execution_capacity,std::size_t position_capacity)
    :next_token_(first_token),first_token_(first_token),
     valid_(first_token && capacity_ok(limit_capacity) &&
            capacity_ok(order_capacity) &&
            capacity_ok(admission_capacity) && capacity_ok(hold_capacity) &&
            capacity_ok(receipt_capacity) &&
            ((!execution_capacity && !position_capacity) ||
             (capacity_ok(execution_capacity) &&
              capacity_ok(position_capacity)))) {
  if (!valid_) return;
  limits_.resize(limit_capacity);
  orders_.resize(order_capacity);
  admissions_.resize(admission_capacity);
  holds_.resize(hold_capacity);
  receipts_.resize(receipt_capacity);
  executions_.resize(execution_capacity);
  positions_.resize(position_capacity);
}

bool PreallocatedRiskOmsV1::on_owner() const noexcept {
  return sealed_ && owner_==std::this_thread::get_id();
}

bool PreallocatedRiskOmsV1::preload_limit(
    risk::QuantityRiskScopeV1 scope,std::uint64_t maximum) noexcept {
  if (!valid_ || sealed_ || !scope.tenant_id || !scope.account_id ||
      !scope.instrument_id || !maximum) return false;
  for (const auto& entry:limits_)
    if (entry.used && entry.scope==scope) return false;
  for (auto& entry:limits_)
    if (!entry.used) {
      entry={scope,maximum,0,true};
      return true;
    }
  return false;
}

bool PreallocatedRiskOmsV1::preload_order(
    const oms::Order& order) noexcept {
  if (!valid_ || sealed_ || !order.tenant || !order.id ||
      !order.revision || !order.account || !order.venue ||
      !order.instrument || !order.lots ||
      (order.side!=contracts::Side::Buy &&
       order.side!=contracts::Side::Sell)) return false;
  for (const auto& entry:orders_)
    if (entry.used && entry.view.order.tenant==order.tenant &&
        entry.view.order.id==order.id) return false;
  for (auto& entry:orders_)
    if (!entry.used) {
      entry={oms::View{order},true};
      return true;
    }
  return false;
}

bool PreallocatedRiskOmsV1::seal() noexcept {
  if (!valid_ || sealed_) return false;
  owner_=std::this_thread::get_id();
  sealed_=true;
  return true;
}

std::optional<std::uint64_t> PreallocatedRiskOmsV1::preload_fingerprint(
    std::uint64_t partition,std::uint64_t epoch) const noexcept {
  if (!on_owner() || !partition || !epoch) return std::nullopt;
  std::uint64_t hash=14695981039346656037ULL;
  for (const unsigned char byte:std::string_view("GRC1PRELOADV1")) {
    hash^=byte;
    hash*=1099511628211ULL;
  }
  hash_u64(hash,partition);
  hash_u64(hash,epoch);
  hash_u64(hash,first_token_);
  hash_u64(hash,limits_.size());
  hash_u64(hash,orders_.size());
  hash_u64(hash,admissions_.size());
  hash_u64(hash,holds_.size());
  hash_u64(hash,receipts_.size());
  // Preserve the exact GRC1 preload hash for legacy instances.
  if (!executions_.empty()) {
    hash_u64(hash,executions_.size());
    hash_u64(hash,positions_.size());
  }
  for (const auto& entry:limits_) {
    hash_u64(hash,entry.used);
    if (!entry.used) continue;
    hash_u64(hash,entry.scope.tenant_id);
    hash_u64(hash,entry.scope.account_id);
    hash_u64(hash,entry.scope.instrument_id);
    hash_u64(hash,entry.maximum);
  }
  for (const auto& entry:orders_) {
    hash_u64(hash,entry.used);
    if (!entry.used) continue;
    const auto& order=entry.view.order;
    hash_u64(hash,order.tenant);
    hash_u64(hash,order.id);
    hash_u64(hash,order.revision);
    hash_u64(hash,order.account);
    hash_u64(hash,order.venue);
    hash_u64(hash,order.instrument);
    hash_u64(hash,order.lots);
    hash_u64(hash,static_cast<std::uint8_t>(order.side));
  }
  return hash ? hash : 1;
}

bool PreallocatedRiskOmsV1::pristine_for_replay() const noexcept {
  // Only apply() advances generation; preload is sealed before replay.
  return on_owner() && generation_==1;
}

bool PreallocatedRiskOmsV1::grc1_compatible() const noexcept {
  return (route_claim_state_.load(std::memory_order_acquire)&
          kRouteFrozen)==0;
}

PreparedRiskOmsV1 PreallocatedRiskOmsV1::prepare(
    const RiskOmsCommandV1& command) const noexcept {
  return prepare_impl(command,false);
}

PreparedRiskOmsV1 PreallocatedRiskOmsV1::prepare_causal(
    const RiskOmsCommandV1& command) const noexcept {
  return prepare_impl(command,true);
}

std::optional<RiskOmsResultV1> PreallocatedRiskOmsV1::original_result_for(
    const RiskOmsCommandV1& command) const noexcept {
  if (!on_owner()) return std::nullopt;
  for (const auto& receipt:receipts_)
    if (receipt.used && same_command(receipt.command,command))
      return receipt.result;
  return std::nullopt;
}

PreparedRiskOmsV1 PreallocatedRiskOmsV1::prepare_impl(
    const RiskOmsCommandV1& command,bool causal) const noexcept {
  PreparedRiskOmsV1 result;
  result.owner_=this;
  result.command_=command;
  auto reject=[&](RiskOmsStatusV1 status) noexcept {
    result.result_.status=status;
    return result;
  };
  if (!valid_ || !sealed_) return reject(RiskOmsStatusV1::Unsealed);
  if (!on_owner()) return reject(RiskOmsStatusV1::WrongThread);
  result.generation_=generation_;
  if (!command.intent.tenant_id || !command.risk_command_id ||
      !command.oms_command_id) return reject(RiskOmsStatusV1::Invalid);
  for (const auto& receipt:receipts_) {
    if (!receipt.used ||
        receipt.command.intent.tenant_id!=command.intent.tenant_id)
      continue;
    const bool same_risk=
        receipt.command.risk_command_id==command.risk_command_id;
    const bool same_oms=
        receipt.command.oms_command_id==command.oms_command_id;
    if (!same_risk && !same_oms) continue;
    if (!same_risk || !same_oms ||
        !same_command(receipt.command,command))
      return reject(RiskOmsStatusV1::IdempotencyConflict);
    result.result_=receipt.result;
    if (result.result_.status==RiskOmsStatusV1::Applied)
      result.result_.status=RiskOmsStatusV1::Replay;
    return result;
  }
  if (command.intent.intent_id)
    for (const auto& receipt:receipts_)
      if (receipt.used &&
          receipt.command.intent.tenant_id==command.intent.tenant_id &&
          receipt.command.intent.intent_id==command.intent.intent_id)
        return reject(RiskOmsStatusV1::IdempotencyConflict);
  if ((causal && !causal_transition_frozen_) ||
      causal != static_cast<bool>(
          route_claim_state_.load(std::memory_order_acquire)&kRouteFrozen))
    return reject(RiskOmsStatusV1::CausalCutRequired);
  if (generation_==std::numeric_limits<std::uint64_t>::max())
    return reject(RiskOmsStatusV1::Backpressure);
  bool receipt_found=false;
  for (std::size_t i=0;i<receipts_.size();++i)
    if (!receipts_[i].used) {
      result.receipt_slot_=i;
      receipt_found=true;
      break;
    }
  if (!receipt_found) return reject(RiskOmsStatusV1::Backpressure);
  result.recordable_=true;
  if (!valid_intent(command.intent) || !command.order_id ||
      !command.order_revision || !command.reservation_id)
    return reject(RiskOmsStatusV1::Invalid);
  const auto& intent=command.intent;
  const risk::QuantityRiskScopeV1 scope{
      intent.tenant_id,intent.account_id,intent.instrument_id};
  bool limit_found=false;
  for (std::size_t i=0;i<limits_.size();++i)
    if (limits_[i].used && limits_[i].scope==scope) {
      result.limit_slot_=i;
      limit_found=true;
      break;
    }
  if (!limit_found) return reject(RiskOmsStatusV1::MissingLimit);
  bool order_found=false;
  for (std::size_t i=0;i<orders_.size();++i)
    if (orders_[i].used && orders_[i].view.order.tenant==intent.tenant_id &&
        orders_[i].view.order.id==command.order_id) {
      result.order_slot_=i;
      order_found=true;
      break;
    }
  if (!order_found) return reject(RiskOmsStatusV1::MissingOrder);
  const auto& order=orders_[result.order_slot_].view.order;
  if (order.revision!=command.order_revision)
    return reject(RiskOmsStatusV1::StaleRevision);
  if (order.account!=intent.account_id || order.venue!=intent.venue_id ||
      order.instrument!=intent.instrument_id || order.side!=intent.side)
    return reject(RiskOmsStatusV1::ScopeMismatch);
  for (const auto& admission:admissions_)
    if (admission.used &&
        admission.admission.intent.tenant_id==intent.tenant_id &&
        admission.admission.intent.intent_id==intent.intent_id)
      return reject(RiskOmsStatusV1::IdempotencyConflict);
  for (const auto& hold:holds_)
    if (hold.used && hold.tenant==intent.tenant_id &&
        hold.reservation==command.reservation_id)
      return reject(RiskOmsStatusV1::ReservationExists);
  const auto& limit=limits_[result.limit_slot_];
  if (limit.reserved>limit.maximum ||
      intent.open_quantity_lots>limit.maximum-limit.reserved)
    return reject(RiskOmsStatusV1::LimitExceeded);
  const auto& view=orders_[result.order_slot_].view;
  if (view.external>view.order.lots ||
      intent.open_quantity_lots>view.available())
    return reject(RiskOmsStatusV1::NoCapacity);
  if (token_exhausted_ ||
      next_token_==std::numeric_limits<std::uint64_t>::max())
    return reject(RiskOmsStatusV1::TokenExhausted);
  bool admission_found=false,hold_found=false;
  for (std::size_t i=0;i<admissions_.size();++i)
    if (!admissions_[i].used) {
      result.admission_slot_=i;
      admission_found=true;
      break;
    }
  for (std::size_t i=0;i<holds_.size();++i)
    if (!holds_[i].used) {
      result.hold_slot_=i;
      hold_found=true;
      break;
    }
  if (!admission_found || !hold_found) {
    result.recordable_=false;
    return reject(RiskOmsStatusV1::Backpressure);
  }
  result.prospective_token_=next_token_;
  return reject(RiskOmsStatusV1::Ready);
}

RiskOmsResultV1 PreallocatedRiskOmsV1::apply(
    const PreparedRiskOmsV1& prepared) noexcept {
  if (!on_owner()) return {RiskOmsStatusV1::WrongThread,{},{}};
  if (prepared.owner_!=this || prepared.generation_!=generation_)
    return {RiskOmsStatusV1::StalePrepared,{},{}};
  if (!prepared.recordable_) return prepared.result_;
  if (prepared.result_.status==RiskOmsStatusV1::Ready) {
    auto& limit=limits_[prepared.limit_slot_];
    auto& view=orders_[prepared.order_slot_].view;
    const auto lots=prepared.command_.intent.open_quantity_lots;
    limit.reserved+=lots;
    view.external+=lots;
    const risk::AdmissionV1 admission{
        next_token_++,prepared.command_.risk_command_id,
        prepared.command_.intent};
    const oms::ReservationView hold{
        prepared.command_.order_id,prepared.command_.order_revision,
        lots,0,oms::Route::External,false,false,0,0};
    admissions_[prepared.admission_slot_]={admission,true};
    holds_[prepared.hold_slot_]={
        prepared.command_.intent.tenant_id,
        prepared.command_.reservation_id,hold,std::nullopt,true};
    RiskOmsResultV1 applied{RiskOmsStatusV1::Applied,admission,hold};
    receipts_[prepared.receipt_slot_]={
        prepared.command_,applied,true};
    ++generation_;
    return applied;
  }
  receipts_[prepared.receipt_slot_]={
      prepared.command_,prepared.result_,true};
  ++generation_;
  return prepared.result_;
}

PreparedTradeV1 PreallocatedRiskOmsV1::prepare_trade(
    const BoundTradeV1& trade) const noexcept {
  PreparedTradeV1 prepared;
  prepared.owner_=this;
  prepared.trade_=trade;
  auto reject=[&](TradeApplyStatusV1 status) noexcept {
    prepared.status_=status;
    return prepared;
  };
  if (!valid_ || !sealed_ || executions_.empty())
    return reject(TradeApplyStatusV1::Unsealed);
  if (!on_owner()) return reject(TradeApplyStatusV1::WrongThread);
  prepared.generation_=generation_;
  const auto& report=trade.report;
  if (!report.envelope.valid() || !report.execution_id ||
      !report.order_id || !report.order_revision || !report.account_id ||
      !report.venue_session_id || !report.venue_id ||
      !report.instrument_id || !report.quantity_lots ||
      report.price_ticks<=0 || !trade.route_plan_id ||
      !trade.expected_venue_session_id || !trade.risk_token ||
      !trade.reservation_id ||
      (report.side!=contracts::Side::Buy &&
       report.side!=contracts::Side::Sell))
    return reject(TradeApplyStatusV1::Invalid);
  if (report.envelope.correlation_id!=trade.route_plan_id ||
      report.venue_session_id!=trade.expected_venue_session_id)
    return reject(TradeApplyStatusV1::ScopeMismatch);
  const auto& source=trade.source_key;
  const bool source_bound=source.tenant_id || source.producer_id ||
      source.partition_key || source.epoch || source.event_id;
  if (source_bound &&
      (!source.epoch || source.tenant_id!=report.envelope.tenant_id ||
       source.producer_id!=report.envelope.producer_id ||
       source.partition_key!=report.envelope.partition_key ||
       source.event_id!=report.envelope.event_id))
    return reject(TradeApplyStatusV1::ScopeMismatch);
  for (const auto& entry:executions_) {
    if (!entry.used) continue;
    const auto& seen=entry.trade.report;
    const bool same_execution=
        seen.envelope.tenant_id==report.envelope.tenant_id &&
        seen.venue_id==report.venue_id &&
        seen.venue_session_id==report.venue_session_id &&
        seen.execution_id==report.execution_id;
    const bool same_event=
        runtime::identity_of(seen.envelope)==
        runtime::identity_of(report.envelope);
    const bool same_source=trade.source_key.epoch &&
        entry.trade.source_key.tie()==trade.source_key.tie();
    if (same_source && !same_execution && !same_event)
      return reject(TradeApplyStatusV1::IdempotencyConflict);
    if (!same_execution && !same_event) continue;
    return reject(same_trade(entry.trade,trade) ?
        TradeApplyStatusV1::Replay :
        TradeApplyStatusV1::IdempotencyConflict);
  }
  if (grc1_pending_) return reject(TradeApplyStatusV1::Grc1Pending);
  bool admission_found=false;
  const risk::AdmissionV1* admission=nullptr;
  for (const auto& entry:admissions_)
    if (entry.used && entry.admission.token==trade.risk_token) {
      admission=&entry.admission;
      admission_found=true;
      break;
    }
  if (!admission_found) return reject(TradeApplyStatusV1::MissingAdmission);
  bool route_binding_found=false;
  for (const auto& receipt:receipts_)
    if (receipt.used && receipt.result.admission &&
        receipt.result.admission->token==trade.risk_token &&
        receipt.command.intent.tenant_id==report.envelope.tenant_id &&
        receipt.command.order_id==report.order_id &&
        receipt.command.order_revision==report.order_revision &&
        receipt.command.reservation_id==trade.reservation_id) {
      route_binding_found=true;
      break;
    }
  if (!route_binding_found) return reject(TradeApplyStatusV1::ScopeMismatch);
  const auto& intent=admission->intent;
  if (intent.tenant_id!=report.envelope.tenant_id ||
      intent.account_id!=report.account_id ||
      intent.venue_id!=report.venue_id ||
      intent.instrument_id!=report.instrument_id ||
      intent.side!=report.side)
    return reject(TradeApplyStatusV1::ScopeMismatch);
  bool limit_found=false,order_found=false,hold_found=false;
  for (std::size_t i=0;i<limits_.size();++i)
    if (limits_[i].used && limits_[i].scope==
        risk::QuantityRiskScopeV1{intent.tenant_id,intent.account_id,
                                   intent.instrument_id}) {
      prepared.limit_slot_=i;
      limit_found=true;
      break;
    }
  for (std::size_t i=0;i<orders_.size();++i)
    if (orders_[i].used &&
        orders_[i].view.order.tenant==report.envelope.tenant_id &&
        orders_[i].view.order.id==report.order_id) {
      prepared.order_slot_=i;
      order_found=true;
      break;
    }
  for (std::size_t i=0;i<holds_.size();++i)
    if (holds_[i].used &&
        holds_[i].tenant==report.envelope.tenant_id &&
        holds_[i].reservation==trade.reservation_id) {
      prepared.hold_slot_=i;
      hold_found=true;
      break;
    }
  if (!limit_found || !order_found || !hold_found)
    return reject(TradeApplyStatusV1::ScopeMismatch);
  const auto& view=orders_[prepared.order_slot_].view;
  const auto& order=view.order;
  const auto& hold=holds_[prepared.hold_slot_].view;
  if (order.revision!=report.order_revision ||
      order.account!=report.account_id || order.venue!=report.venue_id ||
      order.instrument!=report.instrument_id || order.side!=report.side ||
      hold.order!=report.order_id ||
      hold.revision!=report.order_revision ||
      hold.route!=oms::Route::External)
    return reject(TradeApplyStatusV1::ScopeMismatch);
  const auto lots=report.quantity_lots;
  if ((lots>hold.lots && lots-hold.lots>hold.cancelled_lots) ||
      (lots>view.external && lots-view.external>view.cancelled) ||
      lots>limits_[prepared.limit_slot_].reserved ||
      view.executed>order.lots || lots>order.lots-view.executed)
    return reject(TradeApplyStatusV1::Overfill);
  if (lots>static_cast<std::uint64_t>(
          std::numeric_limits<std::int64_t>::max()))
    return reject(TradeApplyStatusV1::ArithmeticOverflow);
  bool position_found=false;
  for (std::size_t i=0;i<positions_.size();++i)
    if (positions_[i].used &&
        positions_[i].tenant==report.envelope.tenant_id &&
        positions_[i].account==report.account_id &&
        positions_[i].instrument==report.instrument_id) {
      prepared.position_slot_=i;
      position_found=true;
      break;
    }
  if (!position_found)
    for (std::size_t i=0;i<positions_.size();++i)
      if (!positions_[i].used) {
        prepared.position_slot_=i;
        position_found=true;
        break;
      }
  if (!position_found) return reject(TradeApplyStatusV1::Backpressure);
  const auto current=positions_[prepared.position_slot_].lots;
  const auto signed_lots=static_cast<std::int64_t>(lots);
  if ((report.side==contracts::Side::Buy &&
       current>std::numeric_limits<std::int64_t>::max()-signed_lots) ||
      (report.side==contracts::Side::Sell &&
       current<std::numeric_limits<std::int64_t>::min()+signed_lots))
    return reject(TradeApplyStatusV1::ArithmeticOverflow);
  bool execution_found=false;
  for (std::size_t i=0;i<executions_.size();++i)
    if (!executions_[i].used) {
      prepared.execution_slot_=i;
      execution_found=true;
      break;
    }
  if (!execution_found) return reject(TradeApplyStatusV1::Backpressure);
  if (generation_==std::numeric_limits<std::uint64_t>::max())
    return reject(TradeApplyStatusV1::Backpressure);
  return reject(TradeApplyStatusV1::Ready);
}

TradeApplyStatusV1 PreallocatedRiskOmsV1::apply_trade(
    const PreparedTradeV1& prepared) noexcept {
  if (!on_owner()) return TradeApplyStatusV1::WrongThread;
  if (prepared.owner_!=this || prepared.generation_!=generation_)
    return TradeApplyStatusV1::StalePrepared;
  if (prepared.status_!=TradeApplyStatusV1::Ready)
    return prepared.status_;
  if (grc1_pending_) return TradeApplyStatusV1::Grc1Pending;
  // A claim that acquired the low-bit lease must publish or cancel first.
  // The CAS revokes all future leases before releasing Risk liability.
  auto claims=route_claim_state_.load(std::memory_order_acquire);
  if (!(claims&kRouteFrozen)) {
    std::uint32_t expected{};
    if (!route_claim_state_.compare_exchange_strong(expected,kRouteFrozen,
            std::memory_order_acq_rel))
      return TradeApplyStatusV1::ClaimInFlight;
  }
  const auto& report=prepared.trade_.report;
  const auto lots=report.quantity_lots;
  limits_[prepared.limit_slot_].reserved-=lots;
  auto& view=orders_[prepared.order_slot_].view;
  auto& hold=holds_[prepared.hold_slot_].view;
  const auto from_active=std::min(lots,hold.lots);
  const auto from_cancelled=lots-from_active;
  const auto from_external=std::min(lots,view.external);
  const auto from_cancelled_view=lots-from_external;
  view.external-=from_external;
  view.cancelled-=from_cancelled_view;
  view.executed+=lots;
  hold.lots-=from_active;
  hold.cancelled_lots-=from_cancelled;
  auto& position=positions_[prepared.position_slot_];
  position.tenant=report.envelope.tenant_id;
  position.account=report.account_id;
  position.instrument=report.instrument_id;
  const auto signed_lots=static_cast<std::int64_t>(lots);
  position.lots+=report.side==contracts::Side::Buy ?
      signed_lots : -signed_lots;
  position.used=true;
  executions_[prepared.execution_slot_].trade=prepared.trade_;
  executions_[prepared.execution_slot_].effective_lots=lots;
  executions_[prepared.execution_slot_].used=true;
  ++generation_;
  return TradeApplyStatusV1::Applied;
}

PreparedCorrectionV1 PreallocatedRiskOmsV1::prepare_correction(
    const execution::ExecutionCorrectionV2& correction,
    std::uint64_t expected_risk_token) const noexcept {
  PreparedCorrectionV1 prepared;
  prepared.owner_=this;
  prepared.correction_=correction;
  auto reject=[&](CorrectionApplyStatusV1 status) noexcept {
    prepared.status_=status;
    return prepared;
  };
  if (!valid_ || !sealed_) return reject(CorrectionApplyStatusV1::Invalid);
  if (!on_owner()) return reject(CorrectionApplyStatusV1::WrongThread);
  prepared.generation_=generation_;
  if (correction.predecessor_revision!=0 || correction.revision!=1)
    return reject(CorrectionApplyStatusV1::OldRevision);
  if (!execution::ExecutionCorrectionLedgerV2::valid_event(correction))
    return reject(CorrectionApplyStatusV1::Invalid);

  std::size_t selected=executions_.size();
  for (std::size_t i=0;i<executions_.size();++i) {
    const auto& slot=executions_[i];
    if (!slot.used) continue;
    if (slot.correction) {
      const auto& old=*slot.correction;
      const bool same_correction=old.tenant_id==correction.tenant_id &&
          old.venue_id==correction.venue_id &&
          old.target.venue_session_id==correction.target.venue_session_id &&
          old.correction_id==correction.correction_id;
      const bool same_source=old.source_key.tie()==correction.source_key.tie();
      if (same_correction || same_source ||
          old.target.tie()==correction.target.tie())
        return reject(old.tie()==correction.tie() &&
                      (!expected_risk_token ||
                       expected_risk_token==slot.trade.risk_token) ?
            CorrectionApplyStatusV1::Replay :
            CorrectionApplyStatusV1::IdempotencyConflict);
    }
    const auto& original=slot.trade;
    const auto& report=original.report;
    if (report.envelope.tenant_id==correction.target.tenant_id &&
        report.venue_id==correction.target.venue_id &&
        report.venue_session_id==correction.target.venue_session_id &&
        report.execution_id==correction.target.execution_id)
      selected=i;
    if (slot.trade.source_key.tie()==correction.source_key.tie())
      return reject(CorrectionApplyStatusV1::IdempotencyConflict);
  }
  if (selected==executions_.size())
    return reject(CorrectionApplyStatusV1::MissingExecution);
  prepared.execution_slot_=selected;
  const auto& slot=executions_[selected];
  const auto& original=slot.trade;
  const auto& report=original.report;
  const execution::SourceEventKeyV2 expected_source{
      report.envelope.tenant_id,report.envelope.producer_id,
      report.envelope.partition_key,original.source_key.epoch,
      report.envelope.event_id};
  if ((expected_risk_token && original.risk_token!=expected_risk_token) ||
      !original.source_key.epoch ||
      original.source_key.tie()!=expected_source.tie() ||
      correction.target_source_event_id!=report.envelope.event_id ||
      correction.target_source_key.tie()!=original.source_key.tie() ||
      correction.tenant_id!=report.envelope.tenant_id ||
      correction.venue_id!=report.venue_id ||
      report.venue_session_id!=original.expected_venue_session_id)
    return reject(CorrectionApplyStatusV1::ScopeMismatch);

  std::size_t hold_slot=holds_.size();
  for (std::size_t i=0;i<holds_.size();++i)
    if (holds_[i].used && holds_[i].tenant==report.envelope.tenant_id &&
        holds_[i].reservation==original.reservation_id) {
      hold_slot=i;
      break;
    }
  if (hold_slot==holds_.size())
    return reject(CorrectionApplyStatusV1::ScopeMismatch);
  prepared.hold_slot_=hold_slot;
  const auto& hold=holds_[hold_slot];

  std::size_t order_slot=orders_.size();
  for (std::size_t i=0;i<orders_.size();++i)
    if (orders_[i].used &&
        orders_[i].view.order.tenant==report.envelope.tenant_id &&
        orders_[i].view.order.id==report.order_id) {
      order_slot=i;
      break;
    }
  if (order_slot==orders_.size())
    return reject(CorrectionApplyStatusV1::ScopeMismatch);
  prepared.order_slot_=order_slot;
  const auto& order=orders_[order_slot].view.order;
  if (hold.view.route!=oms::Route::External ||
      hold.view.order!=report.order_id ||
      hold.view.revision!=report.order_revision ||
      order.account!=report.account_id || order.venue!=report.venue_id ||
      order.instrument!=report.instrument_id || order.side!=report.side ||
      slot.effective_lots!=report.quantity_lots)
    return reject(CorrectionApplyStatusV1::ScopeMismatch);

  std::size_t admission_slot=admissions_.size();
  for (std::size_t i=0;i<admissions_.size();++i)
    if (admissions_[i].used &&
        admissions_[i].admission.token==original.risk_token) {
      admission_slot=i;
      break;
    }
  if (admission_slot==admissions_.size())
    return reject(CorrectionApplyStatusV1::ScopeMismatch);
  const auto& intent=admissions_[admission_slot].admission.intent;
  if (intent.tenant_id!=report.envelope.tenant_id ||
      intent.account_id!=report.account_id ||
      intent.venue_id!=report.venue_id ||
      intent.instrument_id!=report.instrument_id ||
      intent.side!=report.side || intent.limit_price_ticks<=0 ||
      (intent.side==contracts::Side::Buy &&
       report.price_ticks>intent.limit_price_ticks) ||
      (intent.side==contracts::Side::Sell &&
       report.price_ticks<intent.limit_price_ticks))
    return reject(CorrectionApplyStatusV1::ScopeMismatch);

  std::size_t limit_slot=limits_.size();
  for (std::size_t i=0;i<limits_.size();++i)
    if (limits_[i].used && limits_[i].scope==risk::QuantityRiskScopeV1{
            intent.tenant_id,intent.account_id,intent.instrument_id}) {
      limit_slot=i;
      break;
    }
  if (limit_slot==limits_.size())
    return reject(CorrectionApplyStatusV1::ScopeMismatch);
  prepared.limit_slot_=limit_slot;

  std::size_t position_slot=positions_.size();
  for (std::size_t i=0;i<positions_.size();++i)
    if (positions_[i].used && positions_[i].tenant==report.envelope.tenant_id &&
        positions_[i].account==report.account_id &&
        positions_[i].instrument==report.instrument_id) {
      position_slot=i;
      break;
    }
  if (position_slot==positions_.size())
    return reject(CorrectionApplyStatusV1::ScopeMismatch);
  prepared.position_slot_=position_slot;

  std::uint64_t effective=0;
  if (correction.kind==execution::CorrectionKindV2::Replace) {
    const auto& replacement=*correction.replacement;
    if (replacement.account_id!=report.account_id ||
        replacement.instrument_id!=report.instrument_id ||
        replacement.side!=report.side || replacement.order_id!=report.order_id ||
        replacement.order_revision!=report.order_revision ||
        replacement.price_ticks<=0 ||
        (intent.side==contracts::Side::Buy &&
         replacement.price_ticks>intent.limit_price_ticks) ||
        (intent.side==contracts::Side::Sell &&
         replacement.price_ticks<intent.limit_price_ticks))
      return reject(CorrectionApplyStatusV1::ScopeMismatch);
    effective=replacement.quantity_lots;
  }
  const auto previous=slot.effective_lots;
  auto& view=orders_[order_slot].view;
  const auto& position=positions_[position_slot];
  if (view.executed<previous)
    return reject(CorrectionApplyStatusV1::ScopeMismatch);
  const auto other_executed=view.executed-previous;
  if (effective>order.lots || other_executed>order.lots-effective)
    return reject(CorrectionApplyStatusV1::AuthorizedQuantityExceeded);
  if (effective>previous) {
    const auto increase=effective-previous;
    const auto from_active=std::min(increase,hold.view.lots);
    const auto from_cancelled=increase-from_active;
    if (from_cancelled>hold.view.cancelled_lots ||
        view.external<from_active || view.cancelled<from_cancelled)
      return reject(CorrectionApplyStatusV1::Overfill);
    if (limits_[limit_slot].reserved<increase)
      return reject(CorrectionApplyStatusV1::ScopeMismatch);
    if (view.executed>std::numeric_limits<std::uint64_t>::max()-increase)
      return reject(CorrectionApplyStatusV1::ArithmeticOverflow);
    prepared.consume_active_=from_active;
    prepared.consume_cancelled_=from_cancelled;
  } else if (effective<previous) {
    const auto restore=previous-effective;
    const auto& limit=limits_[limit_slot];
    if (restore>std::numeric_limits<std::uint64_t>::max()-limit.reserved ||
        (hold.view.cancel_confirmed &&
         (restore>std::numeric_limits<std::uint64_t>::max()-
                      hold.view.cancelled_lots ||
          restore>std::numeric_limits<std::uint64_t>::max()-view.cancelled)) ||
        (!hold.view.cancel_confirmed &&
         (restore>std::numeric_limits<std::uint64_t>::max()-hold.view.lots ||
          restore>std::numeric_limits<std::uint64_t>::max()-view.external)))
      return reject(CorrectionApplyStatusV1::ArithmeticOverflow);
    if (view.executed<restore)
      return reject(CorrectionApplyStatusV1::ScopeMismatch);
    prepared.restore_lots_=restore;
  }

  const auto signed_max=std::numeric_limits<std::int64_t>::max();
  const auto signed_min=std::numeric_limits<std::int64_t>::min();
  const auto delta=effective>previous ? effective-previous : previous-effective;
  if (delta>static_cast<std::uint64_t>(signed_max))
    return reject(CorrectionApplyStatusV1::ArithmeticOverflow);
  auto next_position=position.lots;
  const bool increase=effective>previous;
  const bool add_positive=(report.side==contracts::Side::Buy)==increase;
  const auto signed_delta=static_cast<std::int64_t>(delta);
  if (add_positive) {
    if (next_position>signed_max-signed_delta)
      return reject(CorrectionApplyStatusV1::ArithmeticOverflow);
    next_position+=signed_delta;
  } else {
    if (next_position<signed_min+signed_delta)
      return reject(CorrectionApplyStatusV1::ArithmeticOverflow);
    next_position-=signed_delta;
  }
  if (generation_==std::numeric_limits<std::uint64_t>::max())
    return reject(CorrectionApplyStatusV1::Backpressure);
  prepared.effective_lots_=effective;
  prepared.next_position_lots_=next_position;
  prepared.status_=CorrectionApplyStatusV1::Ready;
  return prepared;
}

CorrectionApplyStatusV1 PreallocatedRiskOmsV1::apply_correction(
    const PreparedCorrectionV1& prepared) noexcept {
  if (!on_owner()) return CorrectionApplyStatusV1::WrongThread;
  if (prepared.owner_!=this || prepared.generation_!=generation_)
    return CorrectionApplyStatusV1::StalePrepared;
  if (prepared.status_!=CorrectionApplyStatusV1::Ready)
    return prepared.status_;
  auto& execution=executions_[prepared.execution_slot_];
  auto& limit=limits_[prepared.limit_slot_];
  auto& hold=holds_[prepared.hold_slot_];
  auto& view=orders_[prepared.order_slot_].view;
  auto& position=positions_[prepared.position_slot_];
  const auto previous=execution.effective_lots;
  const auto effective=prepared.effective_lots_;
  if (effective>previous) {
    const auto increase=effective-previous;
    limit.reserved-=increase;
    hold.view.lots-=prepared.consume_active_;
    hold.view.cancelled_lots-=prepared.consume_cancelled_;
    view.external-=prepared.consume_active_;
    view.cancelled-=prepared.consume_cancelled_;
    view.executed+=increase;
  } else if (effective<previous) {
    const auto restore=prepared.restore_lots_;
    limit.reserved+=restore;
    view.executed-=restore;
    if (hold.view.cancel_confirmed) {
      hold.view.cancelled_lots+=restore;
      view.cancelled+=restore;
    } else {
      hold.view.lots+=restore;
      view.external+=restore;
    }
  }
  position.lots=prepared.next_position_lots_;
  execution.effective_lots=effective;
  execution.correction=prepared.correction_;
  unbound_correction_applied_=true;
  ++generation_;
  return CorrectionApplyStatusV1::Applied;
}

CancelRequestStatusV1 PreallocatedRiskOmsV1::begin_external_cancel(
    std::uint64_t tenant,std::uint64_t reservation,
    std::uint64_t cancel_request_id) noexcept {
  if (!on_owner()) return CancelRequestStatusV1::WrongThread;
  if (!tenant || !reservation || !cancel_request_id)
    return CancelRequestStatusV1::Invalid;
  for (auto& slot:holds_) {
    if (slot.used && slot.tenant==tenant &&
        slot.reservation!=reservation &&
        slot.view.cancel_request_id==cancel_request_id)
      return CancelRequestStatusV1::Conflict;
    if (!slot.used || slot.tenant!=tenant ||
        slot.reservation!=reservation) continue;
    if (slot.view.cancel_confirmed || slot.cancel_fact)
      return CancelRequestStatusV1::AlreadyFinal;
    if (slot.view.cancel_pending)
      return slot.view.cancel_request_id==cancel_request_id
          ? CancelRequestStatusV1::Replay : CancelRequestStatusV1::Conflict;
    if (!slot.view.lots) return CancelRequestStatusV1::AlreadyFinal;
    if (generation_==std::numeric_limits<std::uint64_t>::max())
      return CancelRequestStatusV1::Backpressure;
    if (slot.view.route!=oms::Route::External)
      return CancelRequestStatusV1::AlreadyFinal;
    slot.view.cancel_pending=true;
    slot.view.cancel_request_id=cancel_request_id;
    ++generation_;
    return CancelRequestStatusV1::Accepted;
  }
  return CancelRequestStatusV1::MissingReservation;
}

CancelApplyStatusV1 PreallocatedRiskOmsV1::apply_external_cancel(
    const contracts::ExternalCancelConfirmedV1& fact) noexcept {
  if (!on_owner()) return CancelApplyStatusV1::WrongThread;
  if (!fact.valid()) return CancelApplyStatusV1::Invalid;
  HoldSlot* selected=nullptr;
  std::size_t order_slot=0;
  for (auto& slot:holds_)
    if (slot.used) {
      if (slot.cancel_fact) {
        const auto& prior=*slot.cancel_fact;
        const bool same_ack=prior.envelope.tenant_id==
                fact.envelope.tenant_id && prior.venue_id==fact.venue_id &&
            prior.venue_session_id==fact.venue_session_id &&
            prior.cancel_ack_id==fact.cancel_ack_id;
        const bool same_event=runtime::identity_of(prior.envelope)==
                              runtime::identity_of(fact.envelope);
        if (same_ack || same_event)
          return prior==fact ? CancelApplyStatusV1::Replay :
                               CancelApplyStatusV1::Conflict;
      }
      if (slot.tenant==fact.envelope.tenant_id &&
          slot.reservation==fact.reservation_id)
        selected=&slot;
    }
  if (!selected) return CancelApplyStatusV1::MissingReservation;
  if (!selected->view.cancel_pending)
    return CancelApplyStatusV1::NotPending;
  bool order_found=false;
  for (std::size_t i=0;i<orders_.size();++i)
    if (orders_[i].used &&
        orders_[i].view.order.tenant==fact.envelope.tenant_id &&
        orders_[i].view.order.id==fact.order_id) {
      order_slot=i;
      order_found=true;
      break;
    }
  if (!order_found) return CancelApplyStatusV1::Conflict;
  const auto& order=orders_[order_slot].view.order;
  if (selected->view.route!=oms::Route::External ||
      selected->view.order!=fact.order_id ||
      selected->view.revision!=fact.order_revision ||
      selected->view.cancel_request_id!=fact.cancel_request_id ||
      order.account!=fact.account_id || order.venue!=fact.venue_id ||
      order.instrument!=fact.instrument_id || order.side!=fact.side)
    return CancelApplyStatusV1::Conflict;
  auto& view=orders_[order_slot].view;
  const auto lots=selected->view.lots;
  if (lots!=fact.cancelled_lots) return CancelApplyStatusV1::StaleResidual;
  if (generation_==std::numeric_limits<std::uint64_t>::max() ||
      view.external<lots ||
      lots>std::numeric_limits<std::uint64_t>::max()-view.cancelled)
    return CancelApplyStatusV1::Backpressure;
  view.external-=lots;
  view.cancelled+=lots;
  selected->view.cancelled_lots=lots;
  selected->view.lots=0;
  selected->view.cancel_pending=false;
  selected->view.cancel_confirmed=true;
  selected->cancel_fact=fact;
  ++generation_;
  return CancelApplyStatusV1::Applied;
}

CancelApplyStatusV1 PreallocatedRiskOmsV1::apply_external_cancel_credential(
    const contracts::ExternalCancelConfirmedV1& fact) noexcept {
  if (!on_owner()) return CancelApplyStatusV1::WrongThread;
  if (!fact.valid()) return CancelApplyStatusV1::Invalid;
  HoldSlot* selected=nullptr;
  for (auto& slot:holds_) {
    if (!slot.used) continue;
    if (slot.cancel_fact) {
      const auto& prior=*slot.cancel_fact;
      const bool same_ack=prior.envelope.tenant_id==
              fact.envelope.tenant_id && prior.venue_id==fact.venue_id &&
          prior.venue_session_id==fact.venue_session_id &&
          prior.cancel_ack_id==fact.cancel_ack_id;
      const bool same_event=runtime::identity_of(prior.envelope)==
                            runtime::identity_of(fact.envelope);
      if (same_ack || same_event)
        return prior==fact ? CancelApplyStatusV1::Replay :
                             CancelApplyStatusV1::Conflict;
    }
    if (slot.tenant==fact.envelope.tenant_id &&
        slot.reservation==fact.reservation_id)
      selected=&slot;
  }
  if (!selected) return CancelApplyStatusV1::MissingReservation;
  if (selected->view.cancel_pending)
    return apply_external_cancel(fact);
  if (selected->view.cancel_confirmed || selected->cancel_fact)
    return apply_external_cancel(fact);
  std::size_t order_slot=orders_.size();
  for (std::size_t i=0;i<orders_.size();++i)
    if (orders_[i].used &&
        orders_[i].view.order.tenant==fact.envelope.tenant_id &&
        orders_[i].view.order.id==fact.order_id) {
      order_slot=i;
      break;
    }
  if (order_slot==orders_.size()) return CancelApplyStatusV1::Conflict;
  const auto& order=orders_[order_slot].view.order;
  auto& view=orders_[order_slot].view;
  if (selected->view.route!=oms::Route::External ||
      selected->view.order!=fact.order_id ||
      selected->view.revision!=fact.order_revision ||
      order.account!=fact.account_id || order.venue!=fact.venue_id ||
      order.instrument!=fact.instrument_id || order.side!=fact.side)
    return CancelApplyStatusV1::Conflict;
  if (selected->view.lots!=fact.cancelled_lots)
    return CancelApplyStatusV1::StaleResidual;
  if (view.external<fact.cancelled_lots ||
      fact.cancelled_lots>
          std::numeric_limits<std::uint64_t>::max()-view.cancelled ||
      generation_>std::numeric_limits<std::uint64_t>::max()-2)
    return CancelApplyStatusV1::Backpressure;
  const auto request=begin_external_cancel(
      fact.envelope.tenant_id,fact.reservation_id,fact.cancel_request_id);
  if (request!=CancelRequestStatusV1::Accepted &&
      request!=CancelRequestStatusV1::Replay)
    return request==CancelRequestStatusV1::Backpressure ?
        CancelApplyStatusV1::Backpressure :
        request==CancelRequestStatusV1::MissingReservation ?
            CancelApplyStatusV1::MissingReservation :
            request==CancelRequestStatusV1::WrongThread ?
                CancelApplyStatusV1::WrongThread :
                request==CancelRequestStatusV1::Invalid ?
                    CancelApplyStatusV1::Invalid :
                    CancelApplyStatusV1::Conflict;
  return apply_external_cancel(fact);
}

std::optional<std::uint64_t> PreallocatedRiskOmsV1::reserved_lots(
    risk::QuantityRiskScopeV1 scope) const noexcept {
  if (!valid_ || !on_owner()) return std::nullopt;
  for (const auto& entry:limits_)
    if (entry.used && entry.scope==scope) return entry.reserved;
  return std::nullopt;
}

std::optional<oms::View> PreallocatedRiskOmsV1::order_view(
    std::uint64_t tenant,std::uint64_t order) const noexcept {
  if (!valid_ || !on_owner()) return std::nullopt;
  for (const auto& entry:orders_)
    if (entry.used && entry.view.order.tenant==tenant &&
        entry.view.order.id==order) return entry.view;
  return std::nullopt;
}

std::optional<oms::ReservationView> PreallocatedRiskOmsV1::hold_view(
    std::uint64_t tenant,std::uint64_t reservation) const noexcept {
  if (!valid_ || !on_owner()) return std::nullopt;
  for (const auto& entry:holds_)
    if (entry.used && entry.tenant==tenant &&
        entry.reservation==reservation) return entry.view;
  return std::nullopt;
}

std::optional<std::int64_t> PreallocatedRiskOmsV1::position_lots(
    std::uint64_t tenant,std::uint64_t account,
    std::uint64_t instrument) const noexcept {
  if (!valid_ || !on_owner()) return std::nullopt;
  for (const auto& entry:positions_)
    if (entry.used && entry.tenant==tenant && entry.account==account &&
        entry.instrument==instrument) return entry.lots;
  return 0;
}

bool PreallocatedRiskOmsV1::has_position_record(
    std::uint64_t tenant,std::uint64_t account,
    std::uint64_t instrument) const noexcept {
  if (!valid_ || !on_owner()) return false;
  for (const auto& entry:positions_)
    if (entry.used && entry.tenant==tenant && entry.account==account &&
        entry.instrument==instrument) return true;
  return false;
}

} // namespace gtrader::trading_sim
