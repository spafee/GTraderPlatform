#include <gtrader/execution_projection/in_memory_execution_v1.hpp>
#include <gtrader/gateway_sim/simulated_fill_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <algorithm>

namespace gtrader::execution_projection {
namespace {
using Status=InMemoryExecutionStatusV1;
using Recovery=MemoryRecoveryV1;
using Fact=MemoryRouteFactV1;
using Kind=MemoryRouteKindV1;
using Word=std::uint64_t;

// Cold construction only. A recycled owner address cannot inherit a writer.
Word next_session() noexcept {
  static std::atomic<Word> highest{};
  auto id=highest.load(std::memory_order_relaxed);
  while (id!=UINT64_MAX) {
    if (highest.compare_exchange_weak(id,id+1,std::memory_order_relaxed)) return id+1;
  }
  return 0;
}
}

InMemoryExecutionV1::Session::Session(MemoryScopeV1 identity,
    strategy_sim::StrategyIntentConfigV1 configuration,Word max_lots,Word initial,
    std::size_t slots,std::size_t capacity,MemoryProtectionV1 policy)
    :identity(next_session()),scope(identity),strategy(configuration),maximum(max_lots),initial_event(initial),
     backlog(capacity,policy.high_water,policy.low_water),routes(slots),
     reports(slots*(strategy.lots+2)) {}

InMemoryExecutionV1::Session::Route* InMemoryExecutionV1::Session::find(Word id) noexcept {
  if (id) for (auto& route:routes)
    if (route.order.submit.plan.plan_id==id) return &route;
  return nullptr;
}

std::size_t InMemoryExecutionV1::Session::Route::credits() const noexcept {
  const auto remaining=order.submit.plan.lots-order.filled;
  if (!remaining || final || order.rejected) return 0;
  // Even after cancel confirmation, each cancelled lot can have a late fill.
  if (order.cancelled) return remaining;
  return remaining+!order.accepted+!order.cancel_request_id+1;
}

std::optional<std::int64_t> InMemoryExecutionV1::position_lots() const noexcept {
  if (!on_owner_thread() || !healthy() || (session_ && !session_->running)) return {};
  return state_.position_lots(scope_.tenant_id,scope_.account_id,scope_.instrument_id);
}

std::optional<Word> InMemoryExecutionV1::reserved_lots() const noexcept {
  if (!on_owner_thread() || !healthy() || (session_ && !session_->running)) return {};
  return state_.reserved_lots(scope_);
}

Status InMemoryExecutionV1::try_cancel(Word plan,Word id,Fact& output) noexcept {
  output={};
  if (owner_!=std::this_thread::get_id()) return Status::WrongThread;
  if (!healthy() || !session_ || !session_->running || !id) return Status::Unavailable;
  runtime::HotPathIoScopeV1 hot;
  auto& s=*session_;
  auto* route=s.find(plan);
  if (!route) return Status::Unavailable;
  auto& order=route->order;
  if (order.cancel_request_id==id) return Status::Replay;
  if (order.cancel_request_id || !route->credits()) return Status::Unavailable;
  for (const auto& slot:slots_) if (slot.event_id==id) return Status::Unavailable;
  for (const auto& other:s.routes)
    if (other.order.cancel_request_id==id) return Status::Unavailable;
  const auto& p=order.submit.plan;
  Fact request{0,Kind::CancelRequest,p,order.submit.quote_sequence,0,id,0,id};
  if (!s.backlog.reserve_protected(1)) {
    s.isolated=true;
    return Status::ReconcileRequired;
  }
  if (state_.begin_external_cancel(p.tenant_id,p.reservation_id,id)!=
      trading_sim::CancelRequestStatusV1::Accepted) {
    (void)s.backlog.abort();
    s.isolated=true;
    return Status::ReconcileRequired;
  }
  order.cancel_request_id=id;
  if (!s.backlog.publish(request)) {
    healthy_.store(false,std::memory_order_release);
    return Status::Faulted;
  }
  output=request;
  return Status::CancelRequested;
}

// Both online receipt and cold reconstruction use the original plan binding.
// This function never issues a new route or calls a persistence adapter.
bool InMemoryExecutionV1::apply_report(Session::Route& route,const Fact& f) noexcept {
  auto& s=*session_;
  auto& o=route.order;
  const auto& p=o.submit.plan;
  if (route.final || o.rejected || o.filled==p.lots || p!=f.plan ||
      o.submit.quote_sequence!=f.quote_sequence || f.event_id==s.initial_event ||
      s.report_count>=s.reports.size() || !f.source_sequence ||
      !valid_memory_route_fact_v1(f,s.scope,0,s.report_count+2) ||
      (o.cancelled && f.kind!=Kind::Fill)) return false;
  for (std::size_t i=0;i<s.report_count;++i) {
    const auto& prior=s.reports[i];
    if (prior.event_id==f.event_id ||
        (f.execution_id && f.execution_id==prior.execution_id)) return false;
  }
  switch (f.kind) {
    case Kind::Accepted:
      if (o.accepted) return false;
      o.accepted=true;
      break;
    case Kind::Rejected:
      if (o.accepted || o.filled) return false;
      o.rejected=true;
      break;
    case Kind::Cancelled: {
      if (o.cancel_request_id!=f.cancel_request_id || f.lots!=p.lots-o.filled) return false;
      const contracts::ExternalCancelConfirmedV1 cancel{
          {f.event_id,p.tenant_id,stream_.partition_key,stream_.producer_id,
           f.source_sequence,p.plan_id,f.cancel_request_id,1},
          p.venue_id,p.expected_venue_session_id,f.event_id,f.cancel_request_id,
          p.account_id,p.order_id,p.order_revision,p.reservation_id,p.instrument_id,
          p.side,f.lots};
      if (state_.apply_external_cancel(cancel)!=trading_sim::CancelApplyStatusV1::Applied)
        return false;
      o.cancelled=true;
      break;
    }
    case Kind::Fill: {
      if (f.lots>p.lots-o.filled) return false;
      const auto fill=gateway_sim::simulated_fill_v1(p,stream_,f.source_sequence,
          f.event_id,f.execution_id,venue_session_id_,f.lots,f.price_ticks);
      if (!fill) return false;
      const auto trade=state_.prepare_trade({*fill,p.plan_id,venue_session_id_,
          p.risk_token,p.reservation_id,{stream_.tenant_id,stream_.producer_id,
              stream_.partition_key,stream_.epoch,f.event_id}});
      if (state_.apply_trade(trade)!=trading_sim::TradeApplyStatusV1::Applied) return false;
      o.filled+=f.lots;
      if (o.filled==p.lots) completed_.fetch_add(1,std::memory_order_release);
      break;
    }
    default: return false;
  }
  s.reports[s.report_count++]=f;
  return true;
}

Status InMemoryExecutionV1::try_apply_buffered() noexcept {
  if (!on_owner_thread()) return Status::WrongThread;
  if (!session_ || !session_->running || !healthy()) return Status::Unavailable;
  auto& s=*session_;
  if (s.report_count>=s.reports.size() || !s.reports[s.report_count].source_sequence)
    return Status::Unavailable;
  const auto next=s.reports[s.report_count];
  return try_report(s.scope,next);
}

Status InMemoryExecutionV1::try_report(const MemoryScopeV1& source,const Fact& f) noexcept {
  if (owner_!=std::this_thread::get_id()) return Status::WrongThread;
  if (!healthy() || !session_ || !session_->running) return Status::Unavailable;
  runtime::HotPathIoScopeV1 hot;
  auto& s=*session_;
  const auto isolate=[&] {
    if (!s.first_anomaly) s.first_anomaly=f;
    s.isolated=true;
    return Status::ReconcileRequired;
  };
  if (source!=s.scope || f.source_sequence<2) return isolate();
  if (f.source_sequence-2<s.report_count)
    return s.reports[f.source_sequence-2]==f ? Status::Replay : isolate();
  auto* route=s.find(f.plan.plan_id);
  if (!route || !route->credits()) return isolate();
  // A future sequence can only occupy its own unused preallocated entry.
  // It cannot consume a queue credit, move position or overwrite a conflict.
  if (f.source_sequence-2>=s.reports.size() || f.plan!=route->order.submit.plan ||
      f.quote_sequence!=route->order.submit.quote_sequence ||
      f.event_id==s.initial_event ||
      !valid_memory_route_fact_v1(f,s.scope,0,f.source_sequence)) return isolate();
  auto& entry=s.reports[f.source_sequence-2];
  if (entry.source_sequence && entry!=f) return isolate();
  if (f.source_sequence-2>s.report_count) {
    entry=f;
    s.isolated=true;
    return Status::ReportBuffered;
  }
  const auto held=route->credits();
  auto after=*route;
  if (f.kind==Kind::Accepted) after.order.accepted=true;
  else if (f.kind==Kind::Rejected) after.order.rejected=true;
  else if (f.kind==Kind::Cancelled) after.order.cancelled=true;
  else if (f.kind==Kind::Fill && f.lots<=route->order.submit.lots-after.order.filled)
    after.order.filled+=f.lots;
  else return isolate();
  const auto left=after.credits();
  if (left>=held || !s.backlog.reserve_protected(held-left)) return isolate();
  if (!apply_report(*route,f)) {
    (void)s.backlog.abort();
    return isolate();
  }
  if (!s.backlog.publish(f)) {
    healthy_.store(false,std::memory_order_release);
    return Status::Faulted;
  }
  return Status::ReportApplied;
}

bool InMemoryExecutionV1::replay_submit(const Fact& f) noexcept {
  auto& s=*session_;
  const auto& p=f.plan;
  if (!valid_memory_route_fact_v1(f,s.scope,0,0) || f.quote_sequence<=s.quote_base ||
      f.quote_sequence>s.strategy.max_sequence ||
      p.intent_id!=s.strategy.intent_id_base+f.quote_sequence ||
      p.side!=s.strategy.side || p.lots!=s.strategy.lots ||
      p.limit_price_ticks!=s.strategy.threshold_ticks) return false;
  while (next_slot_<slots_.size() && slots_[next_slot_].plan_id!=p.plan_id) ++next_slot_;
  if (next_slot_==slots_.size() || next_slot_>=f.quote_sequence) return false;
  const auto& slot=slots_[next_slot_];
  if (slot.event_id!=f.event_id || slot.order_id!=p.order_id ||
      slot.order_revision!=p.order_revision || slot.reservation_id!=p.reservation_id)
    return false;
  const contracts::ExecutionIntentV1 intent{p.intent_id,p.tenant_id,p.account_id,
      s.strategy.book,p.venue_id,p.instrument_id,p.side,p.limit_price_ticks,p.lots,0};
  const auto prepared=state_.prepare_causal({slot.risk_command_id,slot.oms_command_id,
      intent,p.order_id,p.order_revision,p.reservation_id});
  if (prepared.status()!=trading_sim::RiskOmsStatusV1::Ready ||
      prepared.prospective_token()!=p.risk_token ||
      state_.apply(prepared).status!=trading_sim::RiskOmsStatusV1::Applied) return false;
  s.routes[next_slot_++].order.submit=f;
  s.quote_base=f.quote_sequence;
  return true;
}

// Scoped to this private, one-reservation-per-order simulation. A closed
// counter cut ends late-fill exposure. A prior report stays replayable,
// but a new fill against a finalized route cannot use another order's hold.
bool InMemoryExecutionV1::reconcile_terminal(Session::Route& route) noexcept {
  const auto& o=route.order;
  if (route.final || (!o.rejected && !o.cancelled)) return true;
  const auto& p=o.submit.plan;
  auto& limit=state_.limits_.front();
  const auto release=p.lots-o.filled;
  if (release>limit.reserved) return false;
  for (auto& entry:state_.holds_) {
    if (!entry.used || entry.reservation!=p.reservation_id) continue;
    auto& h=entry.view;
    if (h.order!=p.order_id || h.revision!=p.order_revision ||
        h.lots+h.cancelled_lots!=release || h.cancel_confirmed!=o.cancelled) return false;
    if (o.rejected) {
      for (auto& slot:state_.orders_) {
        if (!slot.used || slot.view.order.id!=p.order_id) continue;
        if (slot.view.external!=release) return false;
        slot.view.external=0;
      }
      h.cancel_pending=false;
    }
    h.lots=h.cancelled_lots=0;
    limit.reserved-=release;
    route.final=true;
    ++state_.generation_;
    return true;
  }
  return false;
}

bool InMemoryExecutionV1::matches_prefix(std::span<const Fact> prefix) const noexcept {
  return session_ && session_->running && delivered()==session_->prefix.size() &&
         std::ranges::equal(prefix,session_->prefix);
}

Recovery InMemoryExecutionV1::recover(SimulatedCounterV1& counter,
    std::span<const Fact> prefix,Word barrier,Word last_quote) noexcept {
  if (!session_ || !healthy() || session_->running || !barrier ||
      runtime::HotPathIoScopeV1::active() || owner_!=std::this_thread::get_id())
    return Recovery::Unavailable;
  auto& s=*session_;
  if (!counter.fenced()) return Recovery::Incomplete;
  if (counter.scope()!=s.scope || counter.max_lots()!=s.maximum)
    return Recovery::ScopeMismatch;
  const auto all=counter.facts();
  const auto conflict=[&] {
    counter.dispute();
    return Recovery::PrefixConflict;
  };
  if (counter.disputed() || prefix.size()>all.size()) return conflict();
  for (std::size_t i=0;i<prefix.size();++i) {
    auto expected=all[i];
    expected.delivery_sequence=i+1;
    if (prefix[i]!=expected) return conflict();
  }
  // This cold instance remains inaccessible throughout reconstruction.
  // Once mutated, any failure permanently retires it.
  const auto reject=[&](Recovery result=Recovery::StateMismatch) {
    healthy_.store(false,std::memory_order_release);
    return result;
  };
  for (const auto& fact:all) {
    if (fact.kind==Kind::Submit) {
      if (!replay_submit(fact)) return reject();
      continue;
    }
    auto* route=s.find(fact.plan.plan_id);
    if (!route) return reject();
    if (fact.kind==Kind::CancelRequest) {
      for (const auto& slot:slots_) if (slot.event_id==fact.cancel_request_id) return reject();
      if (state_.begin_external_cancel(fact.plan.tenant_id,fact.plan.reservation_id,
              fact.cancel_request_id)!=trading_sim::CancelRequestStatusV1::Accepted)
        return reject();
      route->order.cancel_request_id=fact.cancel_request_id;
    } else {
      if (!apply_report(*route,fact)) return reject();
      // The cut is immutable. Release only after its last known late fill,
      // so later orders may reuse risk released in an earlier recovery.
      if (route->order.cancelled || route->order.rejected) {
        for (const auto& observed:counter.orders()) {
          if (observed.submit!=route->order.submit) continue;
          if (observed.filled==route->order.filled && !reconcile_terminal(*route))
            return reject();
          break;
        }
      }
    }
  }
  std::size_t credits=0;
  for (const auto& observed:counter.orders()) {
    auto* route=s.find(observed.submit.plan.plan_id);
    if (!route || route->order.submit!=observed.submit ||
        route->order.filled!=observed.filled || route->order.accepted!=observed.accepted ||
        route->order.cancelled!=observed.cancelled || route->order.rejected!=observed.rejected ||
        route->order.cancel_request_id!=observed.cancel_request_id ||
        !reconcile_terminal(*route)) return reject();
    credits+=route->credits();
  }
  if (state_.reserved_lots(scope_)!=counter.reserved_lots() ||
      state_.position_lots(scope_.tenant_id,scope_.account_id,scope_.instrument_id)!=
          counter.position_lots()) return reject();
  if (last_quote) {
    if (last_quote<s.quote_base || last_quote>s.strategy.max_sequence) return reject();
    s.quote_base=last_quote;
  }
  // An unobserved quote can have consumed one rejected local candidate.
  // Retire those identifiers even if the counter has no matching order.
  next_slot_=std::min<Word>(slots_.size(),s.quote_base);
  try {
    s.prefix.assign(prefix.begin(),prefix.end());
  } catch (const std::bad_alloc&) {
    return reject(Recovery::Capacity);
  }
  if (!s.backlog.restore(prefix.size(),all.subspan(prefix.size()),credits))
    return reject(Recovery::Capacity);
  if (!counter.claim_recovery()) return reject(Recovery::Claimed);
  s.quote_barrier=barrier;
  s.running=true;
  return Recovery::Ready;
}
} // namespace gtrader::execution_projection
