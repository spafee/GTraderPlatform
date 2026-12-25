#include "counter_cash_v1.hpp"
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
    std::size_t max_orders,std::size_t max_facts,std::optional<CounterFundingV1> funding,
    std::span<const GroupIntentRangeV1> group_intents)
    :scope_(scope),funding_(funding),max_lots_(max_lots) {
  // Use the existing calendar date check only. The scope supplies no calendar version.
  if (!scope.tenant_id || !scope.account_id || !scope.venue_id || !scope.instrument_id ||
      !scope.venue_session_id || !scope.producer_id || !scope.partition_key || !scope.epoch ||
      !scope.book_id || !scope.feed_id || !scope.feed_partition || !scope.feed_epoch ||
      scope.trading_day>UINT32_MAX ||
      !contracts::TradingDayV1{1,1,static_cast<std::uint32_t>(scope.trading_day)}.valid() ||
      (funding && !funding->margin_per_lot) || !max_lots || !max_orders || !max_facts ||
      max_orders>orders_.max_size() || max_facts>std::vector<Fact>{}.max_size()) return;
  group_intents_.assign(group_intents.begin(),group_intents.end());
  std::ranges::sort(group_intents_,{},&GroupIntentRangeV1::base);
  std::uint64_t end=0;
  for (const auto& range:group_intents_) {
    if (!range.base || range.base<end || !range.max_sequence ||
        range.max_sequence>UINT64_MAX-range.base) return;
    end=range.base+range.max_sequence;
  }
  orders_.resize(max_orders);
  storage_=std::make_shared<std::vector<Fact>>(max_facts);
  facts_=*storage_;
  for (auto& index:events_) index=runtime::FixedIndexV1<1>(max_facts);
  executions_=runtime::FixedIndexV1<1>(max_facts);
  for (auto* index:{&plans_,&intents_,&order_ids_,&reservations_,&tokens_,&quotes_})
    *index=runtime::FixedIndexV1<1>(max_orders);
  state_.store(State::Open);
}

bool SimulatedCounterV1::record(const MemoryScopeV1& source,const Fact& fact) noexcept {
  return try_record(source,fact)==Record::Recorded;
}

SimulatedCounterV1::Record SimulatedCounterV1::try_record(
    const MemoryScopeV1& source,const Fact& fact) noexcept {
  runtime::HotPathIoScopeV1 hot;
  if (source!=scope_) return Record::Rejected;
  auto expected=State::Open;
  if (!state_.compare_exchange_strong(expected,State::Busy))
    return expected==State::Busy ? Record::Busy : Record::Rejected;
  const auto recorded=gateway_ && (!gateway_->on_receiver() ||
      (!fact.source_sequence && (fact.kind==MemoryRouteKindV1::Submit ||
                                 fact.kind==MemoryRouteKindV1::CancelRequest)))
      ? Record::Rejected : record_owned(fact);
  state_.store(State::Open);
  return recorded;
}

SimulatedCounterV1::Record SimulatedCounterV1::record_owned(const Fact& fact) noexcept {
  if (!gateway_) return append(fact) ? Record::Recorded : Record::Rejected;
  auto result=Record::Busy;
  if (gateway_->on_receiver() && (fact.source_sequence ||
             (fact.kind!=Kind::Submit && fact.kind!=Kind::CancelRequest))) {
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
        // A bad report header is still evidence of a conflict after recovery.
        // Local command echoes and busy deliveries never enter this section.
        const bool recorded=fact.event_id!=link.initial_event && fact.source_sequence>=2 &&
                 fact.source_sequence-2<link.report_slots.size() && append(fact);
        result=recorded ? Record::Recorded : Record::Rejected;
        if (!recorded && (link.query_bound || !link.final_cancels.empty()) && !link.conflict) {
          link.conflict=fact;
          if (!link.final_cancels.empty()) link.disputed.store(true);
        }
        if (recorded && last_source_!=previous) {
          link.report_slots[last_source_-2]=fact_count_-1;
          link.published.store(last_source_-1,std::memory_order_release);
        }
      }
      link.turn.store(active ? Turn::Idle : Turn::Retired);
    }
  }
  return result;
}

bool SimulatedCounterV1::seal_cancel(const MemoryScopeV1& scope,const CounterOrderQueryV1& row,
    std::uint64_t cancel_request,std::uint64_t through) noexcept {
  if (!gateway_ || !gateway_->on_receiver() || gateway_->query_bound || gateway_->directory ||
      scope!=scope_ || !cancel_request || !through || gateway_->disputed.load()) return false;
  auto open=State::Open;
  if (!state_.compare_exchange_strong(open,State::Busy)) return false;
  const auto seal=[&] {
    const auto index=order_ids_.find({row.order_ref});
    if (!index || *index>=gateway_->final_cancels.size() || last_source_!=through) return false;
    const auto& order=orders_[*index];
    const auto& p=order.submit.plan;
    if (!order.cancelled || order.cancel_request_id!=cancel_request ||
        row!=CounterOrderQueryV1{p.order_id,p.side,p.limit_price_ticks,p.lots,
                                  order.filled,0,CounterOrderStatusV1::Cancelled}) return false;
    auto& slot=gateway_->final_cancels[*index];
    if (slot.through.load()) return false;
    slot.plan=p.plan_id;
    slot.through.store(through,std::memory_order_release);
    return true;
  };
  const bool result=seal();
  state_.store(State::Open);
  return result;
}

