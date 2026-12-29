#include "memory_gateway_v1.hpp"
#include <gtrader/execution_projection/fenced_counter_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <algorithm>
#include <deque>

namespace gtrader::execution_projection {
namespace {
using Kind=MemoryRouteKindV1;
using Fact=MemoryRouteFactV1;
using Dispatch=CounterDispatchV1;

// Process-local cold identity. Reconstructing the receiver at the same
// address cannot revive a channel or cut, even with an identical epoch.
std::uint64_t next_receiver() noexcept {
  static std::atomic<std::uint64_t> highest{};
  auto id=highest.load(std::memory_order_relaxed);
  while (id!=UINT64_MAX) {
    if (highest.compare_exchange_weak(id,id+1,std::memory_order_relaxed)) return id+1;
  }
  return 0;
}
} // namespace

// Use the counter's existing turn for both admission and the actual effect.
// No interval exists between validating the channel and committing the entry
// in which a different thread could acknowledge revocation.
struct FencedCounterV1::Turn {
  using State=SimulatedCounterV1::State;
  std::atomic<State>& state;
  State observed{State::Open};
  explicit Turn(SimulatedCounterV1& counter) :state(counter.state_) {
    state.compare_exchange_strong(observed,State::Busy);
  }
  Turn(const Turn&)=delete;
  explicit operator bool() const noexcept { return observed==State::Open; }
  Dispatch refusal() const noexcept {
    return observed==State::Busy ? Dispatch::Busy : Dispatch::Rejected;
  }
  ~Turn() { if (*this) state.store(State::Open); }
};

FencedCounterV1::FencedCounterV1(MemoryScopeV1 scope,Word max_lots,
                                 std::size_t orders,std::size_t facts)
    :FencedCounterV1(scope,max_lots,orders,facts,{}) {}

FencedCounterV1::FencedCounterV1(MemoryScopeV1 scope,Word max_lots,
                                 std::size_t orders,std::size_t facts,
                                 std::span<const GroupIntentRangeV1> ranges)
    :venue_(scope,max_lots,orders,facts,{},ranges),receiver_(venue_.orders_.empty() ? 0 : next_receiver()) {
  window_.cancelled_at.resize(venue_.orders_.size());
}

bool FencedCounterV1::current(const Channel& channel) const noexcept {
  return active_ && channel.receiver_==receiver_ && channel.term_==term_;
}

FencedCounterV1::Cut::Cut(const FencedCounterV1& end) noexcept
    :scope(end.venue_.scope_),term(end.term_),last_quote(end.last_quote_),
     quote_barrier(std::max(end.venue_.quote_barrier_,end.last_feed_ns_)),
     receiver_ns(end.venue_.receiver_ns_),orders(end.venue_.order_count_),facts(end.venue_.fact_count_),
     position(end.venue_.position_),reserved(end.venue_.reserved_),
     isolated(end.isolated_),inspection_only(end.inspection_),receiver_(end.receiver_) {}

std::optional<std::uint64_t> FencedCounterV1::active_reserved(const Channel& channel) noexcept {
  Turn turn(venue_);
  if (!turn || !current(channel) || isolated_) return {};
  return venue_.reserved_;
}

std::uint64_t FencedCounterV1::protective_remaining(const Channel& bound,Word term,
    const MemoryScopeV1& source,const Fact& original,Word request,Word now) noexcept {
  runtime::HotPathIoScopeV1 hot;
  Turn turn(venue_);
  if (!turn || !current(bound) || term!=term_ || source!=venue_.scope_ || isolated_ ||
      inspection_ || venue_.gateway_ || now<venue_.receiver_ns_ || !request ||
      venue_.events_[0].find({request}) || (guard_ && !guard_->permits())) return 0;
  const auto slot=venue_.order_ids_.find({original.plan.order_id});
  if (!slot) return 0;
  const auto& order=venue_.orders_[*slot];
  if (order.submit!=original || (!order.accepted && !order.filled) ||
      order.cancel_request_id || order.cancelled || order.rejected ||
      order.filled>=original.plan.lots) return 0;
  // A positive observation grants no delivery or cancellation receipt.
  // try_command must recheck the channel and order inside its own turn.
  return original.plan.lots-order.filled;
}

bool FencedCounterV1::revoke(const Channel& prior) noexcept {
  if (runtime::HotPathIoScopeV1::active()) return false;
  Turn turn(venue_);
  if (!turn || !current(prior)) return false;
  active_=false;
  // A normal handoff is already retired. Emergency revocation also stops
  // the producer, including an offer that is still being published.
  if (auto* link=venue_.gateway_.get()) {
    using Phase=MemoryGatewayV1::Turn;
    auto phase=link->turn.load();
    while ((phase==Phase::Idle || phase==Phase::Offering) &&
           !link->turn.compare_exchange_weak(phase,Phase::Lost)) {}
  }
  return true;
}

std::optional<FencedCounterV1::Cut> FencedCounterV1::cut() noexcept {
  if (runtime::HotPathIoScopeV1::active()) return {};
  if (inspection_) return Cut(*this);
  Turn turn(venue_);
  if (!turn || !receiver_ || active_) return {};
  return Cut(*this);
}

FencedCounterV1::History::History(const FencedCounterV1& end) noexcept
    :cut(end),storage_(end.venue_.storage_) {}

std::optional<FencedCounterV1::History> FencedCounterV1::history() noexcept {
  if (runtime::HotPathIoScopeV1::active()) return {};
  if (inspection_) return History(*this);
  Turn turn(venue_);
  if (!turn || !receiver_ || !term_ || active_ || isolated_ || venue_.gateway_) return {};
  // Pin the fixed allocation together with the cut. Only the cold caller
  // traverses its prefix, after releasing the turn to late reports.
  return History(*this);
}

std::unique_ptr<FencedCounterV1> FencedCounterV1::inspect_archive(
    MemoryScopeV1 scope,Word limit,Word term,Word barrier,Word clock,
    std::span<const Fact> facts) {
  if (runtime::HotPathIoScopeV1::active() || !term || !barrier || !clock ||
      clock<barrier || facts.empty()) return {};
  const auto orders=std::ranges::count(facts,Kind::Submit,&Fact::kind);
  if (!orders) return {};
  auto result=std::make_unique<FencedCounterV1>(scope,limit,orders,facts.size());
  if (!result->receiver_) return {};
  auto& venue=result->venue_;
  // All entry points that can change live state require an Open turn.
  // Build the detached evidence privately, without installing a channel.
  venue.state_.store(SimulatedCounterV1::State::Fenced);
  result->inspection_=true;
  result->term_=term;
  venue.quote_barrier_=barrier;
  venue.receiver_ns_=clock;
  for (const auto& fact:facts) {
    if (fact.kind==Kind::Submit) {
      if (fact.quote_sequence<=result->last_quote_) return {};
      result->last_quote_=fact.quote_sequence;
    }
    if (result->append(fact)!=Dispatch::Applied) return {};
  }
  return result;
}

std::optional<FencedCounterV1::Channel> FencedCounterV1::activate(
    const Cut& verified,Word next_term,Word last_quote,Word quote_barrier,
    Word receiver_barrier_ns) noexcept {
  return activate_impl(verified,next_term,last_quote,quote_barrier,receiver_barrier_ns,{},0);
}

std::optional<FencedCounterV1::Channel> FencedCounterV1::activate_window(
    const Cut& verified,Word next_term,Word last_quote,Word quote_barrier,
    Word receiver_barrier_ns,std::shared_ptr<const WindowGuardV1> guard,Word first_order) noexcept {
  if (!guard || !first_order) return {};
  return activate_impl(verified,next_term,last_quote,quote_barrier,receiver_barrier_ns,
                       std::move(guard),first_order);
}

std::optional<FencedCounterV1::Channel> FencedCounterV1::activate_impl(
    const Cut& verified,Word next_term,Word last_quote,Word quote_barrier,
    Word receiver_barrier_ns,std::shared_ptr<const WindowGuardV1> guard,Word first_order) noexcept {
  if (runtime::HotPathIoScopeV1::active()) return {};
  Turn turn(venue_);
  if (!turn || !receiver_ || active_ || isolated_ || next_term<=term_ ||
      last_quote<last_quote_ || !quote_barrier || quote_barrier<verified.quote_barrier ||
      verified!=Cut(*this)) return {};
  if (guard_) {
    if (!guard || !guard->supersedes(*guard_) || first_order!=first_order_) return {};
  } else if (term_ && guard) return {};
  if (guard) {
    const auto& s=verified.scope;
    const auto& b=guard->binding();
    const WindowGuardV1::Binding expected{{s.tenant_id,s.account_id,s.venue_id,s.instrument_id,
        s.venue_session_id,s.producer_id,s.partition_key,s.epoch,s.trading_day,s.book_id,
        s.feed_id,s.feed_partition,s.feed_epoch,0,b[14]}};
    if (b!=expected || !b[14] || b[14]-1>UINT64_MAX-first_order ||
        venue_.gateway_ || !guard->permits()) return {};
    guard_=std::move(guard);
    first_order_=first_order;
  }
  return install(next_term,last_quote,quote_barrier,receiver_barrier_ns);
}

// Process-local direct receivers only. Hold every turn through the final
// mutation. Failure, including a competing report or controller, leaves all
// terms unchanged. Allocation and validation precede the first install.
std::vector<FencedCounterV1::Channel> FencedCounterV1::activate_group(
    std::span<const History> cuts,std::span<FencedCounterV1* const> receivers,
    Word next_term,Word now,bool working) {
  if (runtime::HotPathIoScopeV1::active() || cuts.empty() || cuts.size()!=receivers.size())
    return {};
  std::vector<Channel> channels;
  channels.reserve(cuts.size());
  std::deque<Turn> turns;
  for (std::size_t i=0;i<cuts.size();++i) {
    auto* end=receivers[i];
    const auto& cut=cuts[i].cut;
    if (!end || !cut.term || next_term<=cut.term || (!working && cut.reserved) || cut.isolated ||
        !cut.quote_barrier || now<cut.receiver_ns || now<cut.quote_barrier) return {};
    turns.emplace_back(end->venue_);
    if (!turns.back() || end->active_ || end->guard_ || end->venue_.gateway_ ||
        // Only daily recovery can attest the entire working set and a
        // separate finality cutoff for each cancelled residual. An active
        // grant closes exactly this verified prefix, never an unseen tail.
        (end->window_.held && (!working || (!cut.reserved && end->window_.held!=end->window_.late))) ||
        cut!=Cut(*end)) return {};
  }
  for (std::size_t i=0;i<cuts.size();++i) {
    const auto& cut=cuts[i].cut;
    channels.push_back(receivers[i]->install(next_term,cut.last_quote,now,now));
  }
  return channels;
}

FencedCounterV1::Channel FencedCounterV1::install(Word next_term,Word last_quote,
    Word quote_barrier,Word receiver_barrier_ns) noexcept {
  // A verified, unchanged cut ends the late-fill window for cancellations
  // already confirmed. Revocation or a failed activation alone cannot.
  window_.held-=window_.late;
  window_.late=0;
  window_.through=venue_.last_source_;
  term_=next_term;
  sparse_floor_=last_quote;
  last_quote_=last_quote;
  venue_.quote_barrier_=quote_barrier;
  venue_.observe(receiver_barrier_ns);
  active_=true;
  return Channel(receiver_,term_);
}

Dispatch FencedCounterV1::append(const Fact& fact) noexcept {
  const auto before=venue_.fact_count_;
  if (!venue_.append(fact,&window_)) {
    isolated_=true;
    return Dispatch::Rejected;
  }
  return venue_.fact_count_==before ? Dispatch::Replay : Dispatch::Applied;
}

Dispatch FencedCounterV1::try_command(const Channel& bound,Word claimed_term,
    const MemoryScopeV1& source,const Fact& command,
    const MemoryDispatchTimeV1& timing,Word now_ns) noexcept {
  return dispatch(bound,claimed_term,source,command,timing,now_ns,nullptr,0);
}

Dispatch FencedCounterV1::dispatch(const Channel& bound,Word claimed_term,
    const MemoryScopeV1& source,const Fact& command,const MemoryDispatchTimeV1& timing,
    Word now_ns,Word* recorded,Word reference,const CounterReferenceRangeV1* range) noexcept {
  runtime::HotPathIoScopeV1 hot;
  Turn turn(venue_);
  if (!turn) return turn.refusal();
  if (venue_.gateway_ || !current(bound) || claimed_term!=term_ || source!=venue_.scope_)
    return Dispatch::Fenced;
  venue_.observe(now_ns);
  if (range && !recorded) return Dispatch::Rejected;
  if (command.kind==Kind::CancelRequest) {
    if (recorded && *recorded!=reference) return Dispatch::Rejected;
    return append(command);
  }
  if (command.kind!=Kind::Submit) return Dispatch::Rejected;
  // Never extend a tick across terms. The venue validates disjoint intent
  // ranges and enforces one submit per intent even on a shared tick.
  const bool sibling=!venue_.group_intents_.empty() && !recorded && !range &&
      command.quote_sequence==last_quote_ && last_quote_>sparse_floor_ &&
      timing.receive_ns==tick_receive_ns_ && timing.exchange_ns==tick_exchange_ns_;
  if (command.quote_sequence<=last_quote_) {
    const auto prior=venue_.events_[0].find({command.event_id});
    if (prior && venue_.facts_[*prior]==command && (!recorded || *recorded==reference))
      return Dispatch::Replay;
    if (!sibling) {
      isolated_=true;
      return Dispatch::Rejected;
    }
  }
  // Inside the same turn as append/revoke. The old channel cannot use a
  // successor's term. Exact repeats and protective cancels need no new risk.
  if (guard_ && (!guard_->permits() || command.plan.order_id<first_order_ ||
      command.plan.order_id-first_order_>=guard_->binding()[14] ||
      venue_.order_count_>=guard_->binding()[14])) return Dispatch::Fenced;
  // An exact repeat has no new effect. Only fresh submits can create risk.
  if (isolated_ || !venue_.fresh(timing,now_ns)) {
    isolated_=true;
    return Dispatch::Isolated;
  }
  // The directory checked the encoding. Check the same sequence constraints
  // as cold replay here, inside the turn and after recognizing duplicates.
  if (range) {
    const auto count=venue_.order_count_;
    const auto order=command.plan.order_id;
    if (command.plan.risk_token!=count+1 ||
        (!range->dense && (order-range->first_order<sparse_floor_ ||
                          (count && order<=venue_.orders_[count-1].submit.plan.order_id)))) {
      isolated_=true;
      return Dispatch::Rejected;
    }
  }
  // Submit, acceptance, cancel request, cancel confirmation, and at most
  // one fill per lot. Subtract first so even an oversized request is safe.
  const auto available=venue_.facts_.size()-venue_.fact_count_-window_.held;
  if (available<4 || command.plan.lots>available-4) return Dispatch::Rejected;
  const auto result=append(command);
  if (result==Dispatch::Applied) {
    last_quote_=command.quote_sequence;
    last_feed_ns_=std::max(last_feed_ns_,timing.receive_ns);
    tick_receive_ns_=timing.receive_ns;
    tick_exchange_ns_=timing.exchange_ns;
    if (recorded) *recorded=reference;
  }
  return result;
}

Dispatch FencedCounterV1::receive(const Channel& channel,Word term,Word now_ns,
                                  Fact& command,Word& reference) noexcept {
  runtime::HotPathIoScopeV1 hot;
  Turn turn(venue_);
  if (!turn) return turn.refusal();
  auto* link=venue_.gateway_.get();
  if (!current(channel) || term!=term_ || !link || !link->on_receiver()) return Dispatch::Fenced;
  using Receive=SimulatedCounterV1::Receive;
  MemoryDispatchTimeV1 timing{};
  const auto result=venue_.receive_owned(now_ns,command,&reference,&timing,last_quote_,isolated_);
  if (result==Receive::Empty) return Dispatch::Busy;
  if (result!=Receive::Accepted) {
    isolated_=true;
    return result==Receive::Isolated ? Dispatch::Isolated : Dispatch::Rejected;
  }
  if (command.kind==Kind::Submit) {
    last_quote_=command.quote_sequence;
    last_feed_ns_=std::max(last_feed_ns_,timing.receive_ns);
  }
  return Dispatch::Applied;
}

Dispatch FencedCounterV1::try_report(const MemoryScopeV1& source,const Fact& fact) noexcept {
  return report(source,fact,nullptr,0);
}

Dispatch FencedCounterV1::report(const MemoryScopeV1& source,const Fact& report,
    const CounterParentAllocationV1* parents,Word first_order) noexcept {
  runtime::HotPathIoScopeV1 hot;
  Turn turn(venue_);
  if (!turn) return turn.refusal();
  if (source!=venue_.scope_) return Dispatch::Fenced;
  if (report.kind==Kind::Submit || report.kind==Kind::CancelRequest) return Dispatch::Rejected;
  if (const auto* link=venue_.gateway_.get()) {
    if (!active_ || !link->on_receiver()) return Dispatch::Fenced;
    const auto before=venue_.fact_count_;
    const auto result=venue_.record_owned(report);
    if (result==SimulatedCounterV1::Record::Recorded)
      return venue_.fact_count_==before ? Dispatch::Replay : Dispatch::Applied;
    if (result==SimulatedCounterV1::Record::Busy) return Dispatch::Busy;
    isolated_=true;
    return Dispatch::Rejected;
  }
  const auto result=append(report);
  // Direct leased commands have no owner applying reports. The first
  // nonintegral fill requires evidence. Account for it before closing new
  // risk, under the same turn. Replays and protection remain available.
  if (result==Dispatch::Applied && report.kind==Kind::Fill && parents &&
      !parents->exact_fill(report.plan.order_id-first_order,report.lots)) isolated_=true;
  return result;
}

} // namespace gtrader::execution_projection
