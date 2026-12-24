#include "memory_gateway_v1.hpp"

#include <gtrader/execution_projection/counter_parent_allocation_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

namespace gtrader::execution_projection {
namespace {
using Turn=MemoryGatewayV1::Turn;
using Queue=runtime::QueueStatusV1;
using Status=InMemoryExecutionStatusV1;
using Fact=MemoryRouteFactV1;
}

namespace {
bool valid_range(const CounterReferenceRangeV1& r) noexcept {
  // Intervals are disjoint by issuer policy. Prove injectivity inside
  // this block before multiplying. No alias from narrowing or wrapping.
  if (!r.config_version || !r.revision || !r.slots || !r.max_quote ||
      r.first_ref<100000000000ULL || r.first_ref>=1000000000000ULL ||
      !r.strategy_count || r.max_quote>(1000000000000ULL-r.first_ref)/r.stride()/r.strategy_count) return false;
  for (auto start:{r.first_event,r.first_order,r.first_plan,r.first_reservation})
    if (!start || r.slots-1>UINT64_MAX-start) return false;
  return true;
}
} // namespace

bool CounterReferenceRangeV1::matches(const MemoryScopeV1& expected,Word version,
    Word max_sequence,std::span<const InMemoryExecutionSlotV1> layout) const noexcept {
  if (runtime::HotPathIoScopeV1::active() || scope!=expected || version!=config_version ||
      max_sequence!=max_quote || layout.size()!=slots || !valid_range(*this)) return false;
  for (std::size_t i=0;i<layout.size();++i) {
    const auto& slot=layout[i];
    if (slot.event_id!=first_event+i || slot.order_id!=first_order+i ||
        slot.order_revision!=revision || slot.reservation_id!=first_reservation+i ||
        slot.plan_id!=first_plan+i) return false;
  }
  return true;
}

std::optional<std::uint64_t> CounterReferenceRangeV1::reference(
    const MemoryRouteFactV1& submit) const noexcept {
  if (strategy_count!=1 || dense || pooled) return {};
  return encode(submit,0);
}

std::optional<std::uint64_t> CounterReferenceRangeV1::encode(
    const MemoryRouteFactV1& submit,Word lane) const noexcept {
  const auto& p=submit.plan;
  if (!valid_range(*this) || lane>=strategy_count || submit.kind!=MemoryRouteKindV1::Submit ||
      !valid_memory_route_fact_v1(submit,scope,0,0) || p.order_id<first_order ||
      submit.quote_sequence>max_quote) return {};
  const auto index=p.order_id-first_order;
  if (index>=slots || index>=submit.quote_sequence || submit.event_id!=first_event+index ||
      p.plan_id!=first_plan+index || p.order_revision!=revision ||
      p.reservation_id!=first_reservation+index) return {};
  if (dense && p.risk_token!=index+1) return {};
  const auto ordinal=dense ? submit.quote_sequence-1 : (submit.quote_sequence-1)*slots+index;
  return first_ref+ordinal*strategy_count+lane;
}

MemoryReceiverPermitV1 InMemoryExecutionV1::bind_gateway(SimulatedCounterV1& venue,
    std::shared_ptr<const CounterStrategyDirectoryV1> directory,
    std::shared_ptr<const CounterParentAllocationV1> parents) {
  return connect_gateway(venue,false,std::move(directory),{},std::move(parents));
}

bool SimulatedCounterV1::reserve_blank(std::size_t orders,std::size_t facts) noexcept {
  auto open=State::Open;
  if (!state_.compare_exchange_strong(open,State::Busy)) return false;
  if (group_intents_.empty() && !gateway_ && !fact_count_ && !required_orders_ && !required_facts_ &&
      required_source_==1 && orders_.size()>=orders && facts_.size()>=facts) return true;
  state_.store(State::Open);
  return false;
}

MemoryReceiverPermitV1 InMemoryExecutionV1::connect_gateway(
    SimulatedCounterV1& venue,bool claimed,
    std::shared_ptr<const CounterStrategyDirectoryV1> directory,
    std::vector<std::uint64_t> references,
    std::shared_ptr<const CounterParentAllocationV1> parents) {
  using State=SimulatedCounterV1::State;
  if (runtime::HotPathIoScopeV1::active() || !on_owner_thread() || !healthy() ||
      !session_ || session_->gateway || session_->isolated ||
      evaluator_.seen_count() ||
      (!claimed && (!session_->running || !session_->fresh || next_slot_ ||
                    session_->report_count)) ||
      (claimed && (session_->running || venue.state_.load()!=State::Claimed ||
          session_->fresh ||
          !session_->funded_submissions || venue.last_source_-1!=session_->report_count)) ||
      venue.scope_!=session_->scope || venue.max_lots_!=session_->maximum) return {};
  auto link=std::make_shared<MemoryGatewayV1>(session_id(),session_->initial_event,
                                               slots_.size(),session_->reports.size(),
                                               session_->terminal_cancels && !claimed && !directory);
  link->routes=session_->routes;
  link->carry_block=session_->carry_block;
  link->remote_guard=session_->remote_guard;
  if (directory && directory->range().pooled!=bool(parents)) return {};
  if (parents && (!directory || !parents->fits(*directory,session_->strategy.lots)))
    return {};
  if (directory) {
    if ((directory->range().dense && session_->undersized_order) ||
        !directory->range().matches(session_->scope,session_->config_version,
                                    session_->strategy.max_sequence,slots_)) return {};
    if (!claimed) references.resize(slots_.size());
    if (references.size()!=slots_.size()) return {};
    link->parent_end=claimed ? 0 : slots_.size();
    link->parents=std::move(parents);
    link->directory=std::move(directory);
    link->references=std::move(references);
  }
  if (link->requests.bind_producer()!=Queue::Ok) return {};
  // Complete cold binding before starting the receiver. One venue cannot
  // grant the outbound capability to two owners, even on the same thread.
  if (claimed) {
    // Private staged book. All identities and account indexes are already
    // checked. Only the link's source-sequence lookup remains to be filled.
    for (std::size_t i=0;i<venue.fact_count_;++i) {
      const auto seq=venue.facts_[i].source_sequence;
      if (!seq) continue;
      if (seq<2 || seq-2>=link->report_slots.size()) return {};
      link->report_slots[seq-2]=i;
    }
    link->query_bound=true;
    link->recovered_facts=venue.fact_count_;
    link->published.store(session_->report_count,std::memory_order_release);
  } else if (!venue.reserve_blank(slots_.size(),slots_.size()*(session_->strategy.lots+4))) return {};
  link->last_quote=session_->quote_base;
  link->quote_barrier=session_->quote_barrier;
  // Preserve the floor even if this generation never binds a receiver.
  link->receiver_ns.store(venue.receiver_ns_,std::memory_order_relaxed);
  venue.quote_barrier_=session_->quote_barrier;
  session_->dense=link->directory && link->directory->range().dense;
  link->facts=venue.storage_;
  venue.gateway_=link;
  session_->gateway=std::move(link);
  if (!claimed) venue.state_.store(State::Open);
  return MemoryReceiverPermitV1(session_id());
}

InMemoryExecutionV1::~InMemoryExecutionV1() {
  if (session_ && session_->gateway) session_->gateway->sender_alive.store(false);
}

bool SimulatedCounterV1::bind_receiver(MemoryReceiverPermitV1 permit) noexcept {
  if (!permit || runtime::HotPathIoScopeV1::active()) return false;
  auto open=State::Open;
  if (!state_.compare_exchange_strong(open,State::Busy)) return false;
  const auto turn=gateway_ ? gateway_->turn.load() : Turn::Lost;
  const bool bound=gateway_ && permit.session_==gateway_->identity && !gateway_->receiver &&
      gateway_->sender!=std::this_thread::get_id() && gateway_->sender_alive.load() &&
      (turn==Turn::Idle || turn==Turn::Offering) &&
      gateway_->requests.bind_consumer()==Queue::Ok;
  if (bound) {
    // The first successfully bound session is unique across thread lifetimes.
    if (!MemoryGatewayV1::local_receiver) MemoryGatewayV1::local_receiver=permit.session_;
    gateway_->receiver=MemoryGatewayV1::local_receiver;
  }
  state_.store(State::Open);
  return bound;
}

// Cold recovery takes an exclusive turn. Do not clear an unrelated
// dispute, replay an abandoned request or resume over an unapplied report.
bool InMemoryExecutionV1::reserve_carry_reopen(SimulatedCounterV1& proof) noexcept {
  if (!on_owner_thread() || !healthy() || !session_ || !session_->running ||
      session_->isolated || !session_->gateway || !session_->carry_block ||
      !session_->carry_block->load() || !proof.fenced() || proof.scope()!=session_->scope ||
      proof.max_lots()!=session_->maximum || proof.reserved_lots()!=reserved_lots() ||
      proof.position_lots()!=position_lots()) return false;
  auto& link=*session_->gateway;
  auto idle=Turn::Idle;
  if (!link.turn.compare_exchange_strong(idle,Turn::Offering)) return false;
  const auto count=link.issued+session_->report_count;
  if (link.disputed.load() || link.conflict || link.requests.pending() ||
      link.published.load()!=session_->report_count || !link.facts ||
      count>link.facts->size() || proof.facts().size()!=count ||
      !std::equal(proof.facts().begin(),proof.facts().end(),link.facts->begin()) ||
      !proof.claim_recovery()) {
    release_carry_reopen(false);
    return false;
  }
  return true;
}

void InMemoryExecutionV1::release_carry_reopen(bool enabled) noexcept {
  auto& link=*session_->gateway;
  if (enabled) link.carry_block->store(false,std::memory_order_release);
  auto held=Turn::Offering;
  if (!link.turn.compare_exchange_strong(held,Turn::Idle)) link.carry_block->store(true);
}

bool InMemoryExecutionV1::retire_gateway() noexcept {
  if (!on_owner_thread() || !session_ || !session_->gateway) return false;
  auto& link=*session_->gateway;
  auto idle=Turn::Idle;
  if (!link.turn.compare_exchange_strong(idle,Turn::Offering)) return false;
  const bool drained=!link.requests.pending() &&
      link.published.load(std::memory_order_acquire)==session_->report_count;
  auto offering=Turn::Offering;
  return link.turn.compare_exchange_strong(offering,drained ? Turn::Retired : Turn::Idle)
      && drained;
}

Status InMemoryExecutionV1::try_route(const strategy_sim::NormalizedTopOfBookV1& quote,
    std::uint64_t now,Fact& request) noexcept {
  return offer(&quote,now,0,request);
}

Status InMemoryExecutionV1::try_route(const strategy_sim::NormalizedTopOfBookV1& quote,
    std::uint64_t now,Fact& request,const CounterStrategyInputV1& input) noexcept {
  return offer(&quote,now,0,request,&input);
}

Status InMemoryExecutionV1::try_cancel(std::uint64_t plan,std::uint64_t id,Fact& request) noexcept {
  return offer(nullptr,plan,id,request);
}

Status InMemoryExecutionV1::offer(const strategy_sim::NormalizedTopOfBookV1* quote,
    std::uint64_t now_or_plan,std::uint64_t id,Fact& request,
    const CounterStrategyInputV1* input) noexcept {
  request={};
  if (!on_owner_thread()) return Status::WrongThread;
  if (session_ && session_->query_only) return Status::Unavailable;
  const Fact* original=nullptr;
  const auto execute=[&] {
    if (!quote) return cancel(now_or_plan,id,request,original);
    // Check the next child only for a new trading decision. A quiet or
    // repeated quote must not require a new parent or consume its slot.
    const auto* link=session_ ? session_->gateway.get() : nullptr;
    const bool allowed=!link || !link->parents ||
        (input && next_slot_<link->parent_end &&
         link->parents->allows(next_slot_,input->instance,session_->strategy.lots));
    return decide(*quote,now_or_plan,&request,allowed);
  };
  if (!session_ || !session_->gateway) return input ? Status::Unavailable : execute();

  runtime::HotPathIoScopeV1 hot;
  auto& link=*session_->gateway;
  if (quote && (bool(input)!=bool(link.directory) ||
                (input && !link.directory->accepts(*input)))) return Status::Unavailable;
  // A queued report can defer evaluation. Remember elapsed time even
  // when this attempt cannot take the turn. Replays and cancels are not
  // new observations and cannot advance this clock.
  if (quote && quote->sequence>session_->quote_base &&
      quote->sequence-session_->quote_base==evaluator_.seen_count()+1 &&
      quote->trading_day.yyyymmdd==session_->scope.trading_day &&
      quote->source==session_->strategy.source) {
    if (now_or_plan<session_->evaluation_floor) {
      session_->isolated=true;
      return Status::ReconcileRequired;
    }
    session_->evaluation_floor=now_or_plan;
  }
  auto idle=Turn::Idle;
  if (!link.turn.compare_exchange_strong(idle,Turn::Offering))
    return idle==Turn::Reporting ? Status::Backpressure : Status::Unavailable;

  // Reserve before consuming a quote or changing Risk/OMS. The receiver
  // never waits for this turn. Pending reports must be applied first.
  if (link.conflict || link.disputed.load()) {
    if (link.conflict && !session_->first_anomaly) session_->first_anomaly=link.conflict;
    session_->isolated=true;
  }
  Status result=Status::Backpressure;
  if (link.published.load(std::memory_order_acquire)==session_->report_count &&
      link.requests.try_reserve()==Queue::Ok) {
    // The evaluator can consume a valid observation even when a parent
    // mandate bars the resulting decision. Never let a later grant reuse it.
    const auto observed=evaluator_.seen_count();
    result=execute();
    if (quote && evaluator_.seen_count()!=observed) {
      link.last_quote=quote->sequence;
      link.quote_barrier=quote->receive_time_ns;
    }
    const bool send=result==Status::HandedOff || result==Status::CancelRequested;
    if (send && link.directory) {
      const auto slot=request.plan.order_id-link.directory->range().first_order;
      bool valid=slot<link.references.size();
      if (valid && input) {
        const auto ref=link.directory->reference(request,input->index,input->instance);
        valid=ref && !link.references[slot];
        if (valid) link.references[slot]=*ref;
      } else if (valid) valid=link.references[slot]!=0;
      if (!valid) {
        (void)link.requests.abort_reserved();
        link.turn.store(Turn::Lost);
        session_->isolated=true;
        request={};
        return Status::ReconcileRequired;
      }
    }
    MemoryDispatchTimeV1 timing{};
    if (send && quote)
      timing={quote->exchange_time_ns,quote->receive_time_ns,now_or_plan,
              session_->strategy.max_age_ns};
    const auto enqueue=[&] {
      // The owner never reuses a route. Only its immutable submit crosses
      // threads, never the mutable status, balances or cancel state.
      if (quote) original=&(*session_->routes)[next_slot_-1].order.submit;
      if (!original || link.issued>=link.commands.size()) return false;
      auto& command=link.commands[link.issued++];
      command={original,request.cancel_request_id,timing};
      return link.requests.emplace_reserved(&command)==Queue::Ok &&
             link.requests.publish_reserved()==Queue::Ok;
    };
    if (send ? !enqueue() : link.requests.abort_reserved()!=Queue::Ok) {
      link.turn.store(Turn::Lost);
      session_->isolated=true;
      request={};
      return Status::Faulted;
    }
  }
  auto offering=Turn::Offering;
  if (!link.turn.compare_exchange_strong(offering,Turn::Idle)) {
    session_->isolated=true;
    request={};
    return Status::ReconcileRequired;
  }
  return result;
}

SimulatedCounterV1::~SimulatedCounterV1() {
  if (!gateway_) return;
  // A retired link may be under cold comparison. Do not disturb its turn.
  auto turn=gateway_->turn.load();
  while (turn!=Turn::Retired && turn!=Turn::Closed &&
         !gateway_->turn.compare_exchange_weak(turn,Turn::Gone)) {}
}

SimulatedCounterV1::Receive SimulatedCounterV1::try_receive(std::uint64_t now_ns,Fact& received,
    std::uint64_t* reference,MemoryDispatchTimeV1* origin) noexcept {
  received={};
  if (reference) *reference=0;
  if (origin) *origin={};
  runtime::HotPathIoScopeV1 hot;
  auto open=State::Open;
  if (!state_.compare_exchange_strong(open,State::Busy))
    return open==State::Busy ? Receive::Busy : Receive::Rejected;
  const auto result=receive_owned(now_ns,received,reference,origin,0,false);
  state_.store(State::Open);
  return result;
}

SimulatedCounterV1::Receive SimulatedCounterV1::receive_owned(std::uint64_t now_ns,
    Fact& received,std::uint64_t* reference,MemoryDispatchTimeV1* origin,
    std::uint64_t last_quote,bool isolated) noexcept {
  if (!gateway_ || !gateway_->on_receiver() || !gateway_->sender_alive.load())
    return Receive::Rejected;
  const auto phase=gateway_->turn.load();
  if (phase==Turn::Lost) return Receive::Rejected;
  // Only drained links can retire. A stale poll must not move the floor
  // after retirement, including while the next bind is being retried.
  if (phase==Turn::Retired || phase==Turn::Closed) return Receive::Empty;
  if (now_ns>receiver_ns_) {
    observe(now_ns);
    if (gateway_->query_bound) gateway_->receiver_ns.store(now_ns,std::memory_order_release);
  }
  const auto* head=gateway_->requests.front().value;
  if (!head) return Receive::Empty;
  const auto* item=*head;
  if (bool(gateway_->directory)!=bool(reference)) return Receive::Rejected;
  auto& link=*gateway_;
  const auto request=item->fact();
  const auto timing=item->timing;
  // A later quote can already have advanced the producer's feed watermark.
  // Check the immutable time of this offer, never that moving watermark.
  using Kind=MemoryRouteKindV1;
  if ((request.kind==Kind::Submit && (isolated || link.disputed.load() ||
          (link.remote_guard && !link.remote_guard->permits()) ||
          (link.carry_block && link.carry_block->load(std::memory_order_acquire)) ||
          link.conflict || request.quote_sequence<=last_quote || !fresh(timing,now_ns))) ||
      (request.kind==Kind::CancelRequest && !plans_.find({request.plan.plan_id}))) {
    // Retire only the delivery. The owner keeps its evidence and exposure.
    // Cancels of accepted orders and their reports must be able to follow.
    link.disputed.store(true);
    if (link.requests.discard_front()==Queue::Ok) return Receive::Isolated;
    link.turn.store(Turn::Lost);
    return Receive::Rejected;
  }
  const auto slot=reference ? request.plan.order_id-link.directory->range().first_order : 0;
  const bool valid=!reference || (slot<link.references.size() && link.references[slot]);
  const bool accepted=valid && append(request) && link.requests.discard_front()==Queue::Ok;
  if (accepted) {
    received=request;
    if (reference) *reference=link.references[slot];
    if (origin) *origin=timing;
  }
  else link.turn.store(Turn::Lost);
  return accepted ? Receive::Accepted : Receive::Rejected;
}

} // namespace gtrader::execution_projection
