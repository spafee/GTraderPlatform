#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>

#include <gtrader/execution_projection/simulated_counter_v1.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <thread>

namespace {
using namespace gtrader;
using namespace execution_projection;
using Kind=MemoryRouteKindV1;
using Fact=MemoryRouteFactV1;
constexpr MemoryScopeV1 scope{1,10,7,99,31,90,7,42,20261215,300,20,3,7};
constexpr ems::RoutePlanV1 buy{86,100,1,10,902,1,802,7,99,10,1,contracts::Side::Buy,100,31};
constexpr ems::RoutePlanV1 sell{87,101,1,10,903,1,803,7,99,4,2,contracts::Side::Sell,99,31};
constexpr Fact submit{0,Kind::Submit,buy,1,0,301,0,0,10};
constexpr Fact accepted{0,Kind::Accepted,buy,1,2,702};
constexpr Fact next{0,Kind::Submit,sell,2,0,302,0,0,4};

void a_contiguous_but_truncated_response_is_not_complete() {
  SimulatedCounterV1 c(scope,10,1,3);
  assert(c.record(scope,submit) && c.record(scope,accepted));
  // The last visible event is valid, but the separate account query saw a fill.
  constexpr CounterCoverageV1 authoritative{1,3,3,4,6};
  assert(!c.fence_and_close(authoritative) && !c.fenced() && !c.claim_recovery());
  assert(c.record(scope,{0,Kind::Fill,buy,1,3,703,41,0,4,100}));
  for (auto mismatched:{CounterCoverageV1{2,3,3,4,6},{1,4,3,4,6},{1,3,4,4,6},
                        {1,3,3,5,6},{1,3,3,4,7}})
    assert(!c.fence_and_close(mismatched) && !c.fenced());
  assert(c.fence_and_close(authoritative) && !c.fence_and_close({}));
}
void only_a_closed_session_grants_one_recovery() {
  SimulatedCounterV1 empty(scope,10,2,8);
  assert(!empty.claim_recovery() && empty.fence_and_close({}) && empty.fenced());
  assert(!empty.record(scope,submit) && empty.orders().empty() && empty.facts().empty());
  bool a{},b{};
  std::thread first([&]{ a=empty.claim_recovery(); });
  std::thread second([&]{ b=empty.claim_recovery(); });
  first.join();
  second.join();
  assert(a!=b && empty.fence_and_close({}) && !empty.claim_recovery());

  SimulatedCounterV1 active(scope,10,2,8);
  assert(active.record(scope,submit) && !active.fence_and_close({1,1,1,0,10}) && !active.fenced());
  assert(active.record(scope,accepted) && active.fence_and_close({1,2,2,0,10}) && active.claim_recovery());
  assert(!active.record(scope,accepted) && !active.record(scope,next));
  assert(active.scope()==scope && active.max_lots()==10 &&
         active.orders().size()==1 && active.orders()[0].submit==submit &&
         active.orders()[0].accepted && active.reserved_lots()==10 &&
         active.position_lots()==0);
}
void closing_and_arriving_fill_have_one_order() {
  constexpr Fact fill{0,Kind::Fill,buy,1,3,703,41,0,4,100};
  for (int attempt=0;attempt<32;++attempt) {
    SimulatedCounterV1 c(scope,10,1,3);
    assert(c.record(scope,submit) && c.record(scope,accepted));
    std::atomic<bool> go{};
    bool recorded{};
    std::thread writer([&] {
      while (!go.load()) std::this_thread::yield();
      recorded=c.record(scope,fill);
    });
    go.store(true);
    const bool closed=c.fence_and_close({1,2,2,0,10});
    const auto at_close=closed ? c.facts().size() : 0;
    writer.join();
    const auto totals=recorded ? CounterCoverageV1{1,3,3,4,6} : CounterCoverageV1{1,2,2,0,10};
    assert(c.fence_and_close(totals) && c.claim_recovery() && !c.record(scope,fill));
    assert(!closed || at_close==c.facts().size());
    if (recorded) {
      assert(c.facts().size()==3 && c.facts()[2]==fill && c.orders()[0].filled==4 &&
             c.position_lots()==4 && c.reserved_lots()==6);
    } else {
      assert(c.facts().size()==2 && !c.orders()[0].filled &&
             !c.position_lots() && c.reserved_lots()==10);
    }
  }
}

void cancelled_order_accepts_only_its_own_late_residual() {
  SimulatedCounterV1 counter(scope,14,2,10);
  constexpr Fact fill{0,Kind::Fill,buy,1,3,703,41,0,4,100};
  constexpr Fact cancel{0,Kind::CancelRequest,buy,1,0,501,0,501};
  constexpr Fact ack{0,Kind::Cancelled,buy,1,4,704,0,501,6};
  constexpr Fact other{0,Kind::Fill,sell,2,5,705,42,0,1,100};
  constexpr Fact late{0,Kind::Fill,buy,1,6,706,43,0,2,99};
  constexpr std::array all{submit,accepted,cancel,fill,next,ack,other,late};
  assert(counter.record(scope,submit) && counter.record(scope,accepted) && counter.record(scope,cancel));
  assert(!counter.fence_and_close({1,3,2,0,10}) && counter.record(scope,fill) && counter.record(scope,next));
  assert(counter.position_lots()==4 && counter.reserved_lots()==10);
  auto stale=ack;
  stale.lots=10;
  assert(!counter.record(scope,stale) && !counter.fence_and_close({2,5,3,4,10}));
  stale=ack;
  ++stale.cancel_request_id;
  assert(!counter.record(scope,stale) && counter.record(scope,ack));
  assert(counter.reserved_lots()==4 && !counter.fence_and_close({2,6,4,4,4}));
  assert(counter.record(scope,other) && counter.record(scope,late));
  assert(counter.orders().size()==2 && counter.orders()[0].cancelled &&
         counter.orders()[0].filled==6 && counter.orders()[0].cancel_request_id==501 &&
         counter.orders()[1].submit==next && counter.orders()[1].filled==1 &&
         counter.position_lots()==5 && counter.reserved_lots()==3);
  assert(!counter.record(scope,{0,Kind::Fill,buy,1,7,707,44,0,5,100}));
  for (const auto& fact:all) assert(counter.record(scope,fact));
  assert(std::ranges::equal(all,counter.facts()) && counter.position_lots()==5 &&
         counter.reserved_lots()==3 && counter.fence_and_close({2,8,6,5,3}));
  assert(!counter.record(scope,{0,Kind::Fill,buy,1,7,707,44,0,1,100}));
}

void rejection_and_full_execution_resolve_pending_requests() {
  SimulatedCounterV1 counter(scope,10,2,6);
  constexpr Fact cancel{0,Kind::CancelRequest,buy,1,0,502,0,502};
  assert(counter.record(scope,submit) && !counter.record(scope,next) && counter.record(scope,cancel));
  assert(counter.record(scope,{0,Kind::Rejected,buy,1,2,702}));
  assert(!counter.reserved_lots() && counter.orders()[0].rejected);
  assert(!counter.record(scope,{0,Kind::Fill,buy,1,3,703,42,0,1,100}));
  assert(counter.record(scope,next) && counter.record(scope,{0,Kind::CancelRequest,sell,2,0,503,0,503}));
  assert(counter.record(scope,{0,Kind::Fill,sell,2,3,703,42,0,4,99}));
  assert(counter.fence_and_close({2,6,3,-4,0}) && counter.position_lots()==-4 &&
         !counter.reserved_lots() && counter.orders()[1].filled==4);
}
void requests_and_external_reports_bind_unique_identities() {
  SimulatedCounterV1 c(scope,20,3,12);
  assert(!c.record(scope,accepted) && c.record(scope,submit));
  for (auto field:{&ems::RoutePlanV1::plan_id,&ems::RoutePlanV1::order_id,
                   &ems::RoutePlanV1::intent_id,&ems::RoutePlanV1::risk_token,
                   &ems::RoutePlanV1::reservation_id}) {
    auto duplicate=next;
    duplicate.plan.*field=buy.*field;
    assert(!c.record(scope,duplicate));
  }
  auto changed=next;
  changed.event_id=submit.event_id;
  assert(!c.record(scope,changed));
  changed=next;
  changed.quote_sequence=submit.quote_sequence;
  assert(!c.record(scope,changed));
  assert(!c.record(scope,{0,Kind::CancelRequest,buy,1,0,301,0,301}));
  assert(c.record(scope,next) && c.record(scope,accepted));
  assert(!c.record(scope,{0,Kind::Accepted,buy,1,3,703}));
  assert(!c.record(scope,{0,Kind::Rejected,buy,1,3,703}));
  assert(!c.record(scope,{0,Kind::Cancelled,buy,1,3,703,0,501,10}));
  assert(!c.record(scope,{0,Kind::Fill,buy,1,3,702,51,0,2,99}));
  assert(!c.record(scope,{0,Kind::Fill,buy,1,4,703,51,0,2,99}));
  assert(!c.record(scope,{0,Kind::Fill,buy,1,2,703,51,0,2,99}));
  assert(!c.record(scope,{0,Kind::Fill,buy,2,3,703,51,0,2,99}));
  assert(c.record(scope,{0,Kind::Fill,buy,1,3,703,51,0,2,99}));
  assert(!c.record(scope,{0,Kind::Fill,buy,1,3,703,51,0,1,99}));
  assert(!c.record(scope,{0,Kind::Fill,sell,2,4,704,51,0,1,99}));
  assert(c.record(scope,{0,Kind::Fill,sell,2,4,704,52,0,1,99}));
  assert(!c.record(scope,{0,Kind::Rejected,sell,2,5,705}));
  assert(c.record(scope,{0,Kind::CancelRequest,sell,2,0,501,0,501}));
  assert(!c.record(scope,{0,Kind::CancelRequest,buy,1,0,501,0,501}));
  assert(!c.record(scope,{0,Kind::CancelRequest,sell,2,0,502,0,502}));
  assert(c.orders().size()==2 && c.facts().size()==6 &&
         c.position_lots()==1 && c.reserved_lots()==11);
}

void invalid_scopes_and_facts_cannot_change_the_counter() {
  for (auto day:{0ULL,20250229ULL,20261315ULL,20261215ULL+(1ULL<<32)}) {
    auto invalid=scope;
    invalid.trading_day=day;
    SimulatedCounterV1 c(invalid,10,1,2);
    assert(!c.record(scope,submit) && !c.fence_and_close({}) && !c.claim_recovery());
  }
  for (auto field:{&MemoryScopeV1::tenant_id,&MemoryScopeV1::account_id,
                   &MemoryScopeV1::venue_id,&MemoryScopeV1::instrument_id,
                   &MemoryScopeV1::venue_session_id,&MemoryScopeV1::producer_id,
                   &MemoryScopeV1::partition_key,&MemoryScopeV1::epoch,
                   &MemoryScopeV1::book_id,&MemoryScopeV1::feed_id,
                   &MemoryScopeV1::feed_partition,&MemoryScopeV1::feed_epoch}) {
    auto invalid=scope;
    invalid.*field=0;
    SimulatedCounterV1 c(invalid,10,1,2);
    assert(!c.fence_and_close({}) && !c.record(scope,submit));
  }
  SimulatedCounterV1 c(scope,10,1,4);
  for (auto field:{&ems::RoutePlanV1::tenant_id,&ems::RoutePlanV1::account_id,
                   &ems::RoutePlanV1::venue_id,&ems::RoutePlanV1::instrument_id,
                   &ems::RoutePlanV1::expected_venue_session_id}) {
    auto wrong=submit;
    ++(wrong.plan.*field);
    assert(!c.record(scope,wrong));
  }
  assert(!c.record(scope,{1,Kind::Submit,buy,1,0,301,0,0,10}));
  assert(!c.record(scope,{0,Kind::Submit,buy,1,2,301,0,0,10}));
  assert(!c.record(scope,{0,Kind::Submit,buy,1,0,301,0,0,9}));
  assert(c.record(scope,submit));
  auto wrong=accepted;
  ++wrong.plan.limit_price_ticks;
  assert(!c.record(scope,wrong));
  assert(!c.record(scope,{0,Kind::Accepted,buy,1,2,702,1}));
  assert(!c.record(scope,{0,Kind::Rejected,buy,1,2,702,0,0,1}));
  assert(!c.record(scope,{0,Kind::CancelRequest,buy,1,0,501,0,502}));
  assert(!c.record(scope,{0,Kind::Fill,buy,1,2,702,51,0,2,101}));
  assert(!c.record(scope,{0,Kind::Fill,buy,1,2,702,0,0,2,100}));
  assert(!c.record(scope,{0,Kind::Fill,buy,1,2,702,51,0,0,100}));
  assert(c.facts().size()==1 && c.position_lots()==0 && c.reserved_lots()==10);
  SimulatedCounterV1 s(scope,10,1,4);
  assert(s.record(scope,next) && !s.record(scope,{0,Kind::Fill,sell,2,2,702,51,0,1,98}));
  assert(s.record(scope,{0,Kind::Fill,sell,2,2,702,51,0,1,99}) && s.position_lots()==-1);
}

void bounded_storage_never_loses_a_recorded_prefix() {
  SimulatedCounterV1 c(scope,14,1,2);
  assert(c.record(scope,submit) && !c.record(scope,next) && c.record(scope,accepted));
  assert(!c.record(scope,{0,Kind::Fill,buy,1,3,703,51,0,1,99}) && c.record(scope,accepted));
  assert(c.facts().size()==2 && c.position_lots()==0 && c.reserved_lots()==10);
  for (auto side:{contracts::Side::Buy,contracts::Side::Sell}) {
    SimulatedCounterV1 huge(scope,UINT64_MAX,2,4);
    auto first=submit;
    first.plan.side=side;
    first.plan.lots=first.lots=INT64_MAX;
    assert(huge.record(scope,first) && huge.record(scope,{0,Kind::Fill,first.plan,1,2,702,51,0,INT64_MAX,100}));
    auto second=next;
    second.plan.side=side;
    assert(huge.record(scope,second));
    assert(!huge.record(scope,{0,Kind::Fill,second.plan,2,3,703,52,0,2,99}));
    assert(huge.facts().size()==3 && huge.orders()[1].filled==0 && huge.reserved_lots()==4 &&
           huge.position_lots()==(side==contracts::Side::Buy ? INT64_MAX : -INT64_MAX));
  }
}
} // namespace

int main() {
  a_contiguous_but_truncated_response_is_not_complete();
  requests_and_external_reports_bind_unique_identities();
  invalid_scopes_and_facts_cannot_change_the_counter();
  bounded_storage_never_loses_a_recorded_prefix();
  only_a_closed_session_grants_one_recovery();
  closing_and_arriving_fill_have_one_order();
  cancelled_order_accepts_only_its_own_late_residual();
  rejection_and_full_execution_resolve_pending_requests();
}