bool SimulatedCounterV1::append(const Fact& fact,ReportWindow* window) noexcept {
  // Local commands and external reports have distinct producer namespaces.
  // A retry must match the original fact even after later reports or a full log.
  auto& events=events_[fact.source_sequence!=0];
  if (const auto prior=events.find({fact.event_id})) return facts_[*prior]==fact;
  if ((fact.execution_id && executions_.find({fact.execution_id})) ||
      fact_count_==facts_.size() ||
      !valid_memory_route_fact_v1(fact,scope_,0,last_source_+1)) return false;
  const auto& plan=fact.plan;
  if (fact.kind==Kind::Submit) {
    if (order_count_==orders_.size() || plan.lots>max_lots_-reserved_) return false;
    auto quote_key=fact.quote_sequence;
    if (!group_intents_.empty()) {
      if (gateway_ || plan.intent_id<=fact.quote_sequence) return false;
      const auto base=plan.intent_id-fact.quote_sequence;
      const auto range=std::ranges::lower_bound(group_intents_,base,{},&GroupIntentRangeV1::base);
      if (range==group_intents_.end() || range->base!=base ||
          fact.quote_sequence>range->max_sequence) return false;
      quote_key=plan.intent_id;
    }
    // Validate every identity first. Each index owns one entry per order
    // and has exactly the capacity of orders_, so no insert can evict a key.
    if (plans_.find({plan.plan_id}) || intents_.find({plan.intent_id}) ||
        order_ids_.find({plan.order_id}) || reservations_.find({plan.reservation_id}) ||
        tokens_.find({plan.risk_token}) || quotes_.find({quote_key})) return false;
    if (!plans_.insert({plan.plan_id},order_count_) ||
        !intents_.insert({plan.intent_id},order_count_) ||
        !order_ids_.insert({plan.order_id},order_count_) ||
        !reservations_.insert({plan.reservation_id},order_count_) ||
        !tokens_.insert({plan.risk_token},order_count_) ||
        !quotes_.insert({quote_key},order_count_)) return false;
    auto& order=orders_[order_count_++];
    order.submit=fact;
    reserved_+=plan.lots;
    if (window) window->held+=order.credits();
  } else {
    const auto i=plans_.find({plan.plan_id});
    if (!i || orders_[*i].submit.plan!=plan ||
        orders_[*i].submit.quote_sequence!=fact.quote_sequence) return false;
    auto& order=orders_[*i];
    // Exact replays already returned above. Only a confirmation at or below
    // the activated cut is final, regardless of when the cancel was sent.
    if (window && order.cancelled && window->cancelled_at[*i]<=window->through) return false;
    // A contradictory post-finality execution must never spend another
    // order's reservation. Exact replays already returned above.
    if (gateway_ && order.cancelled && *i<gateway_->final_cancels.size() &&
        gateway_->final_cancels[*i].through.load(std::memory_order_acquire)) return false;
    const auto before=window ? order.credits() : 0;
    if (!apply_report(order,fact)) return false;
    if (window) {
      window->held-=before-order.credits();
      if (fact.kind==Kind::Cancelled) {
        window->cancelled_at[*i]=fact.source_sequence;
        window->late+=fact.lots;
      } else if (order.cancelled) window->late-=fact.lots;
    }
  }
  if (!events.insert({fact.event_id},fact_count_) ||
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
        const auto cancel=events_[0].find({order.cancel_request_id});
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
    std::span<const CounterOrderQueryV1> query,const CounterAccountProofV1* proof) const noexcept {
  using Status=CounterOrderStatusV1;
  // An outstanding request can delay order reconciliation. It cannot erase
  // a contradiction in independently supplied evidence at this exact cut.
  const CounterCoverageV1 local{order_count_,fact_count_,last_source_,position_,coverage.scope};
  const auto account=compare_account(local,proof);
  if (account==State::Disputed) return account;
  if (coverage.orders!=order_count_ || coverage.facts!=fact_count_ ||
      coverage.last_source!=last_source_) return State::Open;
  const bool pending=std::ranges::any_of(orders(),[](const auto& order) {
    return !order.rejected && !order.cancelled && order.filled!=order.submit.lots &&
           (order.cancel_request_id || (!order.accepted && !order.filled));
  });
  // A private stream can still resolve a provisional order response. A
  // retired query projection must retain any conflict for its successor.
  if (pending && (!gateway_ || !gateway_->query_bound)) return State::Open;
  if (coverage.position!=position_) return State::Disputed;
  if (query.size()!=order_count_) return State::Open;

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
    auto status=order.rejected ? Status::Rejected : !remaining ? Status::Filled :
                order.cancelled ? Status::Cancelled : Status::Working;
    const auto row=std::ranges::lower_bound(query,plan.order_id,{},key);
    if (row==query.end()) return State::Disputed;
    // A query can show the outstanding cancel before the confirmation.
    // Still compare its identity and fills. Keep the local reserve intact.
    if (pending && status==Status::Working && order.cancel_request_id &&
        row->status==Status::Cancelled) status=Status::Cancelled;
    // Unique scoped order IDs and equal cardinality imply a bijection.
    // Cumulative quantities are checks, never incremental fills.
    const CounterOrderQueryV1 expected{plan.order_id,plan.side,plan.limit_price_ticks,
        plan.lots,order.filled,status==Status::Working ? remaining : 0,status};
    if (*row!=expected || row->working>max_lots_-working)
      return State::Disputed;
    working+=row->working;
  }
  if (pending) return State::Open;
  if (working!=reserved_) return State::Disputed;
  if (order_count_<required_orders_ || fact_count_<required_facts_ ||
      last_source_<required_source_) return State::Open;
  return account;
}

