#ifdef NDEBUG
#undef NDEBUG
#endif
#include "in_memory_execution_fixture.hpp"
#include "memory_thread_io.hpp"
#include <gtrader/execution_projection/counter_recovery_v1.hpp>

#include <algorithm>
#include <array>
#include <cassert>
#include <cstdlib>
#include <fcntl.h>
#include <semaphore>
#include <string_view>
#include <thread>

namespace gtrader::test {
extern thread_local bool count_owner_allocations;
extern thread_local std::size_t owner_allocations,owner_deallocations;
}

namespace {
using namespace gtrader;
using namespace execution_projection;
using A=CounterParentAllocationV1;
using Status=InMemoryExecutionStatusV1;
using Result=MemoryRecoveryV1;
using State=CounterOrderStatusV1;
using Fact=MemoryRouteFactV1;
using Kind=MemoryRouteKindV1;
using Word=A::Word;
constexpr auto buy=contracts::Side::Buy;
constexpr MemoryScopeV1 scope{1,10,7,99,31,90,7,42,20241128,300,20,3,7};
constexpr std::array entries{CounterStrategyInstanceV1{11,101,4},CounterStrategyInstanceV1{17,202,9}};
constexpr CounterStrategyInputV1 alpha{0,entries[0]};
constexpr Word base=100000000000ULL;

struct Cut : test::MemoryFixture {
  CounterAuthorityV1 a{};
  CounterSnapshotV1 q{};
  explicit Cut(bool dense=true,Word generation=0) {
    CounterReferenceRangeV1 r{::scope,5,base,64,65,301,902,1,802,86,2,dense,true};
    a.scope=::scope;
    a.account={"SIM","investor","unit","EX","F","cash","USD","futures",20241128};
    a.login={3,7,20241128,"SIM",std::to_string(base+1)};
    a.strategy=strategy;
    a.reference=reference;
    a.max_lots=16;
    a.config_version=5;
    a.cut=91+generation;
    a.retired_epoch=42+generation;
    a.exclusive_epoch=a.retired_epoch+1;
    a.old_sender_isolated=a.exclusive=a.final_cut=true;
    a.last_quote=3;
    a.quote_barrier=103;
    a.receiver_barrier_ns=108;
    a.parent_orders=2;
    a.unsettled_adjustments=a.missing_originals=0;
    a.required_settlement={20241127,17,0};
    a.opening={a.account,a.required_settlement,440,true,true};
    a.margin_per_lot=10;
    a.fee_per_lot=1;
    a.query_requests={11,12,13,14};
    a.strategy_directory=CounterStrategyDirectoryV1::make(r,3,7,entries,slots);
    a.issued_strategy_binding=a.strategy_directory->binding();
    a.enumerated.emplace(CounterEnumerationV1{r,3,7,a.cut,11,12,true,true,true,{}});
    a.order_count=a.request_count=1;
    a.trade_count=2;
    q.login=a.login;
    q.account=a.account;
    for (std::size_t i=0;i<4;++i) q.ends[i]={a.query_requests[i],a.cut,true,0};
    const auto ref=a.login.maximum_ref;
    q.orders={{{3,7,ref},"E",buy,100,4,2,2,State::Working,true,true}};
    q.trades={{"E",ref,"F",buy,1,99,true},{"E",ref,"G",buy,1,99,true}};
    q.position=CounterPositionV1{2,0,0,0,0,0,20,20};
    q.funds=CounterFundsV1{438,396,20,20,0,2,2};
    issue();
  }

  void issue(Word target=8) {
    a.parent_allocation=A::make(
        std::array{A::Parent{11,entries[0],target},A::Parent{22,entries[1],8}},
        std::array{A::Child{0,entries[1],{{11,2},{22,2}}},
                   A::Child{1,entries[0],{{11,2},{22,2}},3}});
    a.issued_parent_binding=counter_parent_binding_v1(a.account,*a.strategy_directory,*a.parent_allocation);
    auto& batch=a.parent_fills.emplace();
    batch.cut=a.cut;
    batch.parent_binding=a.issued_parent_binding;
    for (std::size_t i=0;i<2;++i)
      batch.fills.push_back({std::make_shared<const CounterTradeV1>(q.trades[i]),{{i ? 22U : 11U,1}}});
    const Word first=a.strategy_directory->range().dense ? a.order_count : a.last_quote;
    a.parent_continuation.emplace(CounterAuthorityV1::ParentContinuation{
        a.issued_parent_binding,a.strategy,a.cut,a.exclusive_epoch,a.last_quote,a.quote_barrier,
        first,first+1});
  }

