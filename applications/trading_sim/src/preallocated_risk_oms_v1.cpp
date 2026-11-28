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
    std::size_t receipt_capacity,std::uint64_t first_token)
    :next_token_(first_token),first_token_(first_token),
     valid_(first_token && capacity_ok(limit_capacity) &&
            capacity_ok(order_capacity) &&
            capacity_ok(admission_capacity) && capacity_ok(hold_capacity) &&
            capacity_ok(receipt_capacity)) {
  if (!valid_) return;
  limits_.resize(limit_capacity);
  orders_.resize(order_capacity);
  admissions_.resize(admission_capacity);
  holds_.resize(hold_capacity);
  receipts_.resize(receipt_capacity);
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

PreparedRiskOmsV1 PreallocatedRiskOmsV1::prepare(
    const RiskOmsCommandV1& command) const noexcept {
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
        prepared.command_.reservation_id,hold,true};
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

std::optional<std::uint64_t> PreallocatedRiskOmsV1::reserved_lots(
    risk::QuantityRiskScopeV1 scope) const noexcept {
  if (!on_owner()) return std::nullopt;
  for (const auto& entry:limits_)
    if (entry.used && entry.scope==scope) return entry.reserved;
  return std::nullopt;
}

std::optional<oms::View> PreallocatedRiskOmsV1::order_view(
    std::uint64_t tenant,std::uint64_t order) const noexcept {
  if (!on_owner()) return std::nullopt;
  for (const auto& entry:orders_)
    if (entry.used && entry.view.order.tenant==tenant &&
        entry.view.order.id==order) return entry.view;
  return std::nullopt;
}

std::optional<oms::ReservationView> PreallocatedRiskOmsV1::hold_view(
    std::uint64_t tenant,std::uint64_t reservation) const noexcept {
  if (!on_owner()) return std::nullopt;
  for (const auto& entry:holds_)
    if (entry.used && entry.tenant==tenant &&
        entry.reservation==reservation) return entry.view;
  return std::nullopt;
}

} // namespace gtrader::trading_sim
