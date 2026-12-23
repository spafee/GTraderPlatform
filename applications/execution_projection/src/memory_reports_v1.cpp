#include "memory_gateway_v1.hpp"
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
     backlog(capacity,policy.high_water,policy.low_water,!policy.storage_control),
     routes(std::make_shared<std::vector<Route>>(slots)),
     reports(slots*(strategy.lots+2)),plan_slots(slots),command_events(slots*2),
     report_events(reports.size()),executions(slots*strategy.lots),config_version(policy.config_version),
     consume_throttled_quotes(policy.consume_throttled_quotes),
     terminal_cancels(policy.terminal_cancels && !policy.storage_control),retained_slots(policy.retained_slots) {}

std::optional<std::size_t> InMemoryExecutionV1::Session::route_index(Word id) const noexcept {
  const auto slot=plan_slots.find({id});
  if (!slot || (*routes)[*slot].order.submit.plan.plan_id!=id) return {};
  return *slot;
}

InMemoryExecutionV1::Session::Route* InMemoryExecutionV1::Session::find(Word id) noexcept {
  const auto slot=route_index(id);
  return slot ? &(*routes)[*slot] : nullptr;
}

std::size_t InMemoryExecutionV1::Session::Route::credits() const noexcept {
  return final ? 0 : order.credits();
}

std::optional<MemoryOrderProgressV1> InMemoryExecutionV1::order_progress(Word plan) const noexcept {
  if (!on_owner_thread() || !healthy() || !session_ || !session_->running || !plan) return {};
  const auto slot=session_->route_index(plan);
  if (!slot) return {};
  const auto& o=(*session_->routes)[*slot].order;
  return MemoryOrderProgressV1{o.filled,o.cancel_request_id,o.accepted,o.cancelled,o.rejected};
}

std::optional<std::int64_t> InMemoryExecutionV1::position_lots() const noexcept {
  if (!on_owner_thread() || !healthy() || (session_ && !session_->running)) return {};
  return state_.position_lots(scope_.tenant_id,scope_.account_id,scope_.instrument_id);
}

std::optional<Word> InMemoryExecutionV1::reserved_lots() const noexcept {
  if (!on_owner_thread() || !healthy() || (session_ && !session_->running)) return {};
  return state_.reserved_lots(scope_);
}

Status InMemoryExecutionV1::cancel(Word plan,Word id,Fact& output,const Fact*& original) noexcept {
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
  if (s.command_events.find({id})) return Status::Unavailable;
  const auto& p=order.submit.plan;
  const auto request=MemoryGatewayV1::Request{&order.submit,id,{}}.fact();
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
  if (!s.command_events.insert({id},s.report_count) || !s.backlog.publish({order.submit,id})) {
    healthy_.store(false,std::memory_order_release);
    return Status::Faulted;
  }
  original=&order.submit;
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
  if (s.report_events.find({f.event_id}) ||
      (f.execution_id && s.executions.find({f.execution_id}))) return false;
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
  if (!s.report_events.insert({f.event_id},s.report_count) ||
      (f.execution_id && !s.executions.insert({f.execution_id},s.report_count))) return false;
  s.reports[s.report_count++]=f;
  return true;
}

