#include <gtrader/trading_sim/preallocated_risk_oms_v1.hpp>

#include <limits>
#include <string_view>
#include <tuple>

namespace gtrader::trading_sim {
namespace {
// Allocation is cold and process-local. Reconstructing a state at the
// same address must never revalidate an earlier prepared slot selection.
std::uint64_t next_instance() noexcept {
  static std::atomic<std::uint64_t> last{};
  auto id=last.load(std::memory_order_relaxed);
  while (id!=UINT64_MAX) {
    if (last.compare_exchange_weak(id,id+1,std::memory_order_relaxed)) return id+1;
  }
  return 0;
}

bool capacity_ok(std::size_t capacity,std::size_t replay=0,std::size_t live=65536) noexcept {
  return replay<=SIZE_MAX-live && capacity>=1 && capacity<=live+replay;
}
runtime::FixedIndexV1<3>::Key scope_key(risk::QuantityRiskScopeV1 scope) noexcept {
  return {scope.tenant_id,scope.account_id,scope.instrument_id};
}
runtime::FixedIndexV1<4>::Key event_key(const runtime::EventEnvelopeV1& event) noexcept {
  return {event.tenant_id,event.producer_id,event.partition_key,event.event_id};
}
runtime::FixedIndexV1<4>::Key execution_key(const execution::TradeReportV1& report) noexcept {
  return {report.envelope.tenant_id,report.venue_id,report.venue_session_id,report.execution_id};
}
runtime::FixedIndexV1<4>::Key correction_key(const execution::ExecutionCorrectionV2& event) noexcept {
  return {event.tenant_id,event.venue_id,event.target.venue_session_id,event.correction_id};
}
runtime::FixedIndexV1<5>::Key source_key(const execution::SourceEventKeyV2& source) noexcept {
  return {source.tenant_id,source.producer_id,source.partition_key,source.epoch,source.event_id};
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
bool matches_admission(const contracts::ExecutionIntentV1& intent,
                       const execution::TradeReportV1& report) noexcept {
  return intent.tenant_id==report.envelope.tenant_id &&
      intent.account_id==report.account_id && intent.venue_id==report.venue_id &&
      intent.instrument_id==report.instrument_id && intent.side==report.side &&
      contracts::within_positive_limit_v1(intent.side,intent.limit_price_ticks,report.price_ticks);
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
    :PreallocatedRiskOmsV1(ReplayCapacity{0},limit_capacity,order_capacity,admission_capacity,
        hold_capacity,receipt_capacity,first_token,execution_capacity,position_capacity) {}

PreallocatedRiskOmsV1::PreallocatedRiskOmsV1(
    ReplayCapacity replay,std::size_t limit_capacity,std::size_t order_capacity,
    std::size_t admission_capacity,std::size_t hold_capacity,
    std::size_t receipt_capacity,std::uint64_t first_token,
    std::size_t execution_capacity,std::size_t position_capacity)
    :admission_capacity_(admission_capacity),instance_(next_instance()),
     next_token_(first_token),first_token_(first_token),
     valid_(instance_ && first_token && capacity_ok(limit_capacity) &&
            capacity_ok(order_capacity,replay.lots,replay.orders) &&
            capacity_ok(admission_capacity,replay.lots,replay.orders) && capacity_ok(hold_capacity,replay.lots,replay.orders) &&
            capacity_ok(receipt_capacity,replay.lots,replay.orders) &&
            ((!execution_capacity && !position_capacity) ||
             (capacity_ok(execution_capacity,replay.lots,replay.executions) &&
              capacity_ok(position_capacity)))) {
  if (!valid_) return;
  limits_.resize(limit_capacity);
  orders_.resize(order_capacity);
  holds_.resize(hold_capacity);
  receipts_.resize(receipt_capacity);
  executions_.resize(execution_capacity);
  positions_.resize(position_capacity);
  limit_index_=runtime::FixedIndexV1<3>(limit_capacity);
  position_index_=runtime::FixedIndexV1<3>(position_capacity);
  order_index_=runtime::FixedIndexV1<2>(order_capacity);
  hold_index_=runtime::FixedIndexV1<2>(hold_capacity);
  risk_command_index_=runtime::FixedIndexV1<2>(receipt_capacity);
  oms_command_index_=runtime::FixedIndexV1<2>(receipt_capacity);
  intent_index_=runtime::FixedIndexV1<2>(receipt_capacity);
  cancel_request_index_=runtime::FixedIndexV1<2>(hold_capacity);
  cancel_ack_index_=runtime::FixedIndexV1<4>(hold_capacity);
  cancel_event_index_=runtime::FixedIndexV1<4>(hold_capacity);
  execution_index_=runtime::FixedIndexV1<4>(execution_capacity);
  trade_event_index_=runtime::FixedIndexV1<4>(execution_capacity);
  correction_index_=runtime::FixedIndexV1<4>(execution_capacity);
  correction_source_index_=runtime::FixedIndexV1<5>(execution_capacity);
}

bool PreallocatedRiskOmsV1::on_owner() const noexcept {
  return valid_ && sealed_ && owner_==std::this_thread::get_id();
}

bool PreallocatedRiskOmsV1::preload_limit(
    risk::QuantityRiskScopeV1 scope,std::uint64_t maximum) noexcept {
  if (!valid_ || sealed_ || !scope.tenant_id || !scope.account_id ||
      !scope.instrument_id || !maximum) return false;
  const auto slot=limit_index_.size();
  if (!limit_index_.insert(scope_key(scope),slot)) return false;
  limits_[slot]={scope,maximum,0,true};
  return true;
}

bool PreallocatedRiskOmsV1::preload_order(
    const oms::Order& order) noexcept {
  if (!valid_ || sealed_ || !order.tenant || !order.id ||
      !order.revision || !order.account || !order.venue ||
      !order.instrument || !order.lots ||
      (order.side!=contracts::Side::Buy &&
       order.side!=contracts::Side::Sell)) return false;
  const auto slot=order_index_.size();
  if (!order_index_.insert({order.tenant,order.id},slot)) return false;
  orders_[slot]={oms::View{order},true};
  return true;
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
  hash_u64(hash,admission_capacity_);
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
  const auto slot=risk_command_index_.find({command.intent.tenant_id,command.risk_command_id});
  if (!slot || !same_command(receipts_[*slot].command,command)) return std::nullopt;
  return receipts_[*slot].result;
}

PreparedRiskOmsV1 PreallocatedRiskOmsV1::prepare_impl(
    const RiskOmsCommandV1& command,bool causal) const noexcept {
  PreparedRiskOmsV1 result;
  result.command_=command;
  auto reject=[&](RiskOmsStatusV1 status) noexcept {
    result.result_.status=status;
    return result;
  };
  if (!valid_ || !sealed_) return reject(RiskOmsStatusV1::Unsealed);
  if (!on_owner()) return reject(RiskOmsStatusV1::WrongThread);
  result.origin_=preparation_origin();
  if (!command.intent.tenant_id || !command.risk_command_id ||
      !command.oms_command_id) return reject(RiskOmsStatusV1::Invalid);
  const auto tenant=command.intent.tenant_id;
  const auto risk_slot=risk_command_index_.find({tenant,command.risk_command_id});
  const auto oms_slot=oms_command_index_.find({tenant,command.oms_command_id});
  if (risk_slot || oms_slot) {
    if (!risk_slot || risk_slot!=oms_slot ||
        !same_command(receipts_[*risk_slot].command,command))
      return reject(RiskOmsStatusV1::IdempotencyConflict);
    result.result_=receipts_[*risk_slot].result;
    if (result.result_.status==RiskOmsStatusV1::Applied)
      result.result_.status=RiskOmsStatusV1::Replay;
    return result;
  }
  if (command.intent.intent_id && intent_index_.find({tenant,command.intent.intent_id}))
    return reject(RiskOmsStatusV1::IdempotencyConflict);
  if ((causal && !causal_transition_frozen_) ||
      causal != static_cast<bool>(
          route_claim_state_.load(std::memory_order_acquire)&kRouteFrozen))
    return reject(RiskOmsStatusV1::CausalCutRequired);
  if (generation_==std::numeric_limits<std::uint64_t>::max())
    return reject(RiskOmsStatusV1::Backpressure);
  result.receipt_slot_=risk_command_index_.size();
  if (result.receipt_slot_>=receipts_.size()) return reject(RiskOmsStatusV1::Backpressure);
  result.recordable_=true;
  if (!valid_intent(command.intent) || !command.order_id ||
      !command.order_revision || !command.reservation_id)
    return reject(RiskOmsStatusV1::Invalid);
  const auto& intent=command.intent;
  const risk::QuantityRiskScopeV1 scope{
      intent.tenant_id,intent.account_id,intent.instrument_id};
  const auto limit_slot=limit_index_.find(scope_key(scope));
  if (!limit_slot) return reject(RiskOmsStatusV1::MissingLimit);
  const auto order_slot=order_index_.find({tenant,command.order_id});
  if (!order_slot) return reject(RiskOmsStatusV1::MissingOrder);
  result.limit_slot_=*limit_slot;
  result.order_slot_=*order_slot;
  const auto& order=orders_[result.order_slot_].view.order;
  if (order.revision!=command.order_revision)
    return reject(RiskOmsStatusV1::StaleRevision);
  if (order.account!=intent.account_id || order.venue!=intent.venue_id ||
      order.instrument!=intent.instrument_id || order.side!=intent.side)
    return reject(RiskOmsStatusV1::ScopeMismatch);
  if (hold_index_.find({tenant,command.reservation_id}))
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
  result.hold_slot_=hold_index_.size();
  if (result.hold_slot_>=admission_capacity_ || result.hold_slot_>=holds_.size()) {
    result.recordable_=false;
    return reject(RiskOmsStatusV1::Backpressure);
  }
  result.prospective_token_=next_token_;
  return reject(RiskOmsStatusV1::Ready);
}

RiskOmsResultV1 PreallocatedRiskOmsV1::apply(
    const PreparedRiskOmsV1& prepared) noexcept {
  if (!on_owner()) return {RiskOmsStatusV1::WrongThread,{},{}};
  if (prepared.origin_!=preparation_origin())
    return {RiskOmsStatusV1::StalePrepared,{},{}};
  if (!prepared.recordable_) return prepared.result_;
  // Preparation proved uniqueness and space. Generation equality makes
  // those checks valid until this owner publishes the immutable receipt.
  const auto& command=prepared.command_;
  const auto tenant=command.intent.tenant_id;
  const auto slot=prepared.receipt_slot_;
  const bool admitted=prepared.result_.status==RiskOmsStatusV1::Ready;
  if (!risk_command_index_.insert({tenant,command.risk_command_id},slot) ||
      !oms_command_index_.insert({tenant,command.oms_command_id},slot) ||
      (command.intent.intent_id && !intent_index_.insert({tenant,command.intent.intent_id},slot)) ||
      (admitted && !hold_index_.insert({tenant,command.reservation_id},prepared.hold_slot_))) {
    valid_=false;
    return {RiskOmsStatusV1::Unsealed,{},{}};
  }
  if (admitted) {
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
    holds_[prepared.hold_slot_]={
        prepared.command_.intent.tenant_id,
        prepared.command_.reservation_id,hold,std::nullopt,slot,true};
    RiskOmsResultV1 applied{RiskOmsStatusV1::Applied,admission,hold};
    receipts_[prepared.receipt_slot_]={
        prepared.command_,applied};
    ++generation_;
    return applied;
  }
  receipts_[prepared.receipt_slot_]={
      prepared.command_,prepared.result_};
  ++generation_;
  return prepared.result_;
}

// Every successful admission adds exactly one hold and consumes one token.
// Rejected commands consume receipt slots only. Holds are never recycled.
const PreallocatedRiskOmsV1::ReceiptSlot* PreallocatedRiskOmsV1::admission_receipt(
    std::uint64_t token) const noexcept {
  if (token<first_token_ || token>=next_token_) return nullptr;
  const auto& receipt=receipts_[holds_[token-first_token_].receipt_slot];
  return receipt.result.admission && receipt.result.admission->token==token ?
      &receipt : nullptr;
}

PreparedTradeV1 PreallocatedRiskOmsV1::prepare_trade(
    const BoundTradeV1& trade) const noexcept {
  PreparedTradeV1 prepared;
  prepared.trade_=trade;
  auto reject=[&](TradeApplyStatusV1 status) noexcept {
    prepared.status_=status;
    return prepared;
  };
  if (!valid_ || !sealed_ || executions_.empty())
    return reject(TradeApplyStatusV1::Unsealed);
  if (!on_owner()) return reject(TradeApplyStatusV1::WrongThread);
  prepared.origin_=preparation_origin();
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
  // A bound source has the same producer, partition and event ID as
  // the envelope. Its epoch is checked by same_trade on an identity hit.
  auto prior=execution_index_.find(execution_key(report));
  if (!prior) prior=trade_event_index_.find(event_key(report.envelope));
  if (prior)
    return reject(same_trade(executions_[*prior].trade,trade) ?
        TradeApplyStatusV1::Replay : TradeApplyStatusV1::IdempotencyConflict);
  // Venue execution IDs and cancel ACK IDs are independent. Their
  // source envelopes, however, share a single producer event namespace.
  if (cancel_event_index_.find(event_key(report.envelope)) ||
      (source_bound && correction_source_index_.find(source_key(source))))
    return reject(TradeApplyStatusV1::IdempotencyConflict);
  if (grc1_pending_) return reject(TradeApplyStatusV1::Grc1Pending);
  const auto* receipt=admission_receipt(trade.risk_token);
  if (!receipt) return reject(TradeApplyStatusV1::MissingAdmission);
  const auto& command=receipt->command;
  if (command.order_id!=report.order_id ||
      command.order_revision!=report.order_revision ||
      command.reservation_id!=trade.reservation_id)
    return reject(TradeApplyStatusV1::ScopeMismatch);
  const auto& intent=command.intent;
  if (!matches_admission(intent,report))
    return reject(TradeApplyStatusV1::ScopeMismatch);
  const runtime::FixedIndexV1<3>::Key scope{
      intent.tenant_id,intent.account_id,intent.instrument_id};
  const auto limit_slot=limit_index_.find(scope);
  const auto order_slot=order_index_.find({intent.tenant_id,report.order_id});
  const auto hold_slot=hold_index_.find({intent.tenant_id,trade.reservation_id});
  if (!limit_slot || !order_slot || !hold_slot)
    return reject(TradeApplyStatusV1::ScopeMismatch);
  prepared.limit_slot_=*limit_slot;
  prepared.order_slot_=*order_slot;
  prepared.hold_slot_=*hold_slot;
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
  const auto active=std::min(lots,hold.lots);
  const auto cancelled=lots-active;
  if (cancelled>hold.cancelled_lots || active>view.external || cancelled>view.cancelled ||
      lots>limits_[prepared.limit_slot_].reserved ||
      view.executed>order.lots || lots>order.lots-view.executed)
    return reject(TradeApplyStatusV1::Overfill);
  if (lots>static_cast<std::uint64_t>(
          std::numeric_limits<std::int64_t>::max()))
    return reject(TradeApplyStatusV1::ArithmeticOverflow);
  prepared.position_slot_=position_index_.find(scope).value_or(position_index_.size());
  if (prepared.position_slot_>=positions_.size()) return reject(TradeApplyStatusV1::Backpressure);
  const auto current=positions_[prepared.position_slot_].lots;
  const auto signed_lots=static_cast<std::int64_t>(lots);
  if ((report.side==contracts::Side::Buy &&
       current>std::numeric_limits<std::int64_t>::max()-signed_lots) ||
      (report.side==contracts::Side::Sell &&
       current<std::numeric_limits<std::int64_t>::min()+signed_lots))
    return reject(TradeApplyStatusV1::ArithmeticOverflow);
  prepared.execution_slot_=execution_index_.size();
  if (prepared.execution_slot_>=executions_.size()) return reject(TradeApplyStatusV1::Backpressure);
  if (generation_==std::numeric_limits<std::uint64_t>::max())
    return reject(TradeApplyStatusV1::Backpressure);
  return reject(TradeApplyStatusV1::Ready);
}

TradeApplyStatusV1 PreallocatedRiskOmsV1::apply_trade(
    const PreparedTradeV1& prepared) noexcept {
  if (!on_owner()) return TradeApplyStatusV1::WrongThread;
  if (prepared.origin_!=preparation_origin())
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
  auto& position=positions_[prepared.position_slot_];
  if (!execution_index_.insert(execution_key(report),prepared.execution_slot_) ||
      !trade_event_index_.insert(event_key(report.envelope),prepared.execution_slot_) ||
      (!position.used && !position_index_.insert(
          {report.envelope.tenant_id,report.account_id,report.instrument_id},prepared.position_slot_))) {
    valid_=false;
    return TradeApplyStatusV1::Unsealed;
  }
  const auto lots=report.quantity_lots;
  limits_[prepared.limit_slot_].reserved-=lots;
  auto& view=orders_[prepared.order_slot_].view;
  auto& hold=holds_[prepared.hold_slot_].view;
  const auto from_active=std::min(lots,hold.lots);
  const auto from_cancelled=lots-from_active;
  // An order may have another live hold. Debit only this reservation.
  view.external-=from_active;
  view.cancelled-=from_cancelled;
  view.executed+=lots;
  hold.lots-=from_active;
  hold.cancelled_lots-=from_cancelled;
  position.tenant=report.envelope.tenant_id;
  position.account=report.account_id;
  position.instrument=report.instrument_id;
  const auto signed_lots=static_cast<std::int64_t>(lots);
  position.lots+=report.side==contracts::Side::Buy ?
      signed_lots : -signed_lots;
  position.used=true;
  executions_[prepared.execution_slot_].trade=prepared.trade_;
  executions_[prepared.execution_slot_].effective_lots=lots;
  ++generation_;
  return TradeApplyStatusV1::Applied;
}

PreparedCorrectionV1 PreallocatedRiskOmsV1::prepare_correction(
    const execution::ExecutionCorrectionV2& correction,
    std::uint64_t expected_risk_token) const noexcept {
  return prepare_revision(correction,expected_risk_token,false);
}

bool PreallocatedRiskOmsV1::withdraw_unsent(std::uint64_t tenant,std::uint64_t reservation,
                                            std::uint64_t lots) noexcept {
  if (!on_owner() || !valid_ || !sealed_ || !lots || generation_==UINT64_MAX) return false;
  const auto slot=hold_index_.find({tenant,reservation});
  if (!slot) return false;
  auto& hold=holds_[*slot].view;
  const auto order=order_index_.find({tenant,hold.order});
  if (!order || hold.lots!=lots || hold.cancel_pending || hold.cancel_confirmed) return false;
  auto& view=orders_[*order].view;
  auto limit=limit_index_.find({tenant,view.order.account,view.order.instrument});
  if (!limit || limits_[*limit].reserved<lots || view.external<lots) return false;
  limits_[*limit].reserved-=lots;
  view.external-=lots;
  hold.lots=0;
  ++generation_;
  return true;
}

PreparedCorrectionV1 PreallocatedRiskOmsV1::prepare_revision(
    const execution::ExecutionCorrectionV2& correction,
    std::uint64_t expected_risk_token,bool ordered) const noexcept {
  PreparedCorrectionV1 prepared;
  prepared.correction_=correction;
  auto reject=[&](CorrectionApplyStatusV1 status) noexcept {
    prepared.status_=status;
    return prepared;
  };
  if (!valid_ || !sealed_) return reject(CorrectionApplyStatusV1::Invalid);
  if (!on_owner()) return reject(CorrectionApplyStatusV1::WrongThread);
  prepared.origin_=preparation_origin();
  if (!ordered && (correction.predecessor_revision!=0 || correction.revision!=1))
    return reject(CorrectionApplyStatusV1::OldRevision);
  if (!execution::ExecutionCorrectionLedgerV2::valid_event(correction))
    return reject(CorrectionApplyStatusV1::Invalid);

  const auto& target=correction.target;
  const auto selected=execution_index_.find({target.tenant_id,target.venue_id,
      target.venue_session_id,target.execution_id});
  auto prior=correction_index_.find(correction_key(correction));
  if (!prior) prior=correction_source_index_.find(source_key(correction.source_key));
  if (!ordered && !prior && selected && executions_[*selected].correction) prior=selected;
  if (prior) {
    const auto& slot=executions_[*prior];
    return reject(slot.correction->tie()==correction.tie() &&
                  (!expected_risk_token || expected_risk_token==slot.trade.risk_token) ?
        CorrectionApplyStatusV1::Replay : CorrectionApplyStatusV1::IdempotencyConflict);
  }
  const auto& source=correction.source_key;
  const auto trade=trade_event_index_.find(
      {source.tenant_id,source.producer_id,source.partition_key,source.event_id});
  if (trade && executions_[*trade].trade.source_key.tie()==source.tie())
    return reject(CorrectionApplyStatusV1::IdempotencyConflict);
  if (!selected) return reject(CorrectionApplyStatusV1::MissingExecution);
  prepared.execution_slot_=*selected;
  const auto& slot=executions_[*selected];
  if (ordered && correction.predecessor_revision!=
      (slot.correction ? slot.correction->revision : 0))
    return reject(CorrectionApplyStatusV1::OldRevision);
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

  const auto hold_slot=hold_index_.find({report.envelope.tenant_id,original.reservation_id});
  const auto order_slot=order_index_.find({report.envelope.tenant_id,report.order_id});
  if (!hold_slot || !order_slot) return reject(CorrectionApplyStatusV1::ScopeMismatch);
  prepared.hold_slot_=*hold_slot;
  prepared.order_slot_=*order_slot;
  const auto& hold=holds_[*hold_slot];
  const auto& order=orders_[*order_slot].view.order;
  if (hold.view.route!=oms::Route::External ||
      hold.view.order!=report.order_id ||
      hold.view.revision!=report.order_revision ||
      order.account!=report.account_id || order.venue!=report.venue_id ||
      order.instrument!=report.instrument_id || order.side!=report.side ||
      (!ordered && slot.effective_lots!=report.quantity_lots))
    return reject(CorrectionApplyStatusV1::ScopeMismatch);

  const auto* receipt=admission_receipt(original.risk_token);
  if (!receipt) return reject(CorrectionApplyStatusV1::ScopeMismatch);
  const auto& intent=receipt->command.intent;
  if (!matches_admission(intent,report))
    return reject(CorrectionApplyStatusV1::ScopeMismatch);

  const runtime::FixedIndexV1<3>::Key scope{
      intent.tenant_id,intent.account_id,intent.instrument_id};
  const auto limit_slot=limit_index_.find(scope);
  const auto position_slot=position_index_.find(scope);
  if (!limit_slot || !position_slot) return reject(CorrectionApplyStatusV1::ScopeMismatch);
  prepared.limit_slot_=*limit_slot;
  prepared.position_slot_=*position_slot;

  std::uint64_t effective=0;
  if (correction.kind==execution::CorrectionKindV2::Replace) {
    const auto& replacement=*correction.replacement;
    if (replacement.account_id!=report.account_id ||
        replacement.instrument_id!=report.instrument_id ||
        replacement.side!=report.side || replacement.order_id!=report.order_id ||
        replacement.order_revision!=report.order_revision ||
        !contracts::within_positive_limit_v1(intent.side,intent.limit_price_ticks,replacement.price_ticks))
      return reject(CorrectionApplyStatusV1::ScopeMismatch);
    effective=replacement.quantity_lots;
  }
  const auto previous=slot.effective_lots;
  auto& view=orders_[*order_slot].view;
  const auto& position=positions_[*position_slot];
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
    if (limits_[*limit_slot].reserved<increase)
      return reject(CorrectionApplyStatusV1::ScopeMismatch);
    if (view.executed>std::numeric_limits<std::uint64_t>::max()-increase)
      return reject(CorrectionApplyStatusV1::ArithmeticOverflow);
    prepared.consume_active_=from_active;
    prepared.consume_cancelled_=from_cancelled;
  } else if (effective<previous) {
    const auto restore=previous-effective;
    const auto& limit=limits_[*limit_slot];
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
  if (prepared.origin_!=preparation_origin())
    return CorrectionApplyStatusV1::StalePrepared;
  if (prepared.status_!=CorrectionApplyStatusV1::Ready)
    return prepared.status_;
  if (!correction_index_.insert(correction_key(prepared.correction_),prepared.execution_slot_) ||
      !correction_source_index_.insert(source_key(prepared.correction_.source_key),
                                       prepared.execution_slot_)) {
    valid_=false;
    return CorrectionApplyStatusV1::Invalid;
  }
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
  const auto selected=hold_index_.find({tenant,reservation});
  const auto prior=cancel_request_index_.find({tenant,cancel_request_id});
  if (prior && prior!=selected) return CancelRequestStatusV1::Conflict;
  if (!selected) return CancelRequestStatusV1::MissingReservation;
  auto& slot=holds_[*selected];
  if (slot.view.cancel_confirmed || slot.cancel_fact)
    return CancelRequestStatusV1::AlreadyFinal;
  if (slot.view.cancel_pending)
    return slot.view.cancel_request_id==cancel_request_id
        ? CancelRequestStatusV1::Replay : CancelRequestStatusV1::Conflict;
  if (!slot.view.lots || slot.view.route!=oms::Route::External)
    return CancelRequestStatusV1::AlreadyFinal;
  // Replays above are harmless. A fresh mutation would invalidate a
  // prepared GRC1 command before its durable ACK reaches this owner.
  if (grc1_pending_ || generation_==std::numeric_limits<std::uint64_t>::max())
    return CancelRequestStatusV1::Backpressure;
  if (!cancel_request_index_.insert({tenant,cancel_request_id},*selected))
    return CancelRequestStatusV1::Conflict;
  slot.view.cancel_pending=true;
  slot.view.cancel_request_id=cancel_request_id;
  ++generation_;
  return CancelRequestStatusV1::Accepted;
}

CancelApplyStatusV1 PreallocatedRiskOmsV1::apply_external_cancel(
    const contracts::ExternalCancelConfirmedV1& fact) noexcept {
  return apply_cancel_impl(fact,false);
}

CancelApplyStatusV1 PreallocatedRiskOmsV1::apply_external_cancel_credential(
    const contracts::ExternalCancelConfirmedV1& fact) noexcept {
  return apply_cancel_impl(fact,true);
}

CancelApplyStatusV1 PreallocatedRiskOmsV1::apply_cancel_impl(
    const contracts::ExternalCancelConfirmedV1& fact,bool credential) noexcept {
  using Status=CancelApplyStatusV1;
  if (!on_owner()) return Status::WrongThread;
  if (!fact.valid()) return Status::Invalid;
  const auto tenant=fact.envelope.tenant_id;
  const runtime::FixedIndexV1<4>::Key ack{
      tenant,fact.venue_id,fact.venue_session_id,fact.cancel_ack_id};
  const auto event=event_key(fact.envelope);
  auto prior=cancel_ack_index_.find(ack);
  if (!prior) prior=cancel_event_index_.find(event);
  if (prior) return holds_[*prior].cancel_fact==fact ? Status::Replay : Status::Conflict;
  if (trade_event_index_.find(event)) return Status::Conflict;
  const auto selected=hold_index_.find({tenant,fact.reservation_id});
  if (!selected) return Status::MissingReservation;
  auto& slot=holds_[*selected];
  auto& hold=slot.view;
  const bool create_request=!hold.cancel_pending;
  if (create_request && (!credential || hold.cancel_confirmed || slot.cancel_fact))
    return Status::NotPending;
  const auto order_slot=order_index_.find({tenant,fact.order_id});
  if (!order_slot) return Status::Conflict;
  auto& view=orders_[*order_slot].view;
  const auto& order=view.order;
  if (hold.route!=oms::Route::External || hold.order!=fact.order_id ||
      hold.revision!=fact.order_revision ||
      (!create_request && hold.cancel_request_id!=fact.cancel_request_id) ||
      order.account!=fact.account_id || order.venue!=fact.venue_id ||
      order.instrument!=fact.instrument_id || order.side!=fact.side)
    return Status::Conflict;
  const auto lots=hold.lots;
  if (lots!=fact.cancelled_lots) return Status::StaleResidual;
  if (grc1_pending_ || view.external<lots ||
      lots>std::numeric_limits<std::uint64_t>::max()-view.cancelled ||
      generation_>std::numeric_limits<std::uint64_t>::max()-(create_request ? 2 : 1))
    return Status::Backpressure;
  // Only the credential path may establish pending state, after all scope,
  // arithmetic and generation checks for both transitions have succeeded.
  if (create_request && begin_external_cancel(tenant,fact.reservation_id,
          fact.cancel_request_id)!=CancelRequestStatusV1::Accepted)
    return Status::Conflict;
  if (!cancel_ack_index_.insert(ack,*selected) || !cancel_event_index_.insert(event,*selected)) {
    valid_=false;
    return Status::Invalid;
  }
  view.external-=lots;
  view.cancelled+=lots;
  hold.cancelled_lots=lots;
  hold.lots=0;
  hold.cancel_pending=false;
  hold.cancel_confirmed=true;
  slot.cancel_fact=fact;
  ++generation_;
  return Status::Applied;
}

std::optional<std::uint64_t> PreallocatedRiskOmsV1::reserved_lots(
    risk::QuantityRiskScopeV1 scope) const noexcept {
  if (!on_owner()) return std::nullopt;
  const auto slot=limit_index_.find(scope_key(scope));
  if (!slot) return std::nullopt;
  return limits_[*slot].reserved;
}

std::optional<PreallocatedRiskOmsV1::OrderQuantities> PreallocatedRiskOmsV1::order_quantities(
    std::uint64_t tenant,std::uint64_t reservation,std::uint64_t order) const noexcept {
  if (!on_owner()) return std::nullopt;
  const auto hold_slot=hold_index_.find({tenant,reservation});
  const auto order_slot=order_index_.find({tenant,order});
  if (!hold_slot || !order_slot) return std::nullopt;
  const auto& hold=holds_[*hold_slot].view;
  if (hold.order!=order) return std::nullopt;
  return OrderQuantities{hold.lots+hold.cancelled_lots,orders_[*order_slot].view.executed};
}

std::optional<oms::View> PreallocatedRiskOmsV1::order_view(
    std::uint64_t tenant,std::uint64_t order) const noexcept {
  if (!on_owner()) return std::nullopt;
  const auto slot=order_index_.find({tenant,order});
  if (!slot) return std::nullopt;
  return orders_[*slot].view;
}

std::optional<oms::ReservationView> PreallocatedRiskOmsV1::hold_view(
    std::uint64_t tenant,std::uint64_t reservation) const noexcept {
  if (!on_owner()) return std::nullopt;
  const auto slot=hold_index_.find({tenant,reservation});
  if (!slot) return std::nullopt;
  return holds_[*slot].view;
}

std::optional<std::int64_t> PreallocatedRiskOmsV1::position_lots(
    std::uint64_t tenant,std::uint64_t account,
    std::uint64_t instrument) const noexcept {
  if (!on_owner()) return std::nullopt;
  const auto slot=position_index_.find({tenant,account,instrument});
  return slot ? positions_[*slot].lots : 0;
}

bool PreallocatedRiskOmsV1::has_position_record(
    std::uint64_t tenant,std::uint64_t account,
    std::uint64_t instrument) const noexcept {
  return on_owner() && position_index_.find({tenant,account,instrument}).has_value();
}

} // namespace gtrader::trading_sim
