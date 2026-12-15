#include <gtrader/execution_projection/in_memory_execution_v1.hpp>
#include <gtrader/gateway_sim/simulated_fill_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <set>
#include <utility>

namespace gtrader::execution_projection {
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
    strategy_sim::StrategyIntentConfigV1 strategy,contracts::MarketReferenceV1 reference)
    :scope_(scope),stream_(stream),venue_session_id_(venue_session_id),
     evaluator_(strategy,std::move(reference)),
     state_(1,orders.size(),slots.size(),slots.size(),slots.size(),1,slots.size(),1),
     results_(queue_capacity) {
  if (!state_.healthy() || !results_.valid() || !venue_session_id || slots.empty() ||
      strategy.lots>static_cast<std::uint64_t>(INT64_MAX)/slots.size() ||
      !initial_source.valid() || !stream.epoch ||
      stream.tenant_id!=scope.tenant_id ||
      initial_source.tenant_id!=stream.tenant_id ||
      initial_source.partition_key!=stream.partition_key ||
      initial_source.producer_id!=stream.producer_id ||
      initial_source.producer_sequence!=1 ||
      strategy.source.tenant!=scope.tenant_id || strategy.account!=scope.account_id ||
      strategy.instrument!=scope.instrument_id || !evaluator_.preallocate_history() ||
      !state_.preload_limit(scope,max_lots)) return;
  for (const auto& order:orders)
    if (order.tenant!=scope.tenant_id || order.account!=scope.account_id ||
        order.instrument!=scope.instrument_id || !state_.preload_order(order)) return;

  std::set<std::uint64_t> events,risks,oms_commands,reservations,plans,
      fills{initial_source.event_id},executions;
  slots_.reserve(slots.size());
  for (const auto& slot:slots) {
    if (!slot.event_id || !slot.risk_command_id || !slot.oms_command_id ||
        !slot.order_id || !slot.order_revision || !slot.reservation_id ||
        !slot.plan_id || !slot.fill_event_id || !slot.execution_id ||
        !events.insert(slot.event_id).second || !risks.insert(slot.risk_command_id).second ||
        !oms_commands.insert(slot.oms_command_id).second ||
        !reservations.insert(slot.reservation_id).second ||
        !plans.insert(slot.plan_id).second || !fills.insert(slot.fill_event_id).second ||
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

InMemoryExecutionStatusV1 InMemoryExecutionV1::try_quote(
    const strategy_sim::NormalizedTopOfBookV1& quote,
    std::uint64_t evaluation_time_ns) noexcept {
  using Status=InMemoryExecutionStatusV1;
  using Queue=runtime::QueueStatusV1;
  using Decision=strategy_sim::QuoteDecisionStatusV1;
  using Risk=trading_sim::RiskOmsStatusV1;
  if (owner_!=std::this_thread::get_id()) return Status::WrongThread;
  if (!healthy()) return Status::Faulted;
  runtime::HotPathIoScopeV1 hot;
  const auto index=completed_.load(std::memory_order_relaxed);
  // Replays and gaps never append to the evaluator. For a new observation
  // reserve downstream space before the evaluator can remember the quote.
  const bool next=quote.sequence==evaluator_.seen_count()+1;
  if (next && next_slot_==slots_.size()) return Status::SlotsExhausted;
  const auto reserved=next ? results_.try_reserve() : Queue::NoReservation;
  if (reserved==Queue::Full) return Status::Backpressure;
  const auto fail=[&] {
    if (reserved==Queue::Ok) (void)results_.abort_reserved();
    healthy_.store(false,std::memory_order_release);
    return Status::Faulted;
  };
  if (next && reserved!=Queue::Ok) return fail();
  const auto decision=evaluator_.evaluate(quote,evaluation_time_ns);
  if (decision.status==Decision::ReplayCandidate ||
      decision.status==Decision::ReplayNoSignal) return Status::Replay;
  if (decision.status==Decision::NoSignal && results_.abort_reserved()==Queue::Ok)
    return Status::NoSignal;
  if (decision.status!=Decision::Candidate || !decision.intent || !next) return fail();

  const auto& slot=slots_[next_slot_];
  const auto& intent=*decision.intent;
  const trading_sim::RiskOmsCommandV1 command{
      slot.risk_command_id,slot.oms_command_id,intent,
      slot.order_id,slot.order_revision,slot.reservation_id};
  const auto prepared=state_.prepare_causal(command);
  if (prepared.status()==Risk::LimitExceeded || prepared.status()==Risk::NoCapacity) {
    if (state_.apply(prepared).status!=prepared.status() ||
        results_.abort_reserved()!=Queue::Ok) return fail();
    ++next_slot_;
    return Status::RiskRejected;
  }
  if (prepared.status()!=Risk::Ready || !prepared.prospective_token()) return fail();
  const ems::RoutePlanV1 plan{
      slot.plan_id,intent.intent_id,intent.tenant_id,intent.account_id,
      command.order_id,command.order_revision,command.reservation_id,
      intent.venue_id,intent.instrument_id,intent.open_quantity_lots,
      *prepared.prospective_token(),intent.side,intent.limit_price_ticks,
      venue_session_id_};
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
