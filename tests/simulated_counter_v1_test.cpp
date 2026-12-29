#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>

#include "../applications/execution_projection/src/counter_cash_v1.hpp"
#include <gtrader/execution_projection/simulated_counter_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <span>
#include <thread>

namespace {
using namespace gtrader;
using namespace execution_projection;
using Kind=MemoryRouteKindV1;
using Fact=MemoryRouteFactV1;
using Query=CounterOrderQueryV1;
using Status=CounterOrderStatusV1;
using Side=contracts::Side;
constexpr CounterQueryScopeV1 account{1,10,7,99,20261215,31,90,7,42};
constexpr CounterCoverageV1 empty_account{0,0,1,0,account};
constexpr Query working{902,Side::Buy,100,10,0,10,Status::Working};
constexpr Query partial{902,Side::Buy,100,10,4,6,Status::Working};
constexpr Query selling{903,Side::Sell,99,4,0,4,Status::Working};
constexpr MemoryScopeV1 scope{1,10,7,99,31,90,7,42,20261215,300,20,3,7};
constexpr ems::RoutePlanV1 buy{86,100,1,10,902,1,802,7,99,10,1,contracts::Side::Buy,100,31};
constexpr ems::RoutePlanV1 sell{87,101,1,10,903,1,803,7,99,4,2,contracts::Side::Sell,99,31};
constexpr Fact submit{0,Kind::Submit,buy,1,0,301,0,0,10};
constexpr Fact accepted{0,Kind::Accepted,buy,1,2,702};
constexpr Fact next{0,Kind::Submit,sell,2,0,302,0,0,4};

constexpr CounterCoverageV1 accepted_cut{1,2,2,0,account};
constexpr CounterCoverageV1 partial_cut{1,3,3,4,account};
constexpr Fact partial_fill{0,Kind::Fill,buy,1,3,703,41,0,4,100};

// Keep the division-based affordability check independent of the owner fast path.
void cash_matches_division_limits() {
  using U=std::uint64_t;
  using execution_projection::detail::PendingFees;
  constexpr std::array<U,11> values{0,1,2,3,7,10,12,UINT32_MAX,U{1}<<32,U{1}<<63,UINT64_MAX};
  for (auto policy:{PendingFees::OnFillOnly,PendingFees::ReserveWorking})
    for (U opening:values) for (U margin:values) for (U fee:values)
      for (U fills:values) for (U held:values) {
        const auto cash=execution_projection::detail::counter_cash({opening,margin,fee},fills,held,policy);
        U remaining=opening;
        const auto debit=[&](U quantity,U rate) {
          if (rate && quantity>remaining/rate) return false;
          remaining-=quantity*rate;
          return true;
        };
        const U reserve_fee=policy==PendingFees::ReserveWorking ? fee : 0;
        const bool funded=margin && debit(fills,fee) && debit(fills,margin) &&
                          debit(held,margin) && debit(held,reserve_fee);
        assert(bool(cash)==funded);
        if (!funded) continue;
        assert(cash->commission==fills*fee && cash->balance==opening-fills*fee &&
               cash->used==fills*margin && cash->frozen==held*margin &&
               cash->frozen_commission==held*reserve_fee && cash->available==remaining);
      }
}

// A conflicting response cannot be cured by presenting the correct one
// afterwards. An already claimed recovery cannot be revoked retrospectively.
void expect_dispute(std::span<const Fact> history,CounterCoverageV1 coverage,
                    std::span<const Query> rows,CounterCoverageV1 conflict,
                    std::span<const Query> wrong) {
  constexpr ems::RoutePlanV1 extra{88,102,1,10,904,1,804,7,99,1,3,Side::Buy,100,31};
  enum class Phase { Open,Fenced,Claimed };
  for (auto phase:{Phase::Open,Phase::Fenced,Phase::Claimed}) {
    SimulatedCounterV1 c(scope,32,3,history.size()+1);
    for (const auto& fact:history) assert(c.record(scope,fact));
    if (phase!=Phase::Open) assert(c.fence_and_close(coverage,rows));
    if (phase==Phase::Claimed) assert(c.claim_recovery());
    assert(!c.fence_and_close(conflict,wrong));
    assert(c.fenced() && !c.claim_recovery());
    // Enough capacity remains for another otherwise valid order.
    assert(!c.record(scope,{0,Kind::Submit,extra,3,0,303,0,0,1}));
    assert(c.fence_and_close(coverage,rows)==(phase==Phase::Claimed));
    assert(!c.claim_recovery() && std::ranges::equal(c.facts(),history));
  }
}

void a_position_dispute_freezes_the_session() {
  expect_dispute(std::array{submit,accepted},accepted_cut,std::array{working},
                 {1,2,2,1,account},std::array{working});
  constexpr std::array history{submit,accepted,partial_fill};
  expect_dispute(history,partial_cut,std::array{partial},{1,3,3,5,account},std::array{partial});
  expect_dispute(history,partial_cut,std::array{partial},partial_cut,
                 std::array{Query{902,Side::Buy,100,10,4,7,Status::Working}});
}

void independent_evidence_cannot_mask_a_known_conflict() {
  constexpr std::array rows{partial};
  std::array allocations{CounterAllocationV1{300,1,buy}};
  const CounterAccountProofV1 proof{partial_cut,partial_cut,partial_cut,992,892,40,60,allocations};
  enum Case { MissingAllocation,ShortFunds,ShortOrders,StaleCut,WrongPosition,LongSource };
  for (bool sealed:{false,true})
    for (auto change:{MissingAllocation,ShortFunds,ShortOrders,StaleCut,WrongPosition,LongSource}) {
      SimulatedCounterV1 counter(scope,10,1,3,CounterFundingV1{1000,10,2});
      for (auto fact:{submit,accepted,partial_fill}) assert(counter.record(scope,fact));
      if (sealed) assert(counter.fence_and_close(partial_cut,rows,&proof));
      auto bad=proof;
      auto cut=partial_cut;
      auto wrong=allocations;
      std::span<const Query> orders=rows;
      switch (change) {
        case MissingAllocation: ++bad.available; bad.allocations={}; break;
        case ShortFunds:
          --bad.funds_cut.last_source;
          ++wrong[0].book_id;
          bad.allocations=wrong;
          break;
        case ShortOrders: ++bad.frozen_margin; orders={}; break;
        case StaleCut: ++bad.balance; --cut.facts; break;
        case WrongPosition: ++bad.position_cut.position; orders={}; break;
        case LongSource: ++bad.allocation_cut.last_source; break;
      }
      assert(!counter.fence_and_close(cut,orders,&bad));
      assert(!counter.fence_and_close(partial_cut,rows,&proof));
      assert(!counter.claim_recovery());
    }
}

void hot_path_cannot_close_a_session() {
  SimulatedCounterV1 c(scope,10,1,3);
  assert(c.record(scope,submit) && c.record(scope,accepted));
  {
    runtime::HotPathIoScopeV1 hot;
    assert(!c.fence_and_close(accepted_cut,std::array{working}));
    assert(!c.fence_and_close(partial_cut,std::array{partial}));
  }
  assert(!c.fenced() && c.fence_and_close(accepted_cut,std::array{working}));
  {
    runtime::HotPathIoScopeV1 hot;
    assert(!c.fence_and_close(accepted_cut,std::array{working}));
    assert(!c.fence_and_close(accepted_cut,std::array{partial}));
  }
  assert(c.claim_recovery());
}

void observed_coverage_cannot_be_downgraded() {
  // Each independent lower bound must block a shorter, self-consistent view.
  for (auto ahead:{CounterCoverageV1{2,2,2,0,account},{1,3,2,0,account},{1,2,3,0,account}}) {
    SimulatedCounterV1 c(scope,14,2,4);
    assert(c.record(scope,submit) && c.record(scope,accepted));
    assert(!c.fence_and_close(ahead,std::array{working}));
    assert(!c.fence_and_close(accepted_cut,std::array{working}) && !c.fenced());
    assert(!c.claim_recovery() && c.record(scope,next));
    assert(c.record(scope,{0,Kind::Accepted,sell,2,3,703}));
    assert(c.fence_and_close({2,4,3,0,account},std::array{working,selling}));

    SimulatedCounterV1 frozen(scope,14,2,4);
    assert(frozen.record(scope,submit) && frozen.record(scope,accepted));
    assert(frozen.fence_and_close(accepted_cut,std::array{working}));
    assert(!frozen.fence_and_close(ahead,std::array{working}));
    assert(frozen.fenced() && !frozen.claim_recovery() && !frozen.record(scope,next));
    assert(!frozen.fence_and_close(accepted_cut,std::array{working}));
  }
}

void account_totals_alone_cannot_close_a_nonempty_session() {
  SimulatedCounterV1 c(scope,10,1,2);
  assert(c.record(scope,submit) && c.record(scope,accepted));
  assert(!c.fence_and_close(accepted_cut) && !c.fenced() && !c.claim_recovery());
  assert(c.fence_and_close(accepted_cut,std::array{working}));
  assert(!c.fence_and_close(accepted_cut) && c.claim_recovery());
}

void an_account_query_must_match_the_session_even_when_empty() {
  for (auto field:{&CounterQueryScopeV1::tenant_id,&CounterQueryScopeV1::account_id,
                   &CounterQueryScopeV1::venue_id,&CounterQueryScopeV1::instrument_id,
                   &CounterQueryScopeV1::trading_day,&CounterQueryScopeV1::venue_session_id,
                   &CounterQueryScopeV1::producer_id,&CounterQueryScopeV1::partition_key,
                   &CounterQueryScopeV1::epoch}) {
    auto wrong=account;
    ++(wrong.*field);
    SimulatedCounterV1 empty(scope,10,1,2),active(scope,10,1,2);
    assert(!empty.fence_and_close({0,0,1,0,wrong}) && !empty.fenced());
    assert(empty.fence_and_close(empty_account) && !empty.fence_and_close({}));
    assert(active.record(scope,submit) && active.record(scope,accepted));
    assert(!active.fence_and_close({1,2,2,0,wrong},std::array{working}) && !active.fenced());
    // A newer watermark from another session cannot raise this one's floor.
    assert(!active.fence_and_close({1,3,3,4,wrong},std::array{partial}));
    assert(active.fence_and_close(accepted_cut,std::array{working}));
    assert(!active.fence_and_close({1,2,2,0,wrong},std::array{working}));
    assert(active.claim_recovery());
  }
  SimulatedCounterV1 empty(scope,10,1,2);
  assert(!empty.fence_and_close({}) && !empty.fence_and_close(empty_account,std::array{working}));
  assert(empty.fence_and_close(empty_account));
}

void a_contiguous_but_truncated_response_is_not_complete() {
  SimulatedCounterV1 c(scope,10,1,3);
  assert(c.record(scope,submit) && c.record(scope,accepted));
  assert(!c.fence_and_close(partial_cut,std::array{partial}) && !c.fenced());
  assert(!c.fence_and_close(accepted_cut,std::array{working}) && !c.claim_recovery());
  assert(c.record(scope,partial_fill));
  assert(!c.fence_and_close(accepted_cut,std::array{working}) && !c.fenced());
  assert(c.fence_and_close(partial_cut,std::array{partial}));
  assert(!c.fence_and_close(accepted_cut,std::array{working}) && c.claim_recovery());
}

void a_missing_final_cancel_request_changes_only_the_fact_count() {
  SimulatedCounterV1 c(scope,10,1,4);
  assert(c.record(scope,submit) && c.record(scope,accepted));
  // Both the position and the external working-order query still match.
  constexpr CounterCoverageV1 before_ack{1,3,2,0,account};
  assert(!c.fence_and_close(before_ack,std::array{working}) && !c.claim_recovery());
  assert(!c.fence_and_close(accepted_cut,std::array{working}) && !c.fenced());
  assert(c.record(scope,{0,Kind::CancelRequest,buy,1,0,501,0,501}));
  assert(!c.fence_and_close(before_ack,std::array{working}) && !c.fenced());
  assert(c.record(scope,{0,Kind::Cancelled,buy,1,3,703,0,501,10}));
  assert(c.fence_and_close({1,4,3,0,account},
      std::array{Query{902,Side::Buy,100,10,0,0,Status::Cancelled}}));
}

void pending_requests_do_not_hide_independent_account_proof() {
  enum class Case { Consistent,Stale,Position,Cash,Allocation };
  for (auto issue:{Case::Consistent,Case::Stale,Case::Position,Case::Cash,Case::Allocation}) {
    SimulatedCounterV1 c(scope,10,1,4,CounterFundingV1{1000,10,2});
    assert(c.record(scope,submit) && c.record(scope,accepted));
    assert(c.record(scope,{0,Kind::CancelRequest,buy,1,0,501,0,501}));
    constexpr CounterCoverageV1 cut{1,3,2,0,account};
    std::array allocations{CounterAllocationV1{300,1,buy}};
    CounterAccountProofV1 proof{cut,cut,cut,1000,900,0,100,allocations};
    if (issue==Case::Stale) --proof.position_cut.facts;
    if (issue==Case::Stale || issue==Case::Position) ++proof.position_cut.position;
    if (issue==Case::Cash) ++proof.available;
    if (issue==Case::Allocation) ++allocations[0].book_id;
    assert(!c.fence_and_close(cut,{},&proof) && !c.claim_recovery());
    const bool waiting=issue==Case::Consistent || issue==Case::Stale;
    assert(c.fenced()!=waiting);
    assert(c.record(scope,{0,Kind::Cancelled,buy,1,3,703,0,501,10})==waiting);
  }
}

void unresolved_requests_take_precedence_over_conflicting_rows() {
  // The mismatch is on the first order. The pending request is on the second.
  for (bool pending_cancel:{false,true}) {
    SimulatedCounterV1 c(scope,14,2,6);
    assert(c.record(scope,submit) && c.record(scope,accepted) && c.record(scope,next));
    if (pending_cancel) {
      assert(c.record(scope,{0,Kind::Accepted,sell,2,3,703}));
      assert(c.record(scope,{0,Kind::CancelRequest,sell,2,0,501,0,501}));
      assert(!c.fence_and_close({2,5,3,4,account},std::array{partial,selling}) && !c.fenced());
      assert(c.record(scope,{0,Kind::Cancelled,sell,2,4,704,0,501,4}));
      assert(c.fence_and_close({2,6,4,0,account},
          std::array{working,Query{903,Side::Sell,99,4,0,0,Status::Cancelled}}));
    } else {
      assert(!c.fence_and_close({2,3,2,0,account},std::array{partial,selling}) && !c.fenced());
      assert(c.record(scope,{0,Kind::Accepted,sell,2,3,703}));
      assert(c.fence_and_close({2,4,3,0,account},std::array{working,selling}));
    }
  }
}

void identical_account_totals_cannot_hide_misattributed_fills() {
  constexpr ems::RoutePlanV1 other{87,101,1,10,903,1,803,7,99,10,2,Side::Buy,100,31};
  constexpr std::array history{submit,accepted,
      Fact{0,Kind::Submit,other,2,0,302,0,0,10},Fact{0,Kind::Accepted,other,2,3,703},
      Fact{0,Kind::Fill,buy,1,4,704,41,0,2,99},Fact{0,Kind::Fill,other,2,5,705,42,0,6,99}};
  constexpr CounterCoverageV1 coverage{2,6,5,8,account};
  constexpr Query first{902,Side::Buy,100,10,2,8,Status::Working};
  constexpr Query second{903,Side::Buy,100,10,6,4,Status::Working};
  constexpr std::array correct{second,first};
  // Either allocation totals eight filled and twelve working.
  constexpr std::array swapped{Query{902,Side::Buy,100,10,6,4,Status::Working},
                               Query{903,Side::Buy,100,10,2,8,Status::Working}};
  expect_dispute(history,coverage,correct,coverage,swapped);
  expect_dispute(history,coverage,correct,coverage,std::array{first,first});
  expect_dispute(history,coverage,correct,coverage,std::array{second,second});
  for (auto wrong:{Query{999,Side::Buy,100,10,2,8,Status::Working},
                   {0,Side::Buy,100,10,2,8,Status::Working},
                   {902,Side::Sell,100,10,2,8,Status::Working},
                   {902,Side::Buy,101,10,2,8,Status::Working},
                   {902,Side::Buy,100,11,2,9,Status::Working},
                   {902,Side::Buy,100,10,3,7,Status::Working},
                   {902,Side::Buy,100,10,2,8,Status::Filled},
                   {902,Side::Buy,100,10,2,8,static_cast<Status>(255)}})
    expect_dispute(history,coverage,correct,coverage,std::array{wrong,second});

  for (bool extra:{false,true}) {
    SimulatedCounterV1 c(scope,20,2,6);
    for (const auto& fact:history) assert(c.record(scope,fact));
    if (extra) assert(!c.fence_and_close(coverage,std::array{first,second,first}));
    else assert(!c.fence_and_close(coverage,std::array{first}));
    assert(!c.fenced() && !c.claim_recovery());
    assert(c.fence_and_close(coverage,correct));
    assert(!c.fence_and_close(coverage) && c.fence_and_close(coverage,std::array{first,second}));
    assert(c.claim_recovery() && !c.claim_recovery());
  }
}

void only_a_closed_session_grants_one_recovery() {
  SimulatedCounterV1 empty(scope,10,2,8);
  assert(!empty.claim_recovery() && empty.fence_and_close(empty_account) && empty.fenced());
  assert(!empty.record(scope,submit) && empty.orders().empty() && empty.facts().empty());
  bool a{},b{};
  std::thread first([&]{ a=empty.claim_recovery(); });
  std::thread second([&]{ b=empty.claim_recovery(); });
  first.join();
  second.join();
  assert(a!=b && empty.fence_and_close(empty_account) && !empty.claim_recovery());

  SimulatedCounterV1 active(scope,10,2,8);
  assert(active.record(scope,submit) &&
         !active.fence_and_close({1,1,1,0,account},std::array{working}) && !active.fenced());
  assert(active.record(scope,accepted) && active.fence_and_close(accepted_cut,std::array{working}) &&
         active.claim_recovery());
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
    const bool closed=c.fence_and_close({1,2,2,0,account},std::array{working});
    const auto at_close=closed ? c.facts().size() : 0;
    writer.join();
    if (recorded)
      assert(c.fence_and_close({1,3,3,4,account},std::array{partial}));
    else
      assert(c.fence_and_close({1,2,2,0,account},std::array{working}));
    assert(c.claim_recovery() && !c.record(scope,fill));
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
  assert(!counter.fence_and_close({1,3,2,0,account},std::array{working}) && counter.record(scope,fill) && counter.record(scope,next));
  assert(counter.position_lots()==4 && counter.reserved_lots()==10);
  auto stale=ack;
  stale.lots=10;
  assert(!counter.record(scope,stale) && !counter.fence_and_close({2,5,3,4,account},std::array{partial,selling}));
  stale=ack;
  ++stale.cancel_request_id;
  assert(!counter.record(scope,stale) && counter.record(scope,ack));
  constexpr Query cancelled{902,Side::Buy,100,10,4,0,Status::Cancelled};
  assert(counter.reserved_lots()==4 &&
         !counter.fence_and_close({2,6,4,4,account},std::array{cancelled,selling}));
  assert(counter.record(scope,other) && counter.record(scope,late));
  assert(counter.orders().size()==2 && counter.orders()[0].cancelled &&
         counter.orders()[0].filled==6 && counter.orders()[0].cancel_request_id==501 &&
         counter.orders()[1].submit==next && counter.orders()[1].filled==1 &&
         counter.position_lots()==5 && counter.reserved_lots()==3);
  assert(!counter.record(scope,{0,Kind::Fill,buy,1,7,707,44,0,5,100}));
  for (const auto& fact:all) assert(counter.record(scope,fact));
  constexpr Query sold_one{903,Side::Sell,99,4,1,3,Status::Working};
  constexpr Query after_late{902,Side::Buy,100,10,6,0,Status::Cancelled};
  constexpr CounterCoverageV1 totals{2,8,6,5,account};
  constexpr std::array confirmed{sold_one,after_late};
  expect_dispute(all,totals,confirmed,totals,std::array{cancelled,sold_one});
  expect_dispute(all,totals,confirmed,totals,
      std::array{Query{902,Side::Buy,100,10,6,4,Status::Cancelled},sold_one});
  assert(std::ranges::equal(all,counter.facts()) && counter.position_lots()==5 &&
         counter.reserved_lots()==3 && counter.fence_and_close(totals,std::array{sold_one,after_late}));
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
  constexpr Query rejected{902,Side::Buy,100,10,0,0,Status::Rejected};
  constexpr Query filled{903,Side::Sell,99,4,4,0,Status::Filled};
  constexpr CounterCoverageV1 totals{2,6,3,-4,account};
  constexpr std::array history{submit,cancel,Fact{0,Kind::Rejected,buy,1,2,702},next,
      Fact{0,Kind::CancelRequest,sell,2,0,503,0,503},Fact{0,Kind::Fill,sell,2,3,703,42,0,4,99}};
  constexpr std::array confirmed{rejected,filled};
  expect_dispute(history,totals,confirmed,totals,
      std::array{Query{902,Side::Buy,100,10,0,0,Status::Cancelled},filled});
  expect_dispute(history,totals,confirmed,totals,
      std::array{rejected,Query{903,Side::Sell,99,4,4,0,Status::Cancelled}});
  assert(counter.fence_and_close(totals,std::array{rejected,filled}) && counter.position_lots()==-4 &&
         !counter.reserved_lots() && counter.orders()[1].filled==4);
}
void identical_event_numbers_use_independent_namespaces() {
  SimulatedCounterV1 c(scope,20,2,2);
  auto response=accepted;
  response.event_id=submit.event_id;
  assert(c.record(scope,submit) && c.record(scope,response));
  assert(c.record(scope,submit) && c.record(scope,response));
  auto conflict=response;
  conflict.kind=Kind::Rejected;
  auto duplicate=next;
  duplicate.event_id=submit.event_id;
  assert(!c.record(scope,conflict) && !c.record(scope,duplicate));
  assert(!c.record(scope,next) && c.facts().size()==2 && c.orders().size()==1);
  assert(c.reserved_lots()==10);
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
  cash_matches_division_limits();
  independent_evidence_cannot_mask_a_known_conflict();
  a_position_dispute_freezes_the_session();
  hot_path_cannot_close_a_session();
  observed_coverage_cannot_be_downgraded();
  account_totals_alone_cannot_close_a_nonempty_session();
  an_account_query_must_match_the_session_even_when_empty();
  a_missing_final_cancel_request_changes_only_the_fact_count();
  pending_requests_do_not_hide_independent_account_proof();
  unresolved_requests_take_precedence_over_conflicting_rows();
  identical_account_totals_cannot_hide_misattributed_fills();
  a_contiguous_but_truncated_response_is_not_complete();
  identical_event_numbers_use_independent_namespaces();
  requests_and_external_reports_bind_unique_identities();
  invalid_scopes_and_facts_cannot_change_the_counter();
  bounded_storage_never_loses_a_recorded_prefix();
  only_a_closed_session_grants_one_recovery();
  closing_and_arriving_fill_have_one_order();
  cancelled_order_accepts_only_its_own_late_residual();
  rejection_and_full_execution_resolve_pending_requests();
}