Status InMemoryExecutionV1::try_apply_gateway_report() noexcept {
  if (!on_owner_thread()) return Status::WrongThread;
  if (!session_ || !session_->running || !session_->gateway || !healthy())
    return Status::Unavailable;
  const auto& gateway=*session_->gateway;
  const auto index=session_->report_count;
  // Both the slot and its fact are immutable after release publication.
  if (index>=gateway.published.load(std::memory_order_acquire)) return Status::Unavailable;
  return try_report(session_->scope,(*gateway.facts)[gateway.report_slots[index]]);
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
  if (source!=s.scope || f.source_sequence<2 ||
      (s.gateway && !s.gateway->confirmed(f))) return isolate();
  if (f.source_sequence-2<s.report_count)
    return s.reports[f.source_sequence-2]==f ? Status::Replay : isolate();
  if (s.query_only) return isolate();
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
  if (!s.backlog.publish(entry)) {
    healthy_.store(false,std::memory_order_release);
    return Status::Faulted;
  }
  // Publication of a gateway report requires an empty request queue.
  // Until the owner catches up, new offers return Backpressure. Preserve
  // the fill and the right to cancel even if its split now needs evidence.
  // A fresh child uses the issued shares. A restored partial child also
  // carries its verified balances. Both require an unambiguous allocation.
  if (auto* link=s.gateway.get(); f.kind==Kind::Fill && link && link->parents &&
      !s.isolated && !link->parents->attribute(
          f.plan.order_id-link->directory->range().first_order,f.lots,link->working_parents)) {
    if (!s.first_anomaly) s.first_anomaly=f;
    s.isolated=true;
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
  const auto index=s.plan_slots.find({p.plan_id});
  if (!index || *index<next_slot_ || *index>=f.quote_sequence ||
      (s.dense && *index!=next_slot_)) return false;
  next_slot_=*index;
  const auto& slot=slots_[next_slot_];
  if (slot.event_id!=f.event_id || slot.order_id!=p.order_id ||
      slot.order_revision!=p.order_revision || slot.reservation_id!=p.reservation_id)
    return false;
  const contracts::ExecutionIntentV1 intent{p.intent_id,p.tenant_id,p.account_id,
      s.strategy.book,p.venue_id,p.instrument_id,p.side,p.limit_price_ticks,p.lots,0};
  const auto prepared=state_.prepare_causal({s.dense ? p.intent_id : slot.risk_command_id,
      s.dense ? p.intent_id : slot.oms_command_id,
      intent,p.order_id,p.order_revision,p.reservation_id});
  if (prepared.status()!=trading_sim::RiskOmsStatusV1::Ready ||
      prepared.prospective_token()!=p.risk_token ||
      state_.apply(prepared).status!=trading_sim::RiskOmsStatusV1::Applied) return false;
  (*s.routes)[next_slot_++].order.submit=f;
  s.quote_base=f.quote_sequence;
  return true;
}

bool InMemoryExecutionV1::release_sealed_cancel(Word plan) noexcept {
  if (!on_owner_thread() || !healthy() || !session_ || !session_->running ||
      session_->isolated || !session_->gateway || !session_->backlog.whole_generation_) return false;
  auto& s=*session_;
  const auto& link=*s.gateway;
  const auto index=s.route_index(plan);
  if (!index || *index>=link.final_cancels.size() || link.query_bound || link.directory ||
      link.disputed.load()) return false;
  const auto& seal=link.final_cancels[*index];
  const auto through=seal.through.load(std::memory_order_acquire);
  if (!through || through>s.report_count+1 || seal.plan!=plan) return false;
  auto& route=(*s.routes)[*index];
  const auto remaining=route.credits();
  if (route.final || !route.order.cancelled || !remaining ||
      remaining>s.backlog.credits() || !reconcile_terminal(route)) return false;
  // Sole producer, outside a report publication. No storage queue entry
  // or cumulative order grant is manufactured by releasing a risk hold.
  s.backlog.credits_.fetch_sub(remaining,std::memory_order_release);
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
  const auto hold=state_.hold_index_.find({p.tenant_id,p.reservation_id});
  if (!hold) return false;
  auto& h=state_.holds_[*hold].view;
  if (h.order!=p.order_id || h.revision!=p.order_revision ||
      h.lots+h.cancelled_lots!=release || h.cancel_confirmed!=o.cancelled) return false;
  if (o.rejected) {
    const auto order=state_.order_index_.find({p.tenant_id,p.order_id});
    if (!order || state_.orders_[*order].view.external!=release) return false;
    state_.orders_[*order].view.external=0;
    h.cancel_pending=false;
  }
  h.lots=h.cancelled_lots=0;
  limit.reserved-=release;
  route.final=true;
  ++state_.generation_;
  return true;
}

// Cold only. The query adapter has checked an independent rejection of the
// exact request. Keep its identity consumed and do not release quantity twice.
bool InMemoryExecutionV1::close_rejected_cancel(const Fact& submit,Word request) noexcept {
  const auto& plan=submit.plan;
  auto* route=session_->find(plan.plan_id);
  if (session_->running || !request || !route || route->final ||
      route->order.submit!=submit || route->order.filled!=plan.lots ||
      route->order.cancel_request_id!=request || route->order.cancelled ||
      route->order.rejected || state_.generation_==UINT64_MAX) return false;
  const auto hold=state_.hold_index_.find({plan.tenant_id,plan.reservation_id});
  if (!hold || state_.cancel_request_index_.find({plan.tenant_id,request})!=hold) return false;
  auto& slot=state_.holds_[*hold];
  auto& h=slot.view;
  if (!h.cancel_pending || h.cancel_confirmed || slot.cancel_fact ||
      h.cancel_request_id!=request || h.order!=plan.order_id ||
      h.revision!=plan.order_revision || h.lots || h.cancelled_lots) return false;
  h.cancel_pending=false;
  route->final=true;
  ++state_.generation_;
  return true;
}

namespace {
bool same_delivery(std::span<const Fact> prefix,std::span<const Fact> source) noexcept {
  if (prefix.size()>source.size()) return false;
  for (std::size_t i=0;i<prefix.size();++i) {
    auto expected=source[i];
    expected.delivery_sequence=i+1;
    if (prefix[i]!=expected) return false;
  }
  return true;
}
}

bool InMemoryExecutionV1::matches_prefix(std::span<const Fact> prefix) const noexcept {
  if (!session_ || !session_->running || delivered()!=session_->prefix_size ||
      prefix.size()!=session_->prefix_size) return false;
  if (prefix.empty()) return true;
  if (!session_->prefix) return false;
  return session_->restore_from_gateway ? same_delivery(prefix,*session_->prefix) :
                                          std::ranges::equal(prefix,*session_->prefix);
}

// The writer is bound before inspecting either source. The gateway owns
// fixed storage even after its receiver exits. Never edit a report in place.
const Fact* InMemoryExecutionV1::sidecar_front(std::size_t offset,Fact& recovered) noexcept {
  auto& s=*session_;
  const auto count=s.backlog.recovered_pending();
  if (offset>=count) {
    const auto* delivery=s.backlog.peek(offset-count);
    if (!delivery) return nullptr;
    recovered=MemoryGatewayV1::Request{delivery->source,delivery->cancel,{}}.fact();
    recovered.delivery_sequence=delivery->delivery_sequence;
    return &recovered;
  }
  const auto index=s.backlog.delivered()+offset;
  if (!s.gateway || !s.gateway->facts || index>=s.gateway->recovered_facts ||
      index>=s.gateway->facts->size()) return nullptr;
  recovered=(*s.gateway->facts)[index];
  recovered.delivery_sequence=index+1;
  return &recovered;
}

Recovery InMemoryExecutionV1::recover(SimulatedCounterV1& counter,
    std::shared_ptr<const std::vector<Fact>> verified,Word barrier,Word last_quote) noexcept {
  if (!session_ || !healthy() || session_->running || !barrier ||
      runtime::HotPathIoScopeV1::active() || owner_!=std::this_thread::get_id())
    return Recovery::Unavailable;
  auto& s=*session_;
  const std::span<const Fact> prefix=verified ? std::span<const Fact>(*verified) :
                                              std::span<const Fact>{};
  // Never authorize the extra allocation through empty startup or local replay.
  if (s.retained_slots && (!s.restore_from_gateway || !s.funded_submissions ||
      counter.orders().size()<s.retained_slots)) return Recovery::Incomplete;
  if (!counter.fenced()) return Recovery::Incomplete;
  // Private events carry no strategy/parent assignment. A directory-backed
  // source must return through the independent query and allocation checks.
  if (const auto* prior=counter.gateway_.get()) {
    if (prior->directory) return Recovery::Unavailable;
    // Closing the receiver seals both lower bounds. A private stream of
    // orders cannot reveal quiet quotes or locally rejected candidates.
    if (last_quote<prior->last_quote || barrier<prior->quote_barrier)
      return Recovery::Incomplete;
  }
  if (counter.scope()!=s.scope || counter.max_lots()!=s.maximum)
    return Recovery::ScopeMismatch;
  const auto all=counter.facts();
  const auto conflict=[&] {
    counter.dispute();
    return Recovery::PrefixConflict;
  };
  if (counter.disputed() || !same_delivery(prefix,all)) return conflict();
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
      if (!s.command_events.insert({fact.cancel_request_id},s.report_count)) return reject();
      if (state_.begin_external_cancel(fact.plan.tenant_id,fact.plan.reservation_id,
              fact.cancel_request_id)!=trading_sim::CancelRequestStatusV1::Accepted)
        return reject();
      route->order.cancel_request_id=fact.cancel_request_id;
    } else {
      if (!apply_report(*route,fact)) return reject();
      // The cut is immutable. Release only after its last known late fill,
      // so later orders may reuse risk released in an earlier recovery.
      if (route->order.cancelled || route->order.rejected) {
        const auto i=counter.plans_.find({fact.plan.plan_id});
        if (!i || counter.orders()[*i].submit!=route->order.submit) return reject();
        if (counter.orders()[*i].filled==route->order.filled && !reconcile_terminal(*route))
          return reject();
      }
    }
  }
  std::size_t credits=0;
  for (const auto& observed:counter.orders()) {
    auto* route=s.find(observed.submit.plan.plan_id);
    if (!route || route->order!=observed || !reconcile_terminal(*route)) return reject();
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
  // In STR2 every external slot is covered by exactly one proven submit.
  // The quote barrier retires all unseen local receipt identities.
  if (!s.dense) next_slot_=std::min<Word>(slots_.size(),s.quote_base);
  if (next_slot_<s.retained_slots) return reject(Recovery::Incomplete);
  if (!prefix.empty()) {
    if (s.restore_from_gateway) s.prefix=counter.storage_;
    else s.prefix=std::move(verified);
  }
  s.prefix_size=prefix.size();
  if (!s.restore_from_gateway && prefix.size()<all.size()) s.recovery_source=counter.storage_;
  if (!s.backlog.restore(prefix.size(),all.subspan(prefix.size()),credits,s.restore_from_gateway))
    return reject(Recovery::Capacity);
  if (!counter.claim_recovery()) return reject(Recovery::Claimed);
  s.quote_barrier=barrier;
  // Funded query recovery also needs to validate the replacement sender.
  // Its caller publishes running once the whole handoff has succeeded.
  if (!s.funded_submissions) s.running=true;
  return Recovery::Ready;
}
} // namespace gtrader::execution_projection
