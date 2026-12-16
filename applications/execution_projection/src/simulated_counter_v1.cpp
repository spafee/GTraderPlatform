#include "memory_gateway_v1.hpp"
#include <gtrader/execution_projection/simulated_counter_v1.hpp>

#include <gtrader/contracts/market_reference_v1.hpp>

#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <algorithm>
#include <new>

namespace gtrader::execution_projection {
namespace {
using Kind=MemoryRouteKindV1;
using Fact=MemoryRouteFactV1;
using Side=contracts::Side;
} // namespace

SimulatedCounterV1::SimulatedCounterV1(MemoryScopeV1 scope,std::uint64_t max_lots,
    std::size_t max_orders,std::size_t max_facts)
    :scope_(scope),max_lots_(max_lots) {
  // Use the existing calendar date check only. The scope supplies no calendar version.
  if (!scope.tenant_id || !scope.account_id || !scope.venue_id || !scope.instrument_id ||
      !scope.venue_session_id || !scope.producer_id || !scope.partition_key || !scope.epoch ||
      !scope.book_id || !scope.feed_id || !scope.feed_partition || !scope.feed_epoch ||
      scope.trading_day>UINT32_MAX ||
      !contracts::TradingDayV1{1,1,static_cast<std::uint32_t>(scope.trading_day)}.valid() ||
      !max_lots || !max_orders || !max_facts ||
      max_orders>orders_.max_size() || max_facts>std::vector<Fact>{}.max_size()) return;
  orders_.resize(max_orders);
  storage_=std::make_shared<std::vector<Fact>>(max_facts);
  facts_=*storage_;
  events_=runtime::FixedIndexV1<2>(max_facts);
  executions_=runtime::FixedIndexV1<1>(max_facts);
  for (auto* index:{&plans_,&intents_,&order_ids_,&reservations_,&tokens_,&quotes_})
    *index=runtime::FixedIndexV1<1>(max_orders);
  state_.store(State::Open);
}

bool SimulatedCounterV1::record(const MemoryScopeV1& source,const Fact& fact) noexcept {
  runtime::HotPathIoScopeV1 hot;
  if (source!=scope_) return false;
  auto expected=State::Open;
  if (!state_.compare_exchange_strong(expected,State::Busy)) return false;
  bool recorded=false;
  if (!gateway_) {
    recorded=append(fact);
  } else if (gateway_->on_receiver() && fact.event_id!=gateway_->initial_event &&
             fact.source_sequence>=2 && fact.source_sequence-2<gateway_->report_slots.size()) {
    // Only the bound receiver may emit reports. Do not let a new report
    // overtake an already offered request in the exact sidecar history.
    using Turn=MemoryGatewayV1::Turn;
    auto& link=*gateway_;
    auto idle=Turn::Idle;
    // Retirement stops new outbound requests, not final reports. The venue
    // state above still serializes recording against closing the account cut.
    const bool active=link.turn.compare_exchange_strong(idle,Turn::Reporting);
    // A late report and the next cold handoff compete for one turn.
    if (active || (idle==Turn::Retired &&
                   link.turn.compare_exchange_strong(idle,Turn::FinalReport))) {
      if (link.requests.front().status==runtime::QueueStatusV1::Empty) {
        const auto previous=last_source_;
        recorded=append(fact);
        if (!recorded && link.query_bound && !link.conflict) link.conflict=fact;
        if (recorded && last_source_!=previous) {
          link.report_slots[last_source_-2]=fact_count_-1;
          link.published.store(last_source_-1,std::memory_order_release);
        }
      }
      link.turn.store(active ? Turn::Idle : Turn::Retired);
    }
  }
  state_.store(State::Open);
  return recorded;
}

bool SimulatedCounterV1::append(const Fact& fact) noexcept {
  // Local commands and external reports have distinct producer namespaces.
  // A retry must match the original fact even after later reports or a full log.
  const runtime::FixedIndexV1<2>::Key event{fact.source_sequence!=0,fact.event_id};
  if (const auto prior=events_.find(event)) return facts_[*prior]==fact;
  if ((fact.execution_id && executions_.find({fact.execution_id})) ||
      fact_count_==facts_.size() ||
      !valid_memory_route_fact_v1(fact,scope_,0,last_source_+1)) return false;
  const auto& plan=fact.plan;
  if (fact.kind==Kind::Submit) {
    if (order_count_==orders_.size() || plan.lots>max_lots_-reserved_) return false;
    // Validate every identity first. Each index owns one entry per order
    // and has exactly the capacity of orders_, so no insert can evict a key.
    if (plans_.find({plan.plan_id}) || intents_.find({plan.intent_id}) ||
        order_ids_.find({plan.order_id}) || reservations_.find({plan.reservation_id}) ||
        tokens_.find({plan.risk_token}) || quotes_.find({fact.quote_sequence})) return false;
    if (!plans_.insert({plan.plan_id},order_count_) ||
        !intents_.insert({plan.intent_id},order_count_) ||
        !order_ids_.insert({plan.order_id},order_count_) ||
        !reservations_.insert({plan.reservation_id},order_count_) ||
        !tokens_.insert({plan.risk_token},order_count_) ||
        !quotes_.insert({fact.quote_sequence},order_count_)) return false;
    orders_[order_count_++].submit=fact;
    reserved_+=plan.lots;
  } else {
    const auto i=plans_.find({plan.plan_id});
    if (!i || orders_[*i].submit.plan!=plan ||
        orders_[*i].submit.quote_sequence!=fact.quote_sequence ||
        !apply_report(orders_[*i],fact)) return false;
  }
  if (!events_.insert(event,fact_count_) ||
      (fact.execution_id && !executions_.insert({fact.execution_id},fact_count_))) return false;
  if (fact.source_sequence) last_source_=fact.source_sequence;
  facts_[fact_count_++]=fact;
  return true;
}

bool SimulatedCounterV1::apply_report(CounterOrderV1& order,const Fact& fact) noexcept {
  const auto left=fact.plan.lots-order.filled;
  if (order.rejected || !left || (order.cancelled && fact.kind!=Kind::Fill)) return false;
  switch (fact.kind) {
    case Kind::Accepted:
      if (order.accepted) return false;
      order.accepted=true;
      return true;
    case Kind::Rejected:
      if (order.accepted || order.filled) return false;
      order.rejected=true;
      reserved_-=left;
      return true;
    case Kind::CancelRequest:
      if (order.cancel_request_id) return false;
      order.cancel_request_id=fact.cancel_request_id;
      return true;
    case Kind::Cancelled:
      if (!order.cancel_request_id || order.cancel_request_id!=fact.cancel_request_id ||
          fact.lots!=left) return false;
      order.cancelled=true;
      reserved_-=left;
      return true;
    case Kind::Fill: {
      if (fact.lots>left || fact.lots>static_cast<std::uint64_t>(INT64_MAX)) return false;
      if (order.cancelled && gateway_ && gateway_->recovered_facts) {
        // Recovery accepts only confirmed cancellations. A cancellation
        // issued later on the same working order still permits late fills.
        const auto cancel=events_.find({0,order.cancel_request_id});
        if (!cancel || *cancel<gateway_->recovered_facts) return false;
      }
      const auto quantity=static_cast<std::int64_t>(fact.lots);
      if (fact.plan.side==Side::Buy) {
        if (position_>INT64_MAX-quantity) return false;
        position_+=quantity;
      } else {
        if (position_<INT64_MIN+quantity) return false;
        position_-=quantity;
      }
      order.filled+=fact.lots;
      if (!order.cancelled) reserved_-=fact.lots;
      return true;
    }
    default: return false;
  }
}

SimulatedCounterV1::State SimulatedCounterV1::compare_cut(CounterCoverageV1 coverage,
    std::span<const CounterOrderQueryV1> query) const noexcept {
  using Status=CounterOrderStatusV1;
  if (coverage.orders!=order_count_ || coverage.facts!=fact_count_ ||
      coverage.last_source!=last_source_ || query.size()!=order_count_ ||
      order_count_<required_orders_ || fact_count_<required_facts_ ||
      last_source_<required_source_) return State::Open;
  for (const auto& order:orders()) {
    if (order.rejected || order.cancelled || order.filled==order.submit.lots) continue;
    if (order.cancel_request_id || (!order.accepted && !order.filled)) return State::Open;
  }
  if (coverage.position!=position_) return State::Disputed;

  // Cold only. Keep caller order unchanged. Sorted input needs no scratch.
  std::vector<CounterOrderQueryV1> sorted;
  constexpr auto key=&CounterOrderQueryV1::order_ref;
  if (!std::ranges::is_sorted(query,{},key)) {
    if (query.size()>sorted.max_size()) return State::Open;
    try {
      sorted.assign(query.begin(),query.end());
    } catch (const std::bad_alloc&) {
      return State::Open;
    }
    std::ranges::sort(sorted,{},key);
    query=sorted;
  }
  std::uint64_t working=0;
  for (const auto& order:orders()) {
    const auto& plan=order.submit.plan;
    const auto remaining=plan.lots-order.filled;
    const auto status=order.rejected ? Status::Rejected : !remaining ? Status::Filled :
                      order.cancelled ? Status::Cancelled : Status::Working;
    // Unique scoped order IDs and equal cardinality imply a bijection.
    // Cumulative quantities are checks, never incremental fills.
    const CounterOrderQueryV1 expected{plan.order_id,plan.side,plan.limit_price_ticks,
        plan.lots,order.filled,status==Status::Working ? remaining : 0,status};
    const auto row=std::ranges::lower_bound(query,plan.order_id,{},key);
    if (row==query.end() || *row!=expected || row->working>max_lots_-working)
      return State::Disputed;
    working+=row->working;
  }
  return working==reserved_ ? State::Fenced : State::Disputed;
}

bool SimulatedCounterV1::fence_and_close(CounterCoverageV1 coverage,
    std::span<const CounterOrderQueryV1> query) noexcept {
  const CounterQueryScopeV1 scope{scope_.tenant_id,scope_.account_id,
      scope_.venue_id,scope_.instrument_id,scope_.trading_day,scope_.venue_session_id,
      scope_.producer_id,scope_.partition_key,scope_.epoch};
  if (runtime::HotPathIoScopeV1::active() || coverage.scope!=scope) return false;
  auto expected=State::Open;
  if (state_.compare_exchange_strong(expected,State::Busy)) {
    if (gateway_ && gateway_->query_bound) {
      // A query projection contains synthetic events. It cannot become an
      // independent private stream or grant an alternative recovery claim.
      // Still preserve contradictory evidence presented before replacement.
      using Turn=MemoryGatewayV1::Turn;
      auto retired=Turn::Retired;
      if (gateway_->turn.compare_exchange_strong(retired,Turn::FinalReport)) {
        if (coverage.orders>order_count_ || coverage.facts>fact_count_ ||
            coverage.last_source>last_source_ || compare_cut(coverage,query)==State::Disputed)
          gateway_->disputed.store(true);
        gateway_->turn.store(Turn::Retired);
      }
      state_.store(State::Open);
      return false;
    }
    required_orders_=std::max(required_orders_,coverage.orders);
    required_facts_=std::max(required_facts_,coverage.facts);
    required_source_=std::max(required_source_,coverage.last_source);
    const auto result=gateway_ && (gateway_->turn.load()!=MemoryGatewayV1::Turn::Retired ||
                                   gateway_->conflict)
        ? State::Open : compare_cut(coverage,query);
    state_.store(result);
    return result==State::Fenced;
  }
  if (expected!=State::Fenced && expected!=State::Claimed) return false;
  // A conflicting cut and a takeover compete for the same single claim.
  // Evidence learned after takeover cannot revoke an already running owner.
  const auto result=compare_cut(coverage,query);
  if (result==State::Disputed || coverage.orders>order_count_ ||
      coverage.facts>fact_count_ || coverage.last_source>last_source_) dispute();
  return result==State::Fenced && !disputed();
}

bool SimulatedCounterV1::fenced() const noexcept {
  const auto state=state_.load();
  return state==State::Fenced || state==State::Claimed || state==State::Disputed;
}

bool SimulatedCounterV1::claim_recovery() noexcept {
  auto expected=State::Fenced;
  return state_.compare_exchange_strong(expected,State::Claimed);
}

} // namespace gtrader::execution_projection