SimulatedCounterV1::State SimulatedCounterV1::compare_account(
    CounterCoverageV1 local,const CounterAccountProofV1* proof) const noexcept {
  if (!proof) return funding_ ? State::Open : State::Fenced;
  for (auto cut:{proof->funds_cut,proof->allocation_cut,proof->position_cut}) {
    const auto position=cut.position;
    cut.position=local.position;
    if (cut==local && position!=position_) return State::Disputed;
  }
  const bool allocated=proof->allocation_cut==local && proof->allocations.size()==order_count_;
  if (allocated) {
    for (std::size_t i=0;i<order_count_;++i) {
      const auto& submit=orders_[i].submit;
      const auto& allocation=proof->allocations[i];
      if (allocation.book_id!=scope_.book_id || allocation.quote_sequence!=submit.quote_sequence ||
          allocation.plan!=submit.plan || (funding_ && submit.plan.side!=Side::Buy))
        return State::Disputed;
    }
  }
  // Only a configured private stream knows which cash rules to apply.
  if (!funding_ || proof->funds_cut!=local) return State::Open;
  if (position_<0) return State::Disputed;
  const auto cash=detail::counter_cash(*funding_,static_cast<std::uint64_t>(position_),
                                       reserved_,detail::PendingFees::OnFillOnly);
  if (!cash || proof->balance!=cash->balance || proof->available!=cash->available ||
      proof->used_margin!=cash->used || proof->frozen_margin!=cash->frozen)
    return State::Disputed;
  return allocated && proof->position_cut==local ? State::Fenced : State::Open;
}

bool SimulatedCounterV1::fence_and_close(CounterCoverageV1 coverage,
    std::span<const CounterOrderQueryV1> query,const CounterAccountProofV1* proof) noexcept {
  const CounterQueryScopeV1 scope{scope_.tenant_id,scope_.account_id,
      scope_.venue_id,scope_.instrument_id,scope_.trading_day,scope_.venue_session_id,
      scope_.producer_id,scope_.partition_key,scope_.epoch};
  if (runtime::HotPathIoScopeV1::active() || coverage.scope!=scope) return false;
  const CounterCoverageV1 cuts[]{coverage,proof ? proof->funds_cut : coverage,
      proof ? proof->allocation_cut : coverage,proof ? proof->position_cut : coverage};
  const auto longer=[&] {
    return std::ranges::any_of(cuts,[&](const auto& cut) {
      return cut.scope==scope && (cut.orders>order_count_ || cut.facts>fact_count_ ||
                                  cut.last_source>last_source_);
    });
  };
  auto expected=State::Open;
  if (state_.compare_exchange_strong(expected,State::Busy)) {
    if (gateway_ && gateway_->query_bound) {
      // A query projection contains synthetic events. It cannot become an
      // independent private stream or grant an alternative recovery claim.
      // Still preserve contradictory evidence presented before replacement.
      using Turn=MemoryGatewayV1::Turn;
      auto retired=Turn::Retired;
      if (gateway_->turn.compare_exchange_strong(retired,Turn::FinalReport)) {
        if (longer() || compare_cut(coverage,query,proof)==State::Disputed)
          gateway_->disputed.store(true);
        gateway_->turn.store(Turn::Retired);
      }
      state_.store(State::Open);
      return false;
    }
    for (const auto& cut:cuts) {
      if (cut.scope!=scope) continue;
      required_orders_=std::max(required_orders_,cut.orders);
      required_facts_=std::max(required_facts_,cut.facts);
      required_source_=std::max(required_source_,cut.last_source);
    }
    const auto result=gateway_ && (gateway_->turn.load()!=MemoryGatewayV1::Turn::Retired ||
                                   gateway_->conflict || gateway_->disputed.load())
        ? State::Open : compare_cut(coverage,query,proof);
    state_.store(result);
    return result==State::Fenced;
  }
  if (expected!=State::Fenced && expected!=State::Claimed) return false;
  // A conflicting cut and a takeover compete for the same single claim.
  // Evidence learned after takeover cannot revoke an already running owner.
  const auto result=compare_cut(coverage,query,proof);
  if (result==State::Disputed || longer()) dispute();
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