  auto owner() const {
    return InMemoryExecutionV1(this->scope,a.max_lots,stream,31,initial,orders,slots,32,
        strategy,reference,MemoryProtectionV1{20241128,0,0,5});
  }
};

// After the controller and journal have both been lost a new query can
// match every account total while swapping two indivisible fills.
void lost_controller() {
  using Proof=CounterControllerCutV1;
  using Rebuilt=CounterSendFenceV1::RebuiltIssuer;
  // The independent account service keeps value-owned originals. No
  // pointer into the retired authority or candidate query survives.
  Proof originals;
  {
    Cut old(true,1);
    originals={scope,old.a.account,43,92,3,103,108,old.a.issued_strategy_binding,
               old.a.issued_parent_binding,std::vector<Fact>{},{}};
    for (const auto& part:old.a.parent_fills->fills)
      originals.nonproportional.emplace(part.trade->trade_id,Proof::Split{*part.trade,part.shares});
  }
  enum Case { Missing,Unknown,Short,Swapped,Price,Clock,Quote,Cutoff,Prefix,Stale,Valid };
  for (auto fault:{Missing,Unknown,Short,Swapped,Price,Clock,Quote,Cutoff,Prefix,Stale,Valid}) {
    Rebuilt source{originals};
    Cut next(true,1);
    auto& original=*source.retained;
    auto& splits=next.a.parent_fills->fills;
    auto expected=Result::StateMismatch;
    switch (fault) {
    case Missing: source.retained.reset(); expected=Result::Incomplete; break;
    case Unknown: original.confirmed.reset(); expected=Result::Incomplete; break;
    case Short: original.nonproportional.erase("F"); expected=Result::Incomplete; break;
    case Swapped: std::swap(splits[0].shares,splits[1].shares); break;
    case Price: ++original.nonproportional.at("G").trade.price_ticks; break;
    case Clock: ++original.receiver_ns; break;
    case Quote: ++original.last_quote; break;
    case Cutoff: ++original.quote_barrier; break;
    case Prefix: original.confirmed->resize(1); expected=Result::PrefixConflict; break;
    case Stale: --original.retired_epoch; expected=Result::ScopeMismatch; break;
    case Valid: expected=Result::Ready; break;
    }
    auto owner=next.owner();
    SimulatedCounterV1 venue(scope,16,64,512);
    CounterSendFenceV1 issuer(scope,43,std::move(source));
    CounterRecoveryV1 recovery(next.a,issuer);
    assert(recovery.restore(owner,next.q,nullptr,&venue)==expected);
    if (fault==Valid) {
      assert(recovery.receiver_permit() && owner.position_lots()==2 && owner.reserved_lots()==2);
      Fact out{};
      assert(owner.try_route(next.quote(3),106,out,alpha)==Status::Unavailable);
      assert(owner.try_route(next.quote(4),108,out,alpha)==Status::HandedOff);
    } else {
      assert(!owner.healthy() && !recovery.receiver_permit() && venue.facts().empty());
      assert(!recovery.account_cut(next.q.account));
    }
  }
  // Failure to bind a replacement must not discard the independent cut.
  CounterSendFenceV1 issuer(scope,43,Rebuilt{originals});
  for (int i=0;i<3;++i) {
    Cut retry(true,1);
    if (i==1) --retry.a.receiver_barrier_ns;
    auto owner=retry.owner();
    SimulatedCounterV1 venue(scope,16,64,i==0 ? 16 : 512);
    CounterRecoveryV1 recovery(retry.a,issuer);
    const auto result=recovery.restore(owner,retry.q,nullptr,&venue);
    assert(result==(i==0 ? Result::Unavailable : i==1 ? Result::StateMismatch : Result::Ready));
    assert(bool(recovery.receiver_permit())==(i==2));
  }
}

void fresh_only(bool dense) {
  Cut f(dense);
  auto owner=f.owner();
  CounterSendFenceV1 sender(scope,42,CounterSendFenceV1::OriginalIssuer{});
  CounterRecoveryV1 recovery(f.a,sender);
  SimulatedCounterV1 gateway(scope,16,64,512);
  assert(recovery.restore(owner,f.q,nullptr,&gateway)==Result::Ready);
  const auto* state=recovery.parent_state(f.q.account,11);
  assert(state && state->filled==1 && state->working==1 && state->remaining==6);
  const auto permit=recovery.receiver_permit();
  Fact none{},sent{};
  assert(permit && owner.reserved_lots()==2 && !owner.delivered());
  assert(owner.try_route(f.quote(3),106,none,alpha)==Status::Unavailable && none==Fact{});
  assert(owner.try_route(f.quote(4),108,sent,alpha)==Status::HandedOff);
  const auto slot=dense ? 1U : 3U;
  assert(sent.plan.order_id==902+slot && sent.quote_sequence==4);
  assert(owner.try_route(f.quote(4),108,none,alpha)==Status::Replay && none==Fact{});
  std::thread receiver([&] {
    Word ref{};
    Fact got{};
    assert(gateway.bind_receiver(permit));
    assert(gateway.try_receive(108,got,&ref)==SimulatedCounterV1::Receive::Accepted);
    assert(got==sent && ref==base+2*(dense ? 3 : 3*64+slot));
    assert(gateway.try_receive(108,got,&ref)==SimulatedCounterV1::Receive::Empty);
  });
  receiver.join();
  assert(!owner.delivered() && owner.reserved_lots()==6);
}

// One full fill aliases the original plan. Two half fills at different
// prices share the same split without losing their individual identities.
void shared_exact_allocations(bool full,bool gateway) {
  for (int change=0;change<4;++change) {
    Cut f;
    auto& order=f.q.orders[0];
    order.filled=4;
    order.working=0;
    order.status=State::Filled;
    f.q.position=CounterPositionV1{4,0,0,0,0,0,40,0};
    f.q.funds=CounterFundsV1{436,396,40,0,0,0,4};
    if (full) f.q.trades.resize(1);
    f.a.trade_count=f.q.trades.size();
    const Word n=full ? 2 : 1;
    for (auto& trade:f.q.trades) trade.lots=2*n;
    f.q.trades.back().price_ticks=98;
    const auto first=f.q.trades.front(),last=f.q.trades.back();
    f.q.trades.push_back(first);
    const std::vector<A::Share> expected{{11,n},{22,n}};
    auto& evidence=f.a.parent_fills->fills;
    evidence={{std::make_shared<const CounterTradeV1>(first),expected}};
    if (change==1) evidence.front().shares={{11,2*n}};
    auto wrong=first;
    ++wrong.price_ticks;
    if (change==2) evidence.front().trade=std::make_shared<const CounterTradeV1>(wrong);
    if (change==3) f.a.parent_fills.reset();
    if (!gateway) f.a.parent_continuation.reset();
    auto owner=f.owner();
    CounterSendFenceV1 sender(scope,42,CounterSendFenceV1::OriginalIssuer{});
    SimulatedCounterV1 endpoint(scope,16,64,512);
    auto claim=gateway ? CounterRecoveryV1(f.a,sender) : CounterRecoveryV1(f.a);
    const auto status=claim.restore(owner,f.q,nullptr,gateway ? &endpoint : nullptr);
    if (change==1 || change==2) {
      assert(status==Result::StateMismatch && !claim.receiver_permit());
      assert(claim.allocations_for_trade(f.q.account,first).empty());
      continue;
    }
    assert(status==Result::Ready && bool(claim.receiver_permit())==gateway);
    const auto issued=claim.allocations_for_order(f.q.account,order.client,order.order_sys_id);
    const auto shares=claim.allocations_for_trade(f.q.account,first);
    assert(std::ranges::equal(shares,expected));
    assert(issued.size()==2 && (shares.data()==issued.data())==full);
    assert(claim.allocations_for_trade(f.q.account,last).data()==shares.data());
    assert(claim.replay_fill(owner,f.q.account,last)==Status::Replay);
    f.q.trades.clear();
    f.a.parent_fills.reset();
    f.a.parent_allocation.reset();
    assert(std::ranges::equal(claim.allocations_for_trade(f.q.account,first),expected));
    assert(claim.allocations_for_trade(f.q.account,wrong).empty());
    assert(claim.allocations_for_trade(f.q.account,first).data()==shares.data());
    if (gateway) assert(owner.retire_gateway());
  }
}

// A shared proportional result cannot certify a replacement trade. Check
// both the published and failed-bind paths with no per-fill split stored.
void exact_cut_continuity(bool failed) {
  CounterSendFenceV1 sender(scope,42,CounterSendFenceV1::OriginalIssuer{});
  for (int change=0;change<4;++change) {
    Cut f(true,change && !failed);
    f.a.parent_fills.reset();
    f.a.trade_count=1;
    f.q.trades.resize(1);
    auto& trade=f.q.trades.front();
    trade.lots=2;
    if (change==1) trade.trade_id="X";
    if (change==2) --trade.price_ticks;
    auto owner=f.owner();
    SimulatedCounterV1 end(scope,16,64,failed && !change ? 16 : 512);
    CounterRecoveryV1 claim(f.a,sender);
    const auto result=claim.restore(owner,f.q,nullptr,&end);
    if (!change && failed) assert(result==Result::Unavailable);
    else if (change==1 || change==2) assert(result==Result::StateMismatch);
    else {
      assert(result==Result::Ready && claim.receiver_permit());
      assert(std::ranges::equal(claim.allocations_for_trade(f.q.account,trade),
                                std::array{A::Share{11,1},A::Share{22,1}}));
      assert(owner.retire_gateway());
      continue;
    }
    assert(!claim.receiver_permit() && !claim.account_cut(f.q.account));
  }
}

void resume_denials() {
  enum Fault { NoGrant,BadCut,BadEpoch,BadQuote,BadTime,NoReceiverTime,BadBinding,ChangedStrategy,
               Retired,Skipped,Hole,Overflow,MissingSplit,WrongAmount,Unrelated,Count };
  for (int i=0;i<Count;++i) {
    Cut f(i!=Skipped);
    auto& grant=*f.a.parent_continuation;
    switch (i) {
      case NoGrant: f.a.parent_continuation.reset(); break;
      case BadCut: ++grant.cut; break;
      case BadEpoch: ++grant.exclusive_epoch; break;
      case BadQuote: --grant.last_quote; break;
      case BadTime: --grant.quote_barrier; break;
      case NoReceiverTime: f.a.receiver_barrier_ns={}; break;
      case BadBinding: grant.parent_binding.back()^=1; break;
      case ChangedStrategy: ++grant.strategy.threshold_ticks; break;
      case Retired: --grant.first_slot; break;
      case Skipped: grant.first_slot=1; break;
      case Hole: grant.end_slot=5; break;
      case Overflow: grant.end_slot=UINT64_MAX; break;
      case MissingSplit: f.a.parent_fills.reset(); break;
      case WrongAmount: ++f.a.parent_fills->fills.front().shares.front().lots; break;
      case Unrelated: f.a.parent_allocation.reset(); break;
    }
    auto owner=f.owner();
    CounterSendFenceV1 sender(scope,42,CounterSendFenceV1::OriginalIssuer{});
    CounterRecoveryV1 claim(f.a,sender);
    SimulatedCounterV1 venue(scope,16,64,512);
    assert(claim.restore(owner,f.q,nullptr,&venue)!=Result::Ready);
    assert(!owner.healthy() && !claim.receiver_permit() && !claim.parent_state(f.a.account,11));
    assert(venue.orders().empty());
  }
  Cut f;
  f.a.parent_continuation.reset();
  auto owner=f.owner();
  CounterRecoveryV1 query(f.a);
  assert(query.restore(owner,f.q)==Result::Ready);
  Fact none{};
  assert(query.parent_state(f.a.account,22) && !query.receiver_permit());
  assert(owner.try_route(f.quote(4),108,none,alpha)==Status::Unavailable);
  assert(owner.try_cancel(86,991,none)==Status::Unavailable);
}

// An economically identical snapshot may swap two indivisible fills.
// Retain the original assignment even if the first endpoint failed to bind.
void fixed_allocations(bool failed) {
  CounterSendFenceV1 sender(scope,42,CounterSendFenceV1::OriginalIssuer{});
  {
    Cut f;
    auto owner=f.owner();
    CounterRecoveryV1 claim(f.a,sender);
    SimulatedCounterV1 venue(scope,16,64,failed ? 16 : 512);
    const auto result=claim.restore(owner,f.q,nullptr,&venue);
    if (failed) assert(result!=Result::Ready && !claim.receiver_permit());
    else assert(result==Result::Ready && owner.retire_gateway());
  }
  // A caller presenting the same controller cannot bypass its retained
  // terms by leaving out the endpoint and publishing a different split.
  {
    Cut next(true,!failed);
    auto& splits=next.a.parent_fills->fills;
    std::swap(splits[0].shares,splits[1].shares);
    auto owner=next.owner();
    CounterRecoveryV1 claim(next.a,sender);
    assert(claim.restore(owner,next.q)==Result::Unavailable);
    assert(!claim.account_cut(next.q.account) && !claim.parent_state(next.q.account,11));
  }
  for (int change=0;change<3;++change) {
    Cut next(true,!failed);
    if (change==0) {
      auto& splits=next.a.parent_fills->fills;
      std::swap(splits[0].shares,splits[1].shares);
    } else if (change==1) next.issue(9);
    auto owner=next.owner();
    CounterRecoveryV1 claim(next.a,sender);
    SimulatedCounterV1 venue(scope,16,64,512);
    const auto result=claim.restore(owner,next.q,nullptr,&venue);
    if (change==2) assert(result==Result::Ready && claim.receiver_permit());
    else assert(result==Result::StateMismatch && !claim.receiver_permit() && !owner.healthy());
  }
}

void limited_authority() {
  Cut f;
  auto owner=f.owner();
  CounterSendFenceV1 sender(scope,42,CounterSendFenceV1::OriginalIssuer{});
  CounterRecoveryV1 recovery(f.a,sender);
  SimulatedCounterV1 gateway(scope,16,64,512);
  assert(recovery.restore(owner,f.q,nullptr,&gateway)==Result::Ready);
  Fact sent{},none{};
  auto quiet=f.quote(4);
  quiet.ask_ticks=105;
  assert(owner.try_route(quiet,108,none,alpha)==Status::NoSignal);
  assert(owner.try_route(f.quote(5),109,sent,alpha)==Status::HandedOff);
  assert(owner.try_route(f.quote(6),110,none,alpha)!=Status::HandedOff && none==Fact{});
  assert(owner.try_cancel(86,991,sent)==Status::CancelRequested);
  assert(owner.reserved_lots()==6);
}

// The first two fills either used one lot from each parent, or both
// from parent 11. The account and the total unfilled quantity are identical.
void live_fill(bool one_parent,Word lots,bool cancelled,bool trace=false) {
  const bool inject=trace && std::getenv("GTRADER_TRACE_HOT_PATH_INJECT_IO");
  Cut f;
  if (one_parent) f.a.parent_fills->fills[1].shares.front().parent_id=11;
  CounterSendFenceV1 sender(scope,42,CounterSendFenceV1::OriginalIssuer{});
  auto owner=f.owner();
  CounterRecoveryV1 claim(f.a,sender);
  SimulatedCounterV1 venue(scope,16,64,512);
  assert(claim.restore(owner,f.q,nullptr,&venue)==Result::Ready);
  const auto first=venue.orders()[0].submit;
  const Word sequence=venue.facts().back().source_sequence+1;
  Fact cancel{};
  if (cancelled) assert(owner.try_cancel(86,991,cancel)==Status::CancelRequested);
  const Fact ack{0,Kind::Cancelled,first.plan,1,sequence,803,0,991,2};
  const Fact fill{0,Kind::Fill,first.plan,1,sequence+cancelled,804,'H',0,lots,99};
  std::thread receiver([&] {
    assert(venue.bind_receiver(claim.receiver_permit()));
    if (cancelled) {
      Fact got{};
      Word ref{};
      assert(venue.try_receive(108,got,&ref)==SimulatedCounterV1::Receive::Accepted);
      assert(got==cancel && ref==base+1 && venue.record(scope,ack));
    }
    test::memory_window(trace,"GTRADER_HOT_BEGIN:parent_receive\n");
    assert(venue.record(scope,fill) && venue.record(scope,fill));
    test::memory_window(trace,"GTRADER_HOT_END:parent_receive\n");
  });
  receiver.join();
  Fact next{};
  assert(owner.try_route(f.quote(4),108,next,alpha)==Status::Backpressure);
  test::memory_window(trace,"GTRADER_HOT_BEGIN:parent_apply\n");
  test::count_owner_allocations=true;
  if (inject) {
    const auto fd=::open("/dev/null",O_RDONLY);
    assert(fd>=0 && !::close(fd));
  }
  if (cancelled) assert(owner.try_report(scope,ack)==Status::ReportApplied);
  assert(owner.try_report(scope,fill)==Status::ReportApplied);
  assert(owner.try_report(scope,fill)==Status::Replay && !owner.delivered());
  const bool unique=one_parent ? lots==1 : lots==2;
  assert(unique ? !owner.first_anomaly() : owner.first_anomaly()==fill);
  assert(owner.position_lots()==static_cast<std::int64_t>(2+lots));
  assert(owner.try_route(f.quote(4),108,next,alpha)==
         (unique ? Status::HandedOff : Status::ReconcileRequired));
  if (!unique) {
    assert(next==Fact{} && owner.reserved_lots()==2-lots);
    if (!cancelled && lots==1) assert(owner.try_cancel(86,991,next)==Status::CancelRequested);
  }
  test::count_owner_allocations=false;
  test::memory_window(trace,"GTRADER_HOT_END:parent_apply\n");
  assert(!test::owner_allocations && !test::owner_deallocations);
}

// Observation and authorization have separate lifetimes. A valid quote
// seen by a protection-only sender cannot become a new decision later.
void observed_without_authority(bool wrong_lane) {
  CounterSendFenceV1 sender(scope,42,CounterSendFenceV1::OriginalIssuer{});
  Cut f;
  if (!wrong_lane) f.a.parent_continuation->end_slot=1;
  auto owner=f.owner();
  CounterRecoveryV1 claim(f.a,sender);
  SimulatedCounterV1 venue(scope,16,64,512);
  assert(claim.restore(owner,f.q,nullptr,&venue)==Result::Ready);
  Fact none{};
  const CounterStrategyInputV1 beta{1,entries[1]};
  assert(owner.try_route(f.quote(4),108,none,wrong_lane ? beta : alpha)==Status::ReconcileRequired);
  assert(none==Fact{} && owner.retire_gateway());
  for (int scenario=0;scenario<3;++scenario) {
    Cut next(true,1);
    next.a.last_quote=scenario==0 ? 3 : 4;
    next.a.quote_barrier=scenario==1 ? 103 : 104;
    next.issue();
    auto replacement=next.owner();
    CounterRecoveryV1 takeover(next.a,sender);
    SimulatedCounterV1 endpoint(scope,16,64,512);
    const auto result=takeover.restore(replacement,next.q,nullptr,&endpoint);
    if (scenario!=2) {
      assert(result==Result::StateMismatch && !takeover.receiver_permit());
    } else {
      assert(result==Result::Ready && takeover.receiver_permit());
      assert(replacement.try_route(next.quote(4),108,none,alpha)==Status::Unavailable);
      assert(replacement.try_route(next.quote(5),109,none,alpha)==Status::HandedOff);
    }
  }
}

// No prior sender or receiver survives. The independent receiver floor is
// 110, while quote 4 was stamped at 103 and is valid through 113 inclusive.
void cold_receiver_time(Word now,bool retry) {
  using Receive=SimulatedCounterV1::Receive;
  CounterSendFenceV1 sender(scope,42,CounterSendFenceV1::OriginalIssuer{});
  if (retry) {
    Cut first;
    first.a.receiver_barrier_ns=110;
    auto owner=first.owner();
    CounterRecoveryV1 claim(first.a,sender);
    SimulatedCounterV1 undersized(scope,16,64,16);
    assert(claim.restore(owner,first.q,nullptr,&undersized)==Result::Unavailable);
    assert(!claim.receiver_permit() && !claim.account_cut(first.q.account));
  }
  Cut f;
  // A failed final bind must not let a retry lower a verified clock.
  f.a.receiver_barrier_ns=retry ? 108 : 110;
  auto owner=f.owner();
  CounterRecoveryV1 claim(f.a,sender);
  SimulatedCounterV1 venue(scope,16,64,512);
  assert(claim.restore(owner,f.q,nullptr,&venue)==Result::Ready);
  Fact sent{},cancel{};
  assert(owner.try_route(f.quote(4),108,sent,alpha)==Status::HandedOff);
  assert(owner.try_cancel(86,991,cancel)==Status::CancelRequested);
  const bool valid=now>=110 && now<=113;
  std::thread receiver([&] {
    assert(venue.bind_receiver(claim.receiver_permit()));
    Fact got{};
    Word ref{};
    const auto result=venue.try_receive(now,got,&ref);
    if (valid) assert(result==Receive::Accepted && got==sent && ref==base+6);
    else assert(result==Receive::Isolated && got==Fact{} && !ref);
    // A rollback or an expired new order cannot strand an existing order.
    assert(venue.try_receive(now,got,&ref)==Receive::Accepted && got==cancel && ref==base+1);
    assert(venue.try_receive(now,got,&ref)==Receive::Empty);
  });
  receiver.join();
  assert(venue.orders().size()==(valid ? 2U : 1U));
  assert(owner.reserved_lots()==6 && !owner.delivered());
}

// The feed cut stays at 3/103 throughout. A receiver can know a later
// time without having submitted any new order or observed another quote.
void receiver_time_across_handoffs(bool cancel,bool intermediate,Word observed,Word now) {
  using Receive=SimulatedCounterV1::Receive;
  CounterSendFenceV1 sender(scope,42,CounterSendFenceV1::OriginalIssuer{});
  {
    Cut f;
    auto owner=f.owner();
    CounterRecoveryV1 claim(f.a,sender);
    SimulatedCounterV1 venue(scope,16,64,512);
    assert(claim.restore(owner,f.q,nullptr,&venue)==Result::Ready);
    Fact request{};
    if (cancel) assert(owner.try_cancel(86,991,request)==Status::CancelRequested);
    std::binary_semaphore seen{0},retired{0};
    std::thread receiver([&] {
      assert(venue.bind_receiver(claim.receiver_permit()));
      Fact got{};
      Word ref{};
      assert(venue.try_receive(observed,got,&ref)==(cancel ? Receive::Accepted : Receive::Empty));
      assert(got==request && ref==(cancel ? base+1 : 0));
      seen.release();
      retired.acquire();
      // A retired endpoint cannot advance its successor's clock.
      assert(venue.try_receive(UINT64_MAX,got,&ref)==Receive::Empty);
    });
    seen.acquire();
    assert(owner.retire_gateway());
    retired.release();
    receiver.join();
  }
  const auto update=[&](Cut& f) {
    if (!cancel) return;
    f.a.enumerated->cancels.emplace(base+1,991);
    ++f.a.request_count;
    f.q.orders.front().status=State::Cancelled;
    f.q.orders.front().working=0;
    f.q.position->frozen_margin=0;
    f.q.funds=CounterFundsV1{438,418,20,0,0,0,2};
  };
  if (intermediate) {
    // First fail the final bind, then replace a generation that never polled.
    for (bool fail:{true,false}) {
      Cut middle(true,1);
      update(middle);
      auto owner=middle.owner();
      CounterRecoveryV1 claim(middle.a,sender);
      SimulatedCounterV1 venue(scope,16,64,fail ? 16 : 512);
      const auto result=claim.restore(owner,middle.q,nullptr,&venue);
      if (fail) assert(result==Result::Unavailable && !claim.receiver_permit());
      else assert(result==Result::Ready && owner.retire_gateway());
    }
  }
  Cut next(true,intermediate ? 2 : 1);
  update(next);
  auto owner=next.owner();
  CounterRecoveryV1 claim(next.a,sender);
  SimulatedCounterV1 venue(scope,16,64,512);
  assert(claim.restore(owner,next.q,nullptr,&venue)==Result::Ready);
  Fact sent{};
  assert(owner.try_route(next.quote(4),108,sent,alpha)==Status::HandedOff);
  std::thread receiver([&] {
    assert(venue.bind_receiver(claim.receiver_permit()));
    Fact got{};
    Word ref{};
    const auto result=venue.try_receive(now,got,&ref);
    if (now<observed) assert(result==Receive::Isolated && got==Fact{} && !ref);
    else assert(result==Receive::Accepted && got==sent && ref==base+6);
  });
  receiver.join();
  assert(venue.orders().size()==(now<observed ? 1U : 2U) && !owner.delivered());
}

// Once the new fill is assigned by independent evidence at the next
// complete cut, a fresh generation can protect and continue the same plan.
void reconcile_new_split() {
  CounterSendFenceV1 sender(scope,42,CounterSendFenceV1::OriginalIssuer{});
  Cut f;
  auto owner=f.owner();
  CounterRecoveryV1 claim(f.a,sender);
  SimulatedCounterV1 venue(scope,16,64,512);
  assert(claim.restore(owner,f.q,nullptr,&venue)==Result::Ready);
  const auto& first=venue.orders()[0].submit;
  const auto seq=venue.facts().back().source_sequence+1;
  const Fact odd{0,Kind::Fill,first.plan,1,seq,804,'H',0,1,99};
  std::thread receiver([&] {
    assert(venue.bind_receiver(claim.receiver_permit()) && venue.record(scope,odd));
  });
  receiver.join();
  Fact order{};
  assert(owner.try_report(scope,odd)==Status::ReportApplied && owner.first_anomaly()==odd);
  assert(owner.try_route(f.quote(4),108,order,alpha)==Status::ReconcileRequired);
  assert(owner.retire_gateway());
  for (bool proved:{false,true}) {
    Cut next(true,1);
    next.a.last_quote=4;
    next.a.quote_barrier=104;
    next.issue();
    auto& q=next.q;
    q.orders[0].filled=3;
    q.orders[0].working=1;
    q.trades.push_back({"E",next.a.login.maximum_ref,"H",buy,1,99,true});
    ++next.a.trade_count;
    q.position=CounterPositionV1{3,0,0,0,0,0,30,10};
    q.funds=CounterFundsV1{437,396,30,10,0,1,3};
    if (proved) next.a.parent_fills->fills.push_back(
        {std::make_shared<const CounterTradeV1>(q.trades.back()),{{11,1}}});
    auto replacement=next.owner();
    CounterRecoveryV1 recovery(next.a,sender);
    SimulatedCounterV1 endpoint(scope,16,64,512);
    const auto result=recovery.restore(replacement,q,nullptr,&endpoint);
    if (!proved) {
      assert(result==Result::StateMismatch && !recovery.receiver_permit());
      continue;
    }
    assert(result==Result::Ready && recovery.receiver_permit());
    const auto* state=recovery.parent_state(q.account,11);
    assert(state && state->filled==2 && !state->working && state->remaining==6);
    assert(recovery.replay_fill(replacement,q.account,q.trades.back())==Status::Replay);
    assert(replacement.try_route(next.quote(4),108,order,alpha)==Status::Unavailable);
    assert(replacement.try_route(next.quote(5),109,order,alpha)==Status::HandedOff);
    assert(order.plan.order_id==903 && !replacement.delivered());
  }
}
} // namespace

