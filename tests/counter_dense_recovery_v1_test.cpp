#ifdef NDEBUG
#undef NDEBUG
#endif
#include "in_memory_execution_fixture.hpp"
#include <gtrader/execution_projection/counter_recovery_v1.hpp>

#include <gtrader/execution_projection/memory_sidecar_v1.hpp>
#include <filesystem>
#include <unistd.h>
#include <array>
#include <cassert>
#include <optional>
#include <semaphore>
#include <string>
#include <thread>

namespace {
using namespace gtrader;
using namespace execution_projection;
using Word=std::uint64_t;
using Entry=CounterStrategyInstanceV1;
using Directory=CounterStrategyDirectoryV1;
using Fact=MemoryRouteFactV1;
using Kind=MemoryRouteKindV1;
using State=CounterOrderStatusV1;
using Status=InMemoryExecutionStatusV1;
using Recovery=MemoryRecoveryV1;
constexpr auto buy=contracts::Side::Buy;
constexpr MemoryScopeV1 scope{1,10,7,99,31,90,7,42,20241128,300,20,3,7};
constexpr CounterQueryScopeV1 account{1,10,7,99,20241128,31,90,7,42};
constexpr std::array entries{Entry{11,101,4},Entry{17,202,9}};
constexpr CounterStrategyInputV1 alpha{0,entries[0]},beta{1,entries[1]};
constexpr Word base=100000000000ULL,first=base+1,second=base+6;
constexpr CounterReferenceRangeV1 range{scope,73,base,64,128,301,902,1,802,86,2,true};

Fact submit(Word q,Word slot) {
  return {0,Kind::Submit,{86+slot,99+q,1,10,902+slot,1,802+slot,7,99,4,
          slot+1,buy,100,31},q,0,301+slot,0,0,4};
}

void reference_limits_and_layout_identity() {
  test::MemoryFixture f;
  auto r=range;
  const auto make=[&] { return Directory::make(r,3,7,entries,f.slots); };
  const auto dense=make();
  assert(dense && dense->reference(submit(4,1),0,entries[0])==second);
  r.dense=false;
  const auto original=make();
  assert(original && original->binding()!=dense->binding());
  assert(original->reference(submit(4,1),0,entries[0])==base+386);
  r=range;
  // Exercise the decimal boundary without allocating a quote history of that size.
  r.max_quote=450000000000ULL;
  const auto full=make();
  const auto last=submit(r.max_quote,63);
  assert(full && full->reference(last,1,entries[1])==999999999999ULL);
  assert(full->lookup(3,7,999999999999ULL)==entries[1]);
  assert(!full->lookup(3,7,1000000000000ULL) && !full->lookup(3,7,base-1));
  assert(!full->reference(submit(r.max_quote+1,63),1,entries[1]));
  auto wrong=last;
  --wrong.plan.risk_token;
  assert(!full->matches(wrong,999999999999ULL));
  assert(!full->reference(submit(1,1),1,entries[1]));
  ++r.max_quote;
  assert(!make());
  r.max_quote=UINT64_MAX;
  assert(!make());
}

struct Fixture : test::MemoryFixture {
  Fixture() { strategy.max_sequence=range.max_quote; }
  auto directory() const { return Directory::make(range,3,7,entries,slots); }
  auto owner(std::optional<std::size_t> budget={}) const {
    return InMemoryExecutionV1(this->scope,4,stream,31,initial,orders,slots,32,
        strategy,reference,MemoryProtectionV1{20241128,0,0,73,budget});
  }
};

// Private events do not name the strategy directory or parent plan. Even an
// accurate working order and a valid empty sidecar cannot release a new sender.
void private_stream_cannot_strip_directory(bool dense,bool pooled) {
  Fixture f;
  auto r=range;
  r.dense=dense;
  r.pooled=pooled;
  const auto directory=Directory::make(r,3,7,entries,f.slots);
  using A=CounterParentAllocationV1;
  const auto parents=pooled ? A::make(
      std::array{A::Parent{1,entries[0],2},A::Parent{2,entries[1],2}},
      std::array{A::Child{0,entries[1],{{1,2},{2,2}}}}) : nullptr;
  const auto instance=[&] {
    return InMemoryExecutionV1(f.scope,8,f.stream,31,f.initial,f.orders,f.slots,32,
        f.strategy,f.reference,MemoryProtectionV1{20241128,0,0,73});
  };
  auto owner=instance();
  SimulatedCounterV1 empty(scope,8,1,1),venue(scope,8,64,512);
  assert(empty.fence_and_close({0,0,1,0,account}) && owner.start_empty(empty,99)==Recovery::Ready);
  const auto permit=owner.bind_gateway(venue,directory,parents);
  Fact sent{};
  assert(permit && owner.try_route(f.quote(1),105,sent,beta)==Status::HandedOff);
  const Fact ack{0,Kind::Accepted,sent.plan,1,2,702};
  std::thread receiver([&] {
    Fact got{};
    Word ref{};
    assert(venue.bind_receiver(permit) && venue.try_receive(got,&ref) && ref==first);
    assert(venue.record(scope,ack));
  });
  receiver.join();
  assert(owner.try_report(scope,ack)==Status::ReportApplied && owner.retire_gateway());
  const std::array orders{CounterOrderQueryV1{902,buy,100,4,0,4,State::Working}};
  assert(venue.fence_and_close({1,2,2,0,account},orders));
  char path[]="/tmp/gtrader-allocation-XXXXXX";
  assert(::mkdtemp(path));
  {
    MemorySidecarV1 sidecar(std::filesystem::path(path)/"empty",scope,MemorySidecarOpenModeV1::CreateNew);
    auto next=instance();
    assert(sidecar.healthy());
    const auto result=sidecar.restore_owner(next,venue,105,1);
    Fact out{};
    assert(next.try_route(f.quote(2),106,out)==Status::ReconcileRequired && out==Fact{});
    assert(next.try_cancel(86,991,out)==Status::Unavailable && out==Fact{});
    assert(result==Recovery::Unavailable && !next.pending());
  }
  std::filesystem::remove_all(path);
}

// A quiet or locally denied quote is absent from the broker's orders.
// Retiring a live receiver must not turn that into a fresh empty account.
void preserve_private_watermarks(int scenario) {
  Fixture f;
  const Word limit=scenario==2 ? 1 : 4;
  const auto instance=[&] {
    return InMemoryExecutionV1(f.scope,limit,f.stream,31,f.initial,f.orders,f.slots,32,
        f.strategy,f.reference,MemoryProtectionV1{20241128,0,0,73,1});
  };
  SimulatedCounterV1 empty(scope,limit,1,1),venue(scope,limit,64,512);
  auto owner=instance();
  assert(empty.fence_and_close({0,0,1,0,account}) && owner.start_empty(empty,99)==Recovery::Ready);
  assert(owner.bind_gateway(venue));
  Fact out{};
  const Word last=scenario ? 1 : 0,barrier=last ? 101 : 99;
  if (last) {
    auto q=f.quote(1);
    if (scenario==1) q.ask_ticks=105;
    assert(owner.try_route(q,105,out)==(scenario==1 ? Status::NoSignal : Status::RiskRejected));
    assert(owner.try_route(f.quote(2),106,out)==Status::QuoteCapacity);
  }
  assert(owner.retire_gateway() && !owner.pending());
  assert(venue.fence_and_close({0,0,1,0,account}));
  auto next=instance();
  assert(next.start_empty(venue,last ? barrier : barrier-1)==Recovery::Incomplete);
  char path[]="/tmp/gtrader-watermark-XXXXXX";
  assert(::mkdtemp(path));
  {
    MemorySidecarV1 sidecar(std::filesystem::path(path)/"empty",scope,MemorySidecarOpenModeV1::CreateNew);
    assert(sidecar.restore_owner(next,venue,barrier-1,last)==Recovery::Incomplete);
    assert(!next.remaining_quote_capacity() && next.healthy());
    assert(sidecar.restore_owner(next,venue,barrier,last)==Recovery::Ready);
    assert(next.remaining_quote_capacity()==1);
    if (last) assert(next.try_route(f.quote(1),105,out)==Status::Unavailable);
    auto quiet=f.quote(last+1);
    quiet.ask_ticks=105;
    assert(next.try_route(quiet,105+last,out)==Status::NoSignal);
    assert(next.remaining_quote_capacity()==0);
  }
  std::filesystem::remove_all(path);
}

void reject_undersized_future_order() {
  Fixture f;
  f.orders.back().lots=f.strategy.lots-1;
  auto owner=f.owner();
  SimulatedCounterV1 empty(scope,4,1,1),venue(scope,4,64,512);
  assert(empty.fence_and_close({0,0,1,0,account}) && owner.start_empty(empty,99)==Recovery::Ready);
  assert(owner.healthy() && f.directory() && !owner.bind_gateway(venue,f.directory()));
}

// No sidecar consumer. A local limit rejection records no external order.
// After the first fill the next success must still take slot 1, not 2.
void submit_across_local_rejections(const Fixture& f) {
  auto owner=f.owner();
  SimulatedCounterV1 empty(scope,4,1,1),venue(scope,4,64,512);
  assert(empty.fence_and_close({0,0,1,0,account}) && owner.start_empty(empty,99)==Recovery::Ready);
  const auto permit=owner.bind_gateway(venue,f.directory());
  assert(permit);
  Fact sent{},none{};
  assert(owner.try_route(f.quote(1),105,none)==Status::Unavailable && none==Fact{});
  assert(owner.try_route(f.quote(1),105,none,{0,entries[1]})==Status::Unavailable);
  assert(owner.try_route(f.quote(1),105,sent,beta)==Status::HandedOff && sent==submit(1,0));
  assert(owner.try_route(f.quote(2),106,none,alpha)==Status::RiskRejected && none==Fact{});
  assert(owner.try_route(f.quote(2),106,none,alpha)==Status::Replay && owner.pending()==1);
  auto quiet=f.quote(3);
  quiet.ask_ticks=105;
  assert(owner.try_route(quiet,107,none,beta)==Status::NoSignal);
  std::binary_semaphore filled{0},sent_second{0};
  const Fact fill{0,Kind::Fill,sent.plan,1,2,702,0x4631,0,4,99}; // Trade ID "F1".
  std::thread receiver([&] {
    Fact got{};
    Word ref{};
    assert(venue.bind_receiver(permit) && !venue.try_receive(got));
    assert(venue.try_receive(got,&ref) && got==submit(1,0) && ref==first);
    assert(venue.record(scope,fill));
    filled.release();
    sent_second.acquire();
    assert(venue.try_receive(got,&ref) && got==submit(4,1) && ref==second);
    assert(!venue.try_receive(got,&ref) && !ref);
  });
  filled.acquire();
  assert(owner.try_report(scope,fill)==Status::ReportApplied && owner.reserved_lots()==0);
  assert(owner.try_route(f.quote(4),108,sent,alpha)==Status::HandedOff && sent==submit(4,1));
  // A verified quote tail larger than the order capacity must not burn
  // every remaining slot on the next handoff.
  for (Word q=5;q<70;++q) {
    quiet=f.quote(q);
    quiet.ask_ticks=105;
    assert(owner.try_route(quiet,104+q,none,beta)==Status::NoSignal);
  }
  assert(owner.try_route(f.quote(70),174,none,beta)==Status::RiskRejected);
  sent_second.release();
  receiver.join();
  assert(owner.pending()==3 && !owner.delivered() && owner.retire_gateway());
  assert(venue.orders().size()==2 && venue.facts().size()==3);
}

void exhausted_receipts_still_allow_cancellation() {
  Fixture f;
  auto owner=f.owner();
  SimulatedCounterV1 empty(scope,4,1,1),venue(scope,4,64,512);
  assert(empty.fence_and_close({0,0,1,0,account}) && owner.start_empty(empty,99)==Recovery::Ready);
  const auto permit=owner.bind_gateway(venue,f.directory());
  Fact sent{},none{},cancel{};
  assert(permit && owner.try_route(f.quote(1),105,sent,beta)==Status::HandedOff);
  for (Word q=2;q<=range.slots;++q)
    assert(owner.try_route(f.quote(q),104+q,none,alpha)==Status::RiskRejected && none==Fact{});
  assert(owner.pending()==1 && !owner.completed_commands() && owner.reserved_lots()==4);
  assert(owner.try_route(f.quote(65),169,none,alpha)==Status::SlotsExhausted && none==Fact{});
  assert(owner.try_route(f.quote(64),168,none,alpha)==Status::Replay);
  assert(owner.try_cancel(86,991,cancel)==Status::CancelRequested);
  const Fact cancelled{0,Kind::Cancelled,sent.plan,1,2,1100,0,991,4};
  std::thread receiver([&] {
    Fact got{};
    Word ref{};
    assert(venue.bind_receiver(permit));
    assert(venue.try_receive(got,&ref) && got==sent && ref==first);
    assert(venue.try_receive(got,&ref) && got==cancel && ref==first);
    assert(!venue.try_receive(got,&ref) && venue.record(scope,cancelled));
  });
  receiver.join();
  assert(owner.try_report(scope,cancelled)==Status::ReportApplied);
  assert(owner.try_route(f.quote(65),169,none,alpha)==Status::SlotsExhausted && none==Fact{});
  assert(owner.pending()==3 && owner.healthy() && owner.retire_gateway());
}

// Independent issued-reference evidence and query rows both arrive in
// reverse order. Only the successful submits at quotes 1 and 4 took slots.
struct Cut : Fixture {
  CounterAuthorityV1 a{};
  CounterSnapshotV1 q{};
  explicit Cut(bool enumerate,bool cancelled=false) {
    a.reference=reference;
    a.scope=::scope;
    a.account={"SIM","investor","unit","EX","F","cash","USD","futures",20241128};
    a.login={3,7,20241128,"SIM",std::to_string(second)};
    q.login=a.login;
    a.parent_orders=a.unsettled_adjustments=a.missing_originals=0;
    a.cut=91+cancelled;
    a.retired_epoch=42+cancelled;
    a.exclusive_epoch=a.retired_epoch+1;
    a.query_requests={11,12,13,14};
    a.config_version=73;
    a.strategy=strategy;
    a.old_sender_isolated=a.exclusive=a.zero_opening=a.final_cut=true;
    a.request_count=2+cancelled;
    a.order_count=2;
    a.trade_count=1;
    a.last_quote=70;
    a.quote_barrier=170;
    a.max_lots=4;
    a.opening_balance=176;
    a.margin_per_lot=10;
    a.fee_per_lot=1;
    a.strategy_directory=directory();
    assert(a.strategy_directory);
    a.issued_strategy_binding=a.strategy_directory->binding();
    if (enumerate) {
      a.enumerated.emplace(CounterEnumerationV1{range,3,7,a.cut,11,12,true,true,true,{}});
    } else {
      auto& proof=a.numbered.emplace();
      proof.range=range;
      proof.sources={{3,7,{second,first}}};
    }
    if (cancelled) (enumerate ? a.enumerated->cancels : a.numbered->cancels).emplace(second,991);
    q.account=a.account;
    for (std::size_t i=0;i<q.ends.size();++i) q.ends[i]={a.query_requests[i],a.cut,true,0};
    q.orders={
        {{3,7,std::to_string(second)},"E2",buy,100,4,0,4,State::Working,true,true},
        {{3,7,std::to_string(first)},"E1",buy,100,4,4,0,State::Filled,true,true}};
    q.trades={{"E1",std::to_string(first),"F1",buy,4,99,true}};
    q.position=CounterPositionV1{4,0,0,0,0,0,40,40};
    q.funds=CounterFundsV1{172,88,40,40,0,4,4};
    if (cancelled) {
      q.orders.front().status=State::Cancelled;
      q.orders.front().working=0;
      q.position->frozen_margin=0;
      q.funds=CounterFundsV1{172,132,40,0,0,0,4};
    }
  }
};

void query_only(bool enumerate) {
  Cut f(enumerate);
  auto owner=f.owner();
  CounterRecoveryV1 claim(f.a);
  assert(claim.restore(owner,f.q)==Recovery::Ready && !claim.receiver_permit());
  const auto& q=f.q;
  assert(claim.strategy_for_order(q.account,q.orders.back().client,"E1")==beta.instance);
  assert(claim.strategy_for_order(q.account,q.orders.front().client,"E2")==alpha.instance);
  assert(claim.strategy_for_trade(q.account,q.trades.front())==beta.instance);
  const auto fill=claim.known_fill(q.account,q.trades.front());
  assert(fill && fill->plan==submit(1,0).plan && fill->quote_sequence==1);
  assert(claim.replay_fill(owner,q.account,q.trades.front())==Status::Replay);
  const auto pending=owner.pending();
  Fact none=*fill;
  assert(owner.try_route(f.quote(71),175,none)==Status::Unavailable && none==Fact{});
  assert(owner.try_route(f.quote(71),175,none,beta)==Status::Unavailable && none==Fact{});
  assert(owner.try_cancel(87,991,none)==Status::Unavailable && none==Fact{});
  assert(owner.pending()==pending && owner.position_lots()==4 && owner.reserved_lots()==4);
}

void cancel_and_resume(bool enumerate) {
  Cut f(enumerate);
  auto owner=f.owner();
  CounterSendFenceV1 sender(scope,42);
  SimulatedCounterV1 venue(scope,4,64,512);
  CounterRecoveryV1 claim(f.a,sender);
  assert(claim.restore(owner,f.q,nullptr,&venue)==Recovery::Ready);
  assert(venue.orders().size()==2 && venue.orders()[0].submit==submit(1,0) &&
         venue.orders()[1].submit==submit(4,1));
  Fact cancel{},none{};
  assert(owner.try_route(f.quote(70),174,none,beta)==Status::Unavailable && none==Fact{});
  assert(owner.try_cancel(87,991,cancel)==Status::CancelRequested && cancel.plan==submit(4,1).plan);
  assert(owner.try_cancel(87,991,none)==Status::Replay && none==Fact{});
  const Fact cancelled{0,Kind::Cancelled,cancel.plan,4,4,1100,0,991,4};
  std::thread receiver([&] {
    Fact got{};
    Word ref{};
    assert(venue.bind_receiver(claim.receiver_permit()));
    assert(venue.try_receive(got,&ref) && got==cancel && ref==second);
    assert(venue.record(scope,cancelled));
  });
  receiver.join();
  assert(owner.try_report(scope,cancelled)==Status::ReportApplied);
  assert(owner.retire_gateway());

  Cut next(!enumerate,true);
  auto successor=next.owner();
  SimulatedCounterV1 replacement(scope,4,64,512);
  CounterRecoveryV1 regrant(next.a,sender);
  assert(regrant.restore(successor,next.q,nullptr,&replacement)==Recovery::Ready);
  assert(replacement.orders().size()==2 && replacement.orders()[1].cancel_request_id==991);
  assert(successor.position_lots()==4 && successor.reserved_lots()==0);
  assert(successor.try_cancel(87,991,none)==Status::Replay && none==Fact{});
  Fact sent{};
  assert(successor.try_route(next.quote(71),175,sent,beta)==Status::HandedOff);
  assert(sent==submit(71,2));
  std::thread resumed([&] {
    Fact got{};
    Word ref{};
    assert(replacement.bind_receiver(regrant.receiver_permit()));
    assert(replacement.try_receive(got,&ref) && got==sent && ref==base+141);
    assert(!replacement.try_receive(got,&ref));
  });
  resumed.join();
  assert(successor.retire_gateway());
}

// A broker rejection, unlike a local risk refusal, owns a real submit slot.
void retain_external_rejection(bool enumerate) {
  Cut f(enumerate);
  auto& rejected=f.q.orders.front();
  rejected.status=State::Rejected;
  rejected.order_sys_id.clear();
  rejected.working=0;
  f.q.position->frozen_margin=0;
  f.q.funds=CounterFundsV1{172,132,40,0,0,0,4};
  auto owner=f.owner();
  CounterSendFenceV1 sender(scope,42);
  SimulatedCounterV1 venue(scope,4,64,512);
  CounterRecoveryV1 claim(f.a,sender);
  assert(claim.restore(owner,f.q,nullptr,&venue)==Recovery::Ready);
  assert(venue.orders().size()==2 && venue.orders()[1].rejected &&
         venue.orders()[1].submit==submit(4,1));
  assert(claim.strategy_for_order(f.q.account,rejected.client,"")==alpha.instance);
  Fact sent{};
  assert(owner.try_route(f.quote(71),175,sent,beta)==Status::HandedOff && sent==submit(71,2));
  std::thread receiver([&] {
    Fact got{};
    Word ref{};
    assert(venue.bind_receiver(claim.receiver_permit()));
    assert(venue.try_receive(got,&ref) && got==sent && ref==base+141);
  });
  receiver.join();
  assert(owner.retire_gateway());
}

// A large issued range does not require a replay vector for every potential
// number. At the very end the issued limit wins over unused local capacity.
void final_issued_reference() {
  Cut f(true);
  constexpr Word ceiling=9000000000ULL;
  auto r=range;
  r.max_quote=f.a.strategy.max_sequence=f.strategy.max_sequence=ceiling;
  std::array<Entry,100> roster{};
  roster[0]=alpha.instance;
  roster[1]=beta.instance;
  for (Word k=2;k<roster.size();++k) roster[k]={11,202+k,4};
  r.strategy_count=roster.size();
  f.a.enumerated->range=r;
  f.a.strategy_directory=Directory::make(r,3,7,roster,f.slots);
  assert(f.a.strategy_directory);
  f.a.issued_strategy_binding=f.a.strategy_directory->binding();
  f.a.last_quote=ceiling-2;
  f.a.quote_barrier=100+f.a.last_quote;
  auto& rejected=f.q.orders.front();
  f.a.login.maximum_ref=f.q.login.maximum_ref=rejected.client.order_ref=std::to_string(base+300);
  rejected.status=State::Rejected;
  rejected.order_sys_id.clear();
  rejected.working=0;
  f.q.position->frozen_margin=0;
  f.q.funds=CounterFundsV1{172,132,40,0,0,0,4};
  auto owner=f.owner(8);
  CounterSendFenceV1 sender(scope,42);
  SimulatedCounterV1 venue(scope,4,64,512);
  CounterRecoveryV1 claim(f.a,sender);
  assert(claim.restore(owner,f.q,nullptr,&venue)==Recovery::Ready);
  assert(owner.remaining_quote_capacity()==2);
  assert(claim.strategy_for_order(f.q.account,rejected.client,"")==alpha.instance);
  assert(claim.strategy_for_trade(f.q.account,f.q.trades.front())==beta.instance);
  Fact sent{},none{};
  auto quiet=f.quote(ceiling-1);
  quiet.ask_ticks=105;
  assert(owner.try_route(quiet,103+ceiling,none,beta)==Status::NoSignal);
  assert(owner.remaining_quote_capacity()==1);
  const CounterStrategyInputV1 last{99,roster.back()};
  assert(owner.try_route(f.quote(ceiling),104+ceiling,sent,last)==Status::HandedOff);
  assert(sent==submit(ceiling,2) && owner.remaining_quote_capacity()==0);
  assert(owner.try_route(f.quote(ceiling),104+ceiling,none,last)==Status::Replay);
  assert(owner.try_route(f.quote(ceiling+1),105+ceiling,none,last)==Status::Unavailable);
  std::thread receiver([&] {
    Fact got{};
    Word ref{};
    assert(venue.bind_receiver(claim.receiver_permit()));
    assert(venue.try_receive(got,&ref) && got==sent && ref==999999999999ULL);
    assert(!venue.try_receive(got,&ref));
  });
  receiver.join();
  assert(owner.retire_gateway());
}

// Quiet observations and local refusals do not appear in the broker's rows.
// Changing the local budget must not allow either lower bound to move back.
void change_budget_on_takeover(bool enumerate) {
  Cut f(enumerate);
  auto owner=f.owner(2);
  CounterSendFenceV1 sender(scope,42);
  SimulatedCounterV1 venue(scope,4,64,512);
  CounterRecoveryV1 claim(f.a,sender);
  assert(claim.restore(owner,f.q,nullptr,&venue)==Recovery::Ready);
  Fact none{};
  auto quiet=f.quote(71);
  quiet.ask_ticks=105;
  assert(owner.try_route(quiet,175,none,beta)==Status::NoSignal);
  assert(owner.try_route(f.quote(72),176,none,beta)==Status::RiskRejected);
  assert(owner.remaining_quote_capacity()==0);
  assert(owner.try_route(f.quote(73),177,none,beta)==Status::QuoteCapacity);
  assert(owner.try_route(f.quote(72),176,none,beta)==Status::Replay);
  assert(owner.retire_gateway());
  for (int attempt=0;attempt<3;++attempt) {
    Cut next(!enumerate);
    next.a.retired_epoch=43;
    next.a.exclusive_epoch=44;
    next.a.last_quote=72-(attempt==0);
    next.a.quote_barrier=172-(attempt==1);
    auto successor=next.owner(5);
    SimulatedCounterV1 replacement(scope,4,64,512);
    CounterRecoveryV1 regrant(next.a,sender);
    const auto result=regrant.restore(successor,next.q,nullptr,&replacement);
    if (attempt<2) {
      assert(result!=Recovery::Ready && !regrant.receiver_permit());
      continue;
    }
    assert(result==Recovery::Ready && successor.remaining_quote_capacity()==5);
    assert(successor.try_route(next.quote(72),176,none,beta)==Status::Unavailable);
    auto fresh=next.quote(73);
    fresh.ask_ticks=105;
    assert(successor.try_route(fresh,177,none,beta)==Status::NoSignal);
    assert(successor.remaining_quote_capacity()==4 && successor.retire_gateway());
  }
}

void reject_incomplete_or_changed_cut(bool enumerate) {
  enum Case { DirectoryMissing,ReceiptMissing,LegacyReceipt,OtherSession,Unclosed,
              DuplicateQuote,LongReference,OutOfRange,WrongFill,NewLogin,FutureRef,InvalidRef,End };
  for (int change=DirectoryMissing;change<End;++change) {
    Cut f(enumerate);
    auto& a=f.a;
    auto& q=f.q;
    const auto renumber=[&](Word ref) {
      q.orders.front().client.order_ref=std::to_string(ref);
      if (a.numbered) a.numbered->sources.front().references.front()=ref;
    };
    switch (change) {
      case DirectoryMissing: a.strategy_directory.reset(); break;
      case ReceiptMissing: a.issued_strategy_binding.clear(); break;
      case LegacyReceipt: {
        auto other=range;
        other.dense=false;
        a.issued_strategy_binding=Directory::make(other,3,7,entries,f.slots)->binding();
        break;
      }
      case OtherSession: ++q.orders.front().client.session; break;
      case Unclosed:
        if (enumerate) a.enumerated->prior_requests_final=false;
        else a.numbered->sources.front().references.pop_back();
        break;
      case DuplicateQuote: renumber(base); break;
      case LongReference: q.orders.front().client.order_ref.push_back('0'); break;
      case OutOfRange: renumber(base+386); break;
      case WrongFill: q.trades.front().order_ref=std::to_string(second); break;
      case NewLogin: ++a.login.session; q.login=a.login; break;
      case FutureRef: a.login.maximum_ref=q.login.maximum_ref=std::to_string(base+140); break;
      case InvalidRef: a.login.maximum_ref=q.login.maximum_ref="abc"; break;
    }
    auto owner=f.owner();
    SimulatedCounterV1 venue(scope,4,64,512);
    CounterSendFenceV1 sender(scope,42);
    CounterRecoveryV1 claim(a,sender);
    assert(claim.restore(owner,q,nullptr,&venue)!=Recovery::Ready);
    assert(!owner.healthy() && !claim.receiver_permit() && venue.facts().empty());
    assert(!claim.strategy_for_order(q.account,q.orders.back().client,"E1"));
    assert(!claim.strategy_for_trade(q.account,q.trades.front()));
  }
}
} // namespace

int main() {
  for (int test=0;test<3;++test) preserve_private_watermarks(test);
  reference_limits_and_layout_identity();
  final_issued_reference();
  reject_undersized_future_order();
  for (bool dense:{false,true})
    for (bool pooled:{false,true}) private_stream_cannot_strip_directory(dense,pooled);
  submit_across_local_rejections(Fixture{});
  exhausted_receipts_still_allow_cancellation();
  for (bool enumerate:{false,true}) {
    query_only(enumerate);
    cancel_and_resume(enumerate);
    change_budget_on_takeover(enumerate);
    retain_external_rejection(enumerate);
    reject_incomplete_or_changed_cut(enumerate);
  }
}
