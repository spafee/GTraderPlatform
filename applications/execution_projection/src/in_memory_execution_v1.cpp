#include <gtrader/execution_projection/in_memory_execution_v1.hpp>
#include <gtrader/gateway_sim/simulated_fill_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <algorithm>
#include <set>
#include <utility>

namespace gtrader::execution_projection {
namespace {
// Both regions are bounded independently. The combined capacity is allocated
// once during cold startup. No active generation may spend its retained prefix.
constexpr auto generation_lots=maximum_generation_lots_v1;
bool fits(std::size_t slots,std::uint64_t lots,std::size_t retained) noexcept {
  return lots && lots<=65536 && retained<slots && retained<=maximum_daily_order_slots_v1 &&
         slots-retained<=maximum_daily_order_slots_v1 && retained<=generation_lots/lots &&
         slots-retained<=generation_lots/lots;
}
std::size_t replay_lots(const std::optional<MemoryProtectionV1>& policy,std::uint64_t lots) noexcept {
  return policy && lots && policy->retained_slots<=generation_lots/lots ? policy->retained_slots*lots : 0;
}
}
static_assert(std::atomic<std::size_t>::is_always_lock_free &&
              std::atomic<std::uint64_t>::is_always_lock_free &&
              std::atomic<std::uint32_t>::is_always_lock_free &&
              std::atomic<std::uint8_t>::is_always_lock_free &&
              std::atomic<bool>::is_always_lock_free);

InMemoryExecutionV1::InMemoryExecutionV1(risk::QuantityRiskScopeV1 scope,
    std::uint64_t max_lots,execution::IngressStreamV1 stream,
    std::uint64_t venue_session_id,runtime::EventEnvelopeV1 initial_source,
    std::span<const oms::Order> orders,
    std::span<const InMemoryExecutionSlotV1> slots,std::size_t queue_capacity,
    strategy_sim::StrategyIntentConfigV1 strategy,contracts::MarketReferenceV1 reference,
    std::optional<MemoryProtectionV1> protection)
    :scope_(scope),stream_(stream),venue_session_id_(venue_session_id),
     evaluator_(strategy,std::move(reference)),
     state_(trading_sim::PreallocatedRiskOmsV1::ReplayCapacity{
         replay_lots(protection,strategy.lots),
         protection ? maximum_daily_order_slots_v1 : std::max(orders.size(),slots.size()),
         protection ? generation_lots : slots.size()},
         1,orders.size(),slots.size(),slots.size(),slots.size(),1,
         protection ? (fits(slots.size(),strategy.lots,protection->retained_slots) ?
             slots.size()*strategy.lots : 0) : slots.size(),1),
     results_(protection ? 1 : queue_capacity) {
  if (!state_.healthy() || !results_.valid() || !venue_session_id || slots.empty() ||
      strategy.lots>static_cast<std::uint64_t>(INT64_MAX)/slots.size() ||
      !initial_source.valid() || !stream.epoch ||
      stream.tenant_id!=scope.tenant_id ||
      initial_source.tenant_id!=stream.tenant_id ||
      initial_source.partition_key!=stream.partition_key ||
      initial_source.producer_id!=stream.producer_id ||
      initial_source.producer_sequence!=1 ||
      strategy.source.tenant!=scope.tenant_id || strategy.account!=scope.account_id ||
      strategy.instrument!=scope.instrument_id ||
      !evaluator_.preallocate_history(protection ? protection->quote_capacity : std::nullopt) ||
      !state_.preload_limit(scope,max_lots)) return;
  if (protection) {
    if (!contracts::TradingDayV1{1,1,protection->trading_day}.valid() ||
        !fits(slots.size(),strategy.lots,protection->retained_slots) ||
        queue_capacity<strategy.lots+4) return;
    // fits() bounds slots*lots and slots. Each order needs a submit,
    // one cancel request, two status reports and at most lots unit fills.
    if (!protection->storage_control)
      queue_capacity=std::max(queue_capacity,slots.size()*(static_cast<std::size_t>(strategy.lots)+4));
    session_.emplace(MemoryScopeV1{scope.tenant_id,scope.account_id,strategy.venue,
        scope.instrument_id,venue_session_id,stream.producer_id,stream.partition_key,
        stream.epoch,protection->trading_day,strategy.book,strategy.source.feed,
        strategy.source.partition,strategy.source.epoch},strategy,max_lots,initial_source.event_id,
        slots.size(),queue_capacity,*protection);
    if (!session_id() || !session_->backlog.valid() || !session_->backlog.bind_producer()) return;
  }
  for (const auto& order:orders) {
    if (order.tenant!=scope.tenant_id || order.account!=scope.account_id ||
        order.instrument!=scope.instrument_id || !state_.preload_order(order)) return;
  }

  std::set<std::uint64_t> events,risks,oms_commands,reservations,plans,
      fills{initial_source.event_id},executions;
  // Consecutive windows normally supply strictly increasing IDs. Verify
  // both sequences before the first insert. A single inversion requires
  // checking the entire set, including the prefix before the inversion.
  const bool ordered=protection && std::adjacent_find(slots.begin(),slots.end(),
      [](const auto& a,const auto& b) {
        return a.order_id>=b.order_id || a.reservation_id>=b.reservation_id;
      })==slots.end();
  std::set<std::uint64_t> unique_orders;
  slots_.reserve(slots.size());
  for (auto slot:slots) {
    if (protection) {
      const auto i=state_.order_index_.find({scope.tenant_id,slot.order_id});
      if (!i || (!ordered && !unique_orders.insert(slot.order_id).second)) return;
      const auto& order=state_.orders_[*i].view.order;
      if (order.lots<strategy.lots) session_->undersized_order=true;
      if (order.revision!=slot.order_revision || order.venue!=strategy.venue ||
          order.side!=strategy.side) return;
    }
    if (!slot.event_id || !slot.order_id || !slot.order_revision ||
        !slot.reservation_id || !slot.plan_id ||
        (!ordered && !reservations.insert(slot.reservation_id).second)) return;
    if (session_) {
      if (!session_->plan_slots.insert({slot.plan_id},slots_.size()) ||
          !session_->command_events.insert({slot.event_id},slots_.size())) return;
    } else if (!events.insert(slot.event_id).second || !plans.insert(slot.plan_id).second)
      return;
    if (protection) {
      // Separate local receipt namespaces, one unique command per submit.
      // Actual fill and execution identities arrive on the report stream.
      slot.risk_command_id=slot.oms_command_id=slot.event_id;
      slot.fill_event_id=slot.execution_id=0;
    } else if (!slot.risk_command_id || !slot.oms_command_id ||
               !slot.fill_event_id || !slot.execution_id ||
               !risks.insert(slot.risk_command_id).second ||
               !oms_commands.insert(slot.oms_command_id).second ||
               !fills.insert(slot.fill_event_id).second ||
               !executions.insert(slot.execution_id).second) return;
    slots_.push_back(slot);
  }
  if (!state_.seal() || results_.bind_producer()!=runtime::QueueStatusV1::Ok) return;
  // This new, unshared state never admits GRC1 claims. Select the causal
  // evaluator without manufacturing a predecessor cut or journal ACK.
  state_.route_claim_state_.store(trading_sim::PreallocatedRiskOmsV1::kRouteFrozen);
  state_.causal_transition_frozen_=true;
  healthy_.store(true,std::memory_order_release);
}

std::optional<std::uint64_t> InMemoryExecutionV1::remaining_quote_capacity() const noexcept {
  if (!on_owner_thread() || !healthy() || !session_ || !session_->running) return {};
  const auto limit=std::min(evaluator_.history_limit(),
                            session_->strategy.max_sequence-session_->quote_base);
  return limit-evaluator_.seen_count();
}

InMemoryExecutionStatusV1 InMemoryExecutionV1::try_quote(
    const strategy_sim::NormalizedTopOfBookV1& quote,
    std::uint64_t evaluation_time_ns) noexcept {
  return decide(quote,evaluation_time_ns,nullptr);
}

InMemoryExecutionStatusV1 InMemoryExecutionV1::decide(
    const strategy_sim::NormalizedTopOfBookV1& quote,
    std::uint64_t evaluation_time_ns,MemoryRouteFactV1* request,bool child_allowed) noexcept {
  using Status=InMemoryExecutionStatusV1;
  using Queue=runtime::QueueStatusV1;
  using Decision=strategy_sim::QuoteDecisionStatusV1;
  using Risk=trading_sim::RiskOmsStatusV1;
  if (owner_!=std::this_thread::get_id()) return Status::WrongThread;
  if (!healthy()) return Status::Faulted;
  runtime::HotPathIoScopeV1 hot;
  if (bool(session_)!=bool(request)) return Status::Unavailable;
  const auto closed_writer=[&]() -> std::optional<Status> {
    if (session_->backlog.whole_generation_) return {};
    using Writer=ProtectedBacklogV1<Session::Delivery>::Writer;
    const auto state=session_->backlog.writer();
    if (state==Writer::Failed) return Status::SidecarFault;
    if (state==Writer::Stopped) return Status::SidecarStopped;
    return {};
  };
  auto input=quote;
  if (session_) {
    if (!session_->running || session_->isolated ||
        (session_->remote_guard && !session_->remote_guard->permits()) ||
        (session_->carry_block && session_->carry_block->load(std::memory_order_acquire)))
      return Status::ReconcileRequired;
    if (const auto stop=closed_writer()) return *stop;
    if (quote.trading_day.yyyymmdd!=session_->scope.trading_day ||
        quote.sequence<=session_->quote_base ||
        quote.sequence>session_->strategy.max_sequence ||
        quote.receive_time_ns<=session_->quote_barrier) return Status::Unavailable;
    input.sequence-=session_->quote_base;
  }
  const auto index=completed_.load(std::memory_order_relaxed);
  // Replays and gaps never append to the evaluator. Reserve before any
  // trading action. A continuous feed may still consume the book on denial.
  const bool next=input.sequence==evaluator_.seen_count()+1;
  const bool dense=session_ && session_->dense;
  if (next && (next_slot_==slots_.size() ||
               (dense && state_.risk_command_index_.size()>=state_.receipts_.size())))
    return Status::SlotsExhausted;
  // Only the next contiguous observation needs a new replay slot. Do not
  // overwrite old evidence, advance the feed watermark or reserve credits.
  if (next && session_ && evaluator_.seen_count()>=evaluator_.history_limit())
    return Status::QuoteCapacity;
  // All three times use the simulation clock. A fresh delivery can carry
  // an old book. Only new observations expire, never an exact replay.
  if (session_ && next &&
      (quote.exchange_time_ns<session_->quote_barrier ||
       quote.exchange_time_ns>evaluation_time_ns ||
       evaluation_time_ns-quote.exchange_time_ns>session_->strategy.max_age_ns)) {
    session_->isolated=true;
    return Status::ReconcileRequired;
  }
  const auto abort=[&] {
    return session_ ? session_->backlog.abort() : results_.abort_reserved()==Queue::Ok;
  };
  const auto fail=[&] {
    if (next) (void)abort();
    healthy_.store(false,std::memory_order_release);
    return Status::Faulted;
  };
  if (next) {
    if (session_) {
      if (!session_->backlog.reserve_new(session_->strategy.lots+3)) {
        // An impossible reservation is an internal invariant failure. Never
        // skip market data or reinterpret a fault as storage throttling.
        if (session_->backlog.whole_generation_) {
          healthy_.store(false,std::memory_order_release);
          return Status::Faulted;
        }
        if (const auto stop=closed_writer()) return *stop;
        if (!session_->consume_throttled_quotes) return Status::Backpressure;
        // No reservation is held. Validate continuity, freshness and replay
        // identity as usual, but never allocate a command or spend risk.
        const auto skipped=evaluator_.evaluate(input,evaluation_time_ns);
        if (skipped.status==Decision::NoSignal) return Status::NoSignal;
        if (skipped.status==Decision::Candidate && skipped.intent && child_allowed)
          return Status::QuoteSkipped;
        session_->isolated=true;
        return Status::ReconcileRequired;
      }
    } else {
      const auto reserved=results_.try_reserve();
      if (reserved==Queue::Full) return Status::Backpressure;
      if (reserved!=Queue::Ok) return fail();
    }
  }
  auto decision=evaluator_.evaluate(input,evaluation_time_ns);
  if (decision.status==Decision::ReplayCandidate ||
      decision.status==Decision::ReplayNoSignal) return Status::Replay;
  if (decision.status==Decision::NoSignal && abort())
    return Status::NoSignal;
  if (decision.status!=Decision::Candidate || !decision.intent || !next || !child_allowed) {
    if (!session_) return fail();
    // Bad market data must never disable execution reports or cancellation.
    if (next && !abort()) return fail();
    session_->isolated=true;
    return Status::ReconcileRequired;
  }

  // The broker's available balance already excludes current holds. A
  // final-cut recovery can budget only whole, fixed-size future commands.
  // Never add back a cancellation or a fill without a fresh funds cut.
  if (session_ && (session_->funded_submissions==0 || next_slot_>=session_->daily_grant)) {
    if (!abort()) return fail();
    if (!dense) ++next_slot_;
    return Status::RiskRejected;
  }
  const auto& slot=slots_[next_slot_];
  if (session_) decision.intent->intent_id+=session_->quote_base;
  const auto& intent=*decision.intent;
  const trading_sim::RiskOmsCommandV1 command{
      // Local refusals have unique receipt keys but own no external slot.
      dense ? intent.intent_id : slot.risk_command_id,
      dense ? intent.intent_id : slot.oms_command_id,intent,
      slot.order_id,slot.order_revision,slot.reservation_id};
  const auto prepared=state_.prepare_causal(command);
  if (prepared.status()==Risk::LimitExceeded || prepared.status()==Risk::NoCapacity) {
    if (state_.apply(prepared).status!=prepared.status() ||
        !abort()) return fail();
    if (!dense) ++next_slot_;
    return Status::RiskRejected;
  }
  if (prepared.status()!=Risk::Ready || !prepared.prospective_token()) {
    if (!session_ || !abort()) return fail();
    session_->isolated=true;
    return Status::ReconcileRequired;
  }
  const ems::RoutePlanV1 plan{
      slot.plan_id,intent.intent_id,intent.tenant_id,intent.account_id,
      command.order_id,command.order_revision,command.reservation_id,
      intent.venue_id,intent.instrument_id,intent.open_quantity_lots,
      *prepared.prospective_token(),intent.side,intent.limit_price_ticks,
      venue_session_id_};
  if (session_) {
    auto& route=(*session_->routes)[next_slot_];
    route.order.submit={0,MemoryRouteKindV1::Submit,plan,quote.sequence,0,
                        slot.event_id,0,0,plan.lots,0};
    if (state_.apply(prepared).status!=Risk::Applied ||
        !session_->backlog.publish(route.order.submit)) return fail();
    if (session_->funded_submissions) --*session_->funded_submissions;
    *request=route.order.submit;
    ++next_slot_;
    return Status::HandedOff;
  }
  // Sequence one belongs to the initial non-economic source event.
  const auto fill=gateway_sim::simulated_fill_v1(
      plan,stream_,index+2,slot.fill_event_id,slot.execution_id,
      venue_session_id_,plan.lots,plan.limit_price_ticks);
  if (!fill) return fail();
  const auto business=state_.apply(prepared);
  if (business.status!=Risk::Applied || !business.admission || !business.hold ||
      business.admission->token!=plan.risk_token) return fail();
  const auto trade=state_.prepare_trade({
      *fill,plan.plan_id,plan.expected_venue_session_id,plan.risk_token,plan.reservation_id,
      {stream_.tenant_id,stream_.producer_id,stream_.partition_key,stream_.epoch,slot.fill_event_id}});
  if (state_.apply_trade(trade)!=trading_sim::TradeApplyStatusV1::Applied) return fail();

  const auto position=state_.position_lots(scope_.tenant_id,scope_.account_id,scope_.instrument_id);
  const auto held=state_.reserved_lots(scope_);
  const auto order=state_.order_view(scope_.tenant_id,plan.order_id);
  if (!position || !held || !order ||
      results_.emplace_reserved(InMemoryExecutionResultV1{
          next_slot_+1,fill->envelope.producer_sequence,slot.event_id,plan.plan_id,
          business,*fill,*position,*held,order->executed,
          quote,evaluation_time_ns,plan,command})!=Queue::Ok ||
      results_.publish_reserved()!=Queue::Ok) return fail();
  ++next_slot_;
  completed_.store(index+1,std::memory_order_release);
  return Status::MemoryApplied;
}

} // namespace gtrader::execution_projection