int main(int argc,char** argv) {
  if (argc==2) {
    const std::string_view mode=argv[1];
    if (mode!="--split" && mode!="--ambiguous") return 2;
    live_fill(mode=="--split",1,mode=="--split",std::getenv("GTRADER_TRACE_HOT_PATH")!=nullptr);
    return 0;
  }
  if (argc!=1) return 2;
  lost_controller();
  fresh_only(true);
  fresh_only(false);
  for (bool full:{false,true})
    for (bool gateway:{false,true}) shared_exact_allocations(full,gateway);
  resume_denials();
  limited_authority();
  exact_cut_continuity(false);
  exact_cut_continuity(true);
  fixed_allocations(false);
  fixed_allocations(true);
  reconcile_new_split();
  observed_without_authority(false);
  observed_without_authority(true);
  for (bool retry:{false,true})
    for (Word now:{109,110,113,114}) cold_receiver_time(now,retry);
  for (bool cancel:{false,true})
    for (bool intermediate:{false,true}) {
      receiver_time_across_handoffs(cancel,intermediate,200,109);
      receiver_time_across_handoffs(cancel,intermediate,110,109);
      receiver_time_across_handoffs(cancel,intermediate,110,110);
    }
  for (bool one_parent:{false,true})
    for (Word lots:{1,2})
      for (bool cancelled:{false,true}) live_fill(one_parent,lots,cancelled);
}
