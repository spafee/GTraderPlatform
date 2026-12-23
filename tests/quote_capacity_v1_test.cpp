#ifdef NDEBUG
#undef NDEBUG
#endif
#include "in_memory_execution_fixture.hpp"
#include <gtrader/execution_projection/counter_strategy_directory_v1.hpp>

#include <array>
#include <cassert>
#include <optional>
#include <span>
#include <thread>

namespace gtrader::test {
extern thread_local bool count_owner_allocations;
extern thread_local std::size_t owner_allocations,owner_deallocations;
}

namespace {
using namespace gtrader;
using namespace execution_projection;
using Receive=SimulatedCounterV1::Receive;
using Owner=InMemoryExecutionV1;
using Status=InMemoryExecutionStatusV1;
using Fact=MemoryRouteFactV1;
using Kind=MemoryRouteKindV1;
using Word=std::uint64_t;
constexpr MemoryScopeV1 scope{1,10,7,99,31,90,7,42,20241128,300,20,3,7};
constexpr CounterQueryScopeV1 account{1,10,7,99,20241128,31,90,7,42};

struct Probe {
  Probe() {
    assert(!test::count_owner_allocations);
    test::owner_allocations=test::owner_deallocations=0;
    test::count_owner_allocations=true;
  }
  ~Probe() {
    test::count_owner_allocations=false;
    assert(!test::owner_allocations && !test::owner_deallocations);
  }
};

struct Fixture : test::MemoryFixture {
  auto session(std::optional<std::size_t> capacity={},std::size_t backlog=16,
               std::size_t slot_count=count) const {
    return Owner(this->scope,4,stream,31,initial,orders,std::span(slots).first(slot_count),
                 backlog,strategy,reference,MemoryProtectionV1{20241128,0,0,73,capacity}.as_storage_control());
  }
  auto quiet(Word q) const {
    auto book=quote(q);
    book.ask_ticks=105;
    return book;
  }
};

void start(Owner& owner) {
  SimulatedCounterV1 empty(scope,4,1,1);
  assert(owner.healthy() && !owner.remaining_quote_capacity());
  assert(empty.fence_and_close({0,0,1,0,account}));
  assert(owner.start_empty(empty,99)==MemoryRecoveryV1::Ready);
}

void policy_and_access() {
  Fixture f;
  auto plain=f.make();
  assert(plain.healthy() && !plain.remaining_quote_capacity());
  assert(!f.session(0).healthy() && !f.session(f.strategy.max_sequence+1).healthy());
  assert(!f.session(SIZE_MAX).healthy());

  for (const bool explicit_limit:{false,true}) {
    const auto max=f.strategy.max_sequence;
    auto o=f.session(explicit_limit ? std::optional<std::size_t>{max} : std::nullopt);
    start(o);
    std::thread stranger([&] {
      Fact ignored{};
      assert(!o.remaining_quote_capacity());
      assert(o.try_route(f.quote(1),105,ignored)==Status::WrongThread);
    });
    stranger.join();
    Probe probe;
    Fact out{};
    for (Word q=1;q<=max;++q) {
      assert(o.remaining_quote_capacity()==max-q+1);
      assert(o.try_route(f.quiet(q),104+q,out)==Status::NoSignal);
    }
    // Here the next quote lies outside the global range as well.
    assert(o.remaining_quote_capacity()==0);
    assert(o.try_route(f.quote(max+1),105+max,out)==Status::Unavailable);
    assert(o.try_route(f.quiet(1),1000,out)==Status::Replay);
    assert(!o.pending() && o.healthy());
  }
}

void bounded_evaluator() {
  using Decision=strategy_sim::QuoteDecisionStatusV1;
  Fixture f;
  strategy_sim::InMemoryQuoteEvaluatorV1 evaluator(f.strategy,f.reference);
  // Reserving less before the first quote need not shrink the underlying vector.
  assert(evaluator.preallocate_history() && evaluator.preallocate_history(1));
  assert(evaluator.history_limit()==1);
  Probe probe;
  assert(evaluator.evaluate(f.quote(1),105).status==Decision::Candidate);
  assert(evaluator.evaluate(f.quote(1),0).status==Decision::ReplayCandidate);
  const auto excess=evaluator.evaluate(f.quote(2),106);
  assert(excess.status==Decision::Unavailable &&
         excess.reason==strategy_sim::QuoteDecisionReasonV1::RangeExceeded);
  assert(!evaluator.healthy() && evaluator.seen_count()==1);
}

void backpressure_preserves_last_slot() {
  Fixture f;
  auto o=f.session(2,10);
  start(o);
  Probe probe;
  Fact sent{},out{};
  assert(o.try_route(f.quote(1),105,sent)==Status::HandedOff);
  assert(o.remaining_quote_capacity()==1 && o.protected_slots()==7);
  out=sent;
  assert(o.try_route(f.quote(2),106,out)==Status::Backpressure && out==Fact{});
  assert(o.try_route(f.quote(1),111,out)==Status::Replay);
  assert(o.remaining_quote_capacity()==1 && o.pending()==1 && o.reserved_lots()==4);

  const Fact reject{0,Kind::Rejected,sent.plan,1,2,702};
  assert(o.try_report(scope,reject)==Status::ReportApplied);
  assert(o.remaining_quote_capacity()==1 && !o.protected_slots());
  // A changed retry is valid only because the first attempt was never admitted.
  assert(o.try_route(f.quiet(2),107,out)==Status::NoSignal);
  assert(o.remaining_quote_capacity()==0 && o.pending()==2);
  assert(o.try_route(f.quote(3),108,out)==Status::QuoteCapacity);
  assert(o.try_route(f.quiet(2),120,out)==Status::Replay);
  assert(o.try_route(f.quote(2),120,out)==Status::ReconcileRequired);
  assert(o.try_route(f.quote(3),108,out)==Status::ReconcileRequired);
}

void continuous_quotes_under_pressure() {
  for (int fault=0;fault<4;++fault) {
    Fixture f;
    MemoryProtectionV1 policy=MemoryProtectionV1{20241128,1,0,73,4}.as_storage_control();
    policy.consume_throttled_quotes=true;
    Owner owner(f.scope,4,f.stream,31,f.initial,f.orders,f.slots,16,f.strategy,f.reference,policy);
    start(owner);
    Probe probe;
    Fact sent{},out{};
    assert(owner.try_route(f.quote(1),105,sent)==Status::HandedOff && owner.throttled());
    assert(owner.try_route(f.quote(2),106,out)==Status::QuoteSkipped && out==Fact{});
    assert(owner.try_route(f.quiet(3),107,out)==Status::NoSignal && out==Fact{});
    assert(owner.remaining_quote_capacity()==1 && owner.pending()==1 &&
           owner.reserved_lots()==4 && owner.protected_slots()==7);
    auto next=f.quote(4);
    if (fault==1) next=f.quote(5);            // real gap
    if (fault==2) next=f.quiet(2);            // same sequence, different book
    if (fault==3) ++next.source.feed;
    if (fault) {
      assert(owner.try_route(next,109,out)==Status::ReconcileRequired && out==Fact{});
      assert(owner.try_route(f.quote(4),110,out)==Status::ReconcileRequired);
    } else {
      assert(owner.try_route(next,109,out)==Status::QuoteSkipped && out==Fact{});
      assert(owner.try_route(f.quote(5),110,out)==Status::QuoteCapacity && out==Fact{});
      assert(owner.try_route(next,120,out)==Status::Replay && out==Fact{});
    }
    assert(owner.try_report(scope,{0,Kind::Rejected,sent.plan,1,2,702})==Status::ReportApplied);
    // Rejection releases report credits. Reconciliation owns the risk release.
    assert(owner.reserved_lots()==4 && !owner.protected_slots() && owner.pending()==2);
  }
}

void other_boundaries_take_precedence() {
  Fixture f;
  auto one=f.session(1,16,1);
  auto gap=f.session(1);
  start(one);
  start(gap);
  Probe probe;
  Fact out{};
  assert(one.try_route(f.quote(1),105,out)==Status::HandedOff);
  assert(one.try_route(f.quote(2),106,out)==Status::SlotsExhausted && out==Fact{});
  assert(one.try_route(f.quote(1),120,out)==Status::Replay);
  assert(gap.try_route(f.quiet(1),105,out)==Status::NoSignal);
  assert(gap.try_route(f.quote(3),107,out)==Status::ReconcileRequired);
  assert(gap.try_route(f.quote(2),106,out)==Status::ReconcileRequired);
}

void cancel_after_slot_exhaustion() {
  Fixture f;
  auto owner=f.session(4,16,1);
  start(owner);
  Probe probe;
  Fact sent{},out{};
  assert(owner.try_route(f.quote(1),105,sent)==Status::HandedOff);
  assert(owner.try_route(f.quote(2),106,out)==Status::SlotsExhausted && out==Fact{});
  assert(owner.remaining_quote_capacity()==3 && owner.reserved_lots()==4);
  assert(owner.try_cancel(86,91,out)==Status::CancelRequested);
  assert(owner.try_cancel(86,91,out)==Status::Replay && out==Fact{});
  for (const auto& report:std::array{
      Fact{0,Kind::Accepted,sent.plan,1,2,702},
      Fact{0,Kind::Fill,sent.plan,1,3,703,603,0,1,99},
      Fact{0,Kind::Cancelled,sent.plan,1,4,704,0,91,3},
      Fact{0,Kind::Fill,sent.plan,1,5,705,605,0,3,99}}) {
    assert(owner.try_report(scope,report)==Status::ReportApplied);
    assert(owner.try_report(scope,report)==Status::Replay);
  }
  assert(owner.position_lots()==4 && owner.reserved_lots()==0 && !owner.protected_slots());
  assert(owner.try_route(f.quote(2),108,out)==Status::SlotsExhausted && out==Fact{});
  assert(owner.remaining_quote_capacity()==3 && owner.pending()==6 && owner.healthy());
}

void in_flight_at_capacity(bool dense) {
  Fixture f;
  auto o=f.session(3);
  start(o);
  SimulatedCounterV1 venue(scope,4,64,512);
  constexpr CounterStrategyInputV1 source{0,{11,101,4}};
  const CounterReferenceRangeV1 range{scope,73,100000000000ULL,64,
      f.strategy.max_sequence,301,902,1,802,86,1,dense};
  const auto directory=CounterStrategyDirectoryV1::make(range,3,7,
      std::array{source.instance},f.slots);
  const auto permit=o.bind_gateway(venue,directory);
  assert(directory && permit);
  Fact sent{},cancel{},out{};
  {
    Probe probe;
    assert(o.try_route(f.quiet(1),105,out,source)==Status::NoSignal);
    assert(o.remaining_quote_capacity()==2);
    assert(o.try_route(f.quote(2),106,sent,source)==Status::HandedOff);
    assert(o.remaining_quote_capacity()==1 && sent.quote_sequence==2);
    assert(o.try_route(f.quote(3),107,out,source)==Status::RiskRejected);
    assert(o.remaining_quote_capacity()==0);
    out=sent;
    assert(o.try_route(f.quote(4),108,out,source)==Status::QuoteCapacity && out==Fact{});
    assert(o.try_route(f.quiet(4),108,out,source)==Status::QuoteCapacity);
    assert(o.try_route(f.quiet(1),200,out,source)==Status::Replay);
    assert(o.try_route(f.quote(2),200,out,source)==Status::Replay);
    assert(o.try_route(f.quote(3),200,out,source)==Status::Replay);
    assert(o.remaining_quote_capacity()==0 && o.pending()==1 && !o.delivered());
    assert(o.reserved_lots()==4 && o.protected_slots()==7 && !o.completed_commands());
    assert(o.try_cancel(86,91,cancel)==Status::CancelRequested);
    assert(o.try_cancel(86,91,out)==Status::Replay && out==Fact{});
  }
  const std::array reports{
      Fact{0,Kind::Accepted,sent.plan,2,2,702},
      Fact{0,Kind::Fill,sent.plan,2,3,703,603,0,1,99},
      Fact{0,Kind::Cancelled,sent.plan,2,4,704,0,91,3},
      Fact{0,Kind::Fill,sent.plan,2,5,705,605,0,3,99}};
  std::thread receiver([&] {
    assert(venue.bind_receiver(permit));
    Probe probe;
    Fact got{};
    Word ref{};
    const auto expected=range.first_ref+(dense ? 1 : range.slots);
    assert(venue.try_receive(109,got,&ref)==Receive::Accepted && got==sent && ref==expected);
    assert(venue.try_receive(110,got,&ref)==Receive::Accepted && got==cancel && ref==expected);
    assert(venue.try_receive(111,got,&ref)==Receive::Empty && !ref);
    for (const auto& report:reports) assert(venue.record(scope,report));
  });
  receiver.join();
  {
    Probe probe;
    // Unapplied venue reports still have priority over a quote refusal.
    assert(o.try_route(f.quote(4),108,out,source)==Status::Backpressure);
    for (const auto& report:reports) {
      assert(o.try_report(scope,report)==Status::ReportApplied);
      assert(o.try_report(scope,report)==Status::Replay);
      assert(o.remaining_quote_capacity()==0);
    }
    assert(o.try_route(f.quote(4),108,out,source)==Status::QuoteCapacity);
    assert(o.try_route(f.quote(2),200,out,source)==Status::Replay);
    auto conflict=f.quiet(1);
    ++conflict.bid_lots;
    assert(o.try_route(conflict,200,out,source)==Status::ReconcileRequired);
    assert(o.pending()==6 && !o.delivered() && !o.protected_slots() && o.healthy());
    assert(o.completed_commands()==1 && o.position_lots()==4 && o.reserved_lots()==0);
  }
  assert(o.retire_gateway() && venue.orders().size()==1 && venue.facts().size()==6);
}
} // namespace

int main() {
  policy_and_access();
  bounded_evaluator();
  backpressure_preserves_last_slot();
  continuous_quotes_under_pressure();
  other_boundaries_take_precedence();
  cancel_after_slot_exhaustion();
  in_flight_at_capacity(false);
  in_flight_at_capacity(true);
}
