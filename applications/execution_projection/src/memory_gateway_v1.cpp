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
  return connect_gateway(venue,nullptr,std::move(directory),{},std::move(parents));
}

MemoryReceiverPermitV1 InMemoryExecutionV1::connect_gateway(
    SimulatedCounterV1& venue,const SimulatedCounterV1* claimed,
    std::shared_ptr<const CounterStrategyDirectoryV1> directory,
    std::vector<std::uint64_t> references,
    std::shared_ptr<const CounterParentAllocationV1> parents) {
  using State=SimulatedCounterV1::State;
  if (runtime::HotPathIoScopeV1::active() || !on_owner_thread() || !healthy() ||
      !session_ || session_->gateway || session_->isolated ||
      evaluator_.seen_count() ||
      (!claimed && (!session_->running || !session_->fresh || next_slot_ ||
                    session_->report_count)) ||
      (claimed && (session_->running || claimed->state_.load()!=State::Claimed ||
          session_->fresh ||
          claimed->scope_!=session_->scope || !session_->funded_submissions ||
          claimed->last_source_-1!=session_->report_count)) ||
      venue.scope_!=session_->scope || venue.max_lots_!=session_->maximum ||
      venue.orders_.size()<slots_.size() ||
      venue.facts_.size()<slots_.size()*(session_->strategy.lots+4)) return {};
  auto link=std::make_shared<MemoryGatewayV1>(session_id(),session_->initial_event,
                                               slots_.size(),session_->reports.size());
  if (directory && directory->range().pooled!=bool(parents)) return {};
  if (parents && (!directory || claimed || !parents->fits(*directory,session_->strategy.lots)))
    return {};
  if (directory) {
    if ((directory->range().dense && session_->undersized_order) ||
        !directory->range().matches(session_->scope,session_->config_version,
                                    session_->strategy.max_sequence,slots_)) return {};
    if (!claimed) references.resize(slots_.size());
    if (references.size()!=slots_.size()) return {};
    link->parents=std::move(parents);
    link->directory=std::move(directory);
    link->references=std::move(references);
  }
  if (link->requests.bind_producer()!=Queue::Ok) return {};
  // Complete cold binding before starting the receiver. One venue cannot
  // grant the outbound capability to two owners, even on the same thread.
  auto open=State::Open;
  if (!venue.state_.compare_exchange_strong(open,State::Busy)) return {};
  const bool unused=!venue.gateway_ && !venue.fact_count_ && !venue.required_orders_ &&
                    !venue.required_facts_ && venue.required_source_==1;
  if (unused) {
    if (claimed) {
      // Initialize the replacement's read model directly. No historic
      // request enters the outbound queue. Report slots remain immutable.
      for (const auto& fact:claimed->facts()) {
        if (!venue.append(fact)) {
          venue.state_.store(State::Invalid);
          return {};
        }
        if (fact.source_sequence)
          link->report_slots[fact.source_sequence-2]=venue.fact_count_-1;
      }
      link->query_bound=true;
      link->recovered_facts=venue.fact_count_;
      link->published.store(session_->report_count,std::memory_order_release);
    }
    // An empty account can already have a nonzero feed/time barrier.
    link->last_quote=session_->quote_base;
    link->quote_barrier=session_->quote_barrier;
    session_->dense=link->directory && link->directory->range().dense;
    link->facts=venue.storage_;
    venue.gateway_=link;
    session_->gateway=std::move(link);
  }
  venue.state_.store(State::Open);
  return MemoryReceiverPermitV1(unused ? session_id() : 0);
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
  const auto execute=[&] {
    if (!quote) return cancel(now_or_plan,id,request);
    // Check the next child only for a new trading decision. A quiet or
    // repeated quote must not require a new parent or consume its slot.
    const auto* link=session_ ? session_->gateway.get() : nullptr;
    const bool allowed=!link || !link->parents ||
        (input && link->parents->allows(next_slot_,input->instance,session_->strategy.lots));
    return decide(*quote,now_or_plan,&request,allowed);
  };
  if (!session_ || !session_->gateway) return input ? Status::Unavailable : execute();

  runtime::HotPathIoScopeV1 hot;
  auto& link=*session_->gateway;
  if (quote && (bool(input)!=bool(link.directory) ||
                (input && !link.directory->accepts(*input)))) return Status::Unavailable;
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
    result=execute();
    if (quote && (result==Status::HandedOff || result==Status::NoSignal ||
                  result==Status::RiskRejected)) {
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
    if (send ? (link.requests.emplace_reserved(request)!=Queue::Ok ||
                link.requests.publish_reserved()!=Queue::Ok)
             : link.requests.abort_reserved()!=Queue::Ok) {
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

bool SimulatedCounterV1::try_receive(Fact& received,std::uint64_t* reference) noexcept {
  received={};
  if (reference) *reference=0;
  runtime::HotPathIoScopeV1 hot;
  auto open=State::Open;
  if (!state_.compare_exchange_strong(open,State::Busy)) return false;
  const bool accepted=receive_owned(received,reference);
  state_.store(State::Open);
  return accepted;
}

bool SimulatedCounterV1::receive_owned(Fact& received,std::uint64_t* reference) noexcept {
  const auto* item=gateway_ && gateway_->on_receiver() && gateway_->sender_alive.load() &&
                   gateway_->turn.load()!=Turn::Lost ? gateway_->requests.front().value : nullptr;
  if (!item || bool(gateway_->directory)!=bool(reference)) return false;
  auto& link=*gateway_;
  const auto request=*item;
  const auto slot=reference ? request.plan.order_id-link.directory->range().first_order : 0;
  const bool valid=!reference || (slot<link.references.size() && link.references[slot]);
  const bool accepted=valid && append(request) && link.requests.discard_front()==Queue::Ok;
  if (accepted) {
    received=request;
    if (reference) *reference=link.references[slot];
  }
  else link.turn.store(Turn::Lost);
  return accepted;
}

} // namespace gtrader::execution_projection
