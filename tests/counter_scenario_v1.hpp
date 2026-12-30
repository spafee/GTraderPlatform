#pragma once
#ifdef NDEBUG
#undef NDEBUG
#endif
#include "in_memory_execution_fixture.hpp"
#include <gtrader/execution_projection/continuous_counter_v1.hpp>
#include <cstdlib>
#ifdef TEST_CTP
#include "ctp_protocol_fixture_v1.hpp"
#elif defined(TEST_IBKR)
#include "ibkr_protocol_fixture_v1.hpp"
#elif defined(TEST_CQG)
#include "cqg_protocol_fixture_v1.hpp"
#elif defined(TEST_TAP)
#include "tap_protocol_fixture_v1.hpp"
#endif

namespace {
using namespace gtrader::execution_projection;
using namespace gtrader::execution_projection::counter;
#ifdef TEST_CTP
using F=CtpFixture;
#elif defined(TEST_IBKR)
using F=IbkrFixture;
#elif defined(TEST_CQG)
using F=CqgFixture;
#elif defined(TEST_TAP)
using F=TapFixture;
#endif
#if defined(TEST_IBKR) || defined(TEST_CQG)
constexpr Text sys1="1001",sys2="1002";
#else
constexpr Text sys1=" 001",sys2=" 002";
#endif
using P=F::Protocol;
using Bridge=ContinuousCounterV1<P>;
using Step=BusinessStepV1;
using Risk=CounterPositionRiskV1;

auto start(const std::filesystem::path& path,Offset offset=Offset::Open,Risk::Initial initial={},
           std::shared_ptr<ICounterEvidenceV1> evidence={},
           std::shared_ptr<const TapTraderModeV1> trader={}) {
  const auto b=F::binding();
  BusinessGroupConfigV1 a{{1,99,7,11},{},{5,{}},{7,99,99,11,5},95,12,32};
  BusinessPartitionV1 p{b.scope,gtrader::test::MemoryFixture{}.strategy,b.reference,
                        902,1,802,602,8,91,43,1,{}};
  p.order_capacity=p.strategy.max_sequence=2;
  a.partitions.push_back(p);
  a.active_slots=2;
  MemoryBusinessGroupV1::Replay::Funding terms{a.group,10,p.reference.currency,90000,100,2};
  auto make=[&](const Binding& binding) {
    return Bridge::start(binding,a,{a.group,20241128,1,90},{4,1ULL<<30,18,100},
                         terms,path,4,0,offset,initial,evidence,{},trader);
  };
  auto wrong=b;
  ++wrong.reference.instrument.price_tick.coefficient;
  assert(!make(wrong));
  auto g=make(b);
  if (!capabilities(P::vendor).supports(offset)) {
    assert(!g);
    return g;
  }
  assert(g && g->connect(11) && g->login(11,F::login()));
  assert(g->stage()==Stage::Synchronizing);
  assert(!g->activate({b.scope,7,11,701,true}));
  return g;
}

template<class T,class Native>
T query(Bridge& g,Query kind,U id,const Native& row) {
  Request r{kind,11,id};
  assert(g.query(r));
#ifdef TEST_CTP
  CThostFtdcRspInfoField info{};
  auto first=P::response(kind,11,int(id),false,&info);
  auto last=P::response(kind,11,int(id),true,nullptr);
  info.ErrorID=11;
  assert(P::response(kind,11,int(id),true,&info).error==11);
#elif defined(TEST_TAP)
  TapQueryMapV1 sessions(F::binding(),11);
  assert(sessions.record(r,id+1000));
  auto first=sessions.response(kind,11,id+1000,ITapTrade::APIYNFLAG_NO,0);
  auto last=sessions.response(kind,11,id+1000,ITapTrade::APIYNFLAG_YES,0);
  assert(sessions.response(kind,11,id+1000,'?',0).error);
#else
  Page first{r,false,0},last{r,true,0};
#endif
  assert(g.page(first,&row) && !g.rows(r));
  assert(g.end(last));
  auto rows=g.rows(r);
  assert(rows && rows->size()==1);
  return std::get<T>(rows->front());
}

void sequence(const std::filesystem::path& dir) {
  auto g=start(dir/"mixed");
  const auto b=F::binding();
  auto inst=query<Instrument>(*g,Query::Instrument,1,F::instrument());
  assert(inst.tick==b.reference.instrument.price_tick && inst.tradable);
  auto funds=query<Funds>(*g,Query::Funds,2,F::funds());
  assert(funds.currency.view()==b.reference.currency.code);
#ifdef TEST_CQG
  assert(!funds.available && funds.purchasing_power==90000);
#else
  assert(funds.available==90000);
#endif
  assert(g->stage()==Stage::Synchronizing && !g->activate({b.scope,7,10,701,true}));
  assert(g->activate({b.scope,7,11,701,true}) && g->subscribe());
  Ticket a{},z{};
  assert(g->depth({11,1,103,104},F::depth(),105,105,a)==Step::Reserved);
  assert(g->latest()->bid_ticks==98 && g->latest()->ask_ticks==99);
  assert(g->submit(a,Id("000001"),106)==Step::Submitted);
  F::check_insert(g->protocol(),Offset::Open);
  assert(g->depth({11,2,107,108},F::depth(),109,109,z)==Step::Reserved);
  assert(a!=z && g->submit(z,Id("000002"),110)==Step::Submitted);
  assert(g->owner().exposure(10)->held==8);
  auto second=F::order("000002",sys2,State::Working,0);
  auto first=F::order("000001",sys1,State::Working,0);
  assert(g->order(11,F::order("000002","",State::Pending,0),110)==Outcome::Pending);
  assert(g->order(11,second,111)==Outcome::Applied);
  assert(g->order(11,first,112)==Outcome::Applied);
  auto trade=F::trade("000001",sys1,"000123",1);
  assert(g->trade(11,trade,113)==Outcome::Applied);
  assert(g->trade(11,trade,114)==Outcome::Duplicate);
  assert(g->order(11,F::order("000001",sys1,State::Partial,1),115)==Outcome::Duplicate);
  auto position=query<Position>(*g,Query::Position,3,F::position());
  assert(position.direction==Direction::Long && position.lots==1);
  assert(g->owner().position(10,7,99)==1);
  assert(g->trade(11,F::trade("000002",sys2,"000124",4),116)==Outcome::Applied);
  assert(g->order(11,F::order("000002",sys2,State::Filled,4),117)==Outcome::Duplicate);
  assert(g->cancel(a,801,118)==Step::CancelRequested);
  F::check_cancel(g->protocol(),sys1);
  assert(g->order(11,F::order("000001",sys1,State::CancelPending,1),119)==Outcome::Pending);
  auto cancelled=F::order("000001",sys1,State::Cancelled,1);
  assert(g->order(11,cancelled,120)==Outcome::Applied);
  auto o=query<Order>(*g,Query::Order,4,cancelled);
  auto t=query<Trade>(*g,Query::Trade,5,trade);
  assert(o.reference.view()=="000001" && o.system.view()==sys1 && o.filled==1 &&
         o.state==State::Cancelled && t.system==o.system && t.execution.view()=="000123" &&
         t.price_ticks==99 && t.lots==1);
  // Queries have no posting authority. Even confirmed cancellation retains
  // the unfilled quantity for subsequent late-fill reconciliation.
  assert(g->owner().position(10,7,99)==5 && g->owner().exposure(10)->held==3);
  const auto longs=g->positions().position(Direction::Long);
  assert(longs.today==5 && longs.pending_open==3 && !longs.yesterday);
  assert(g->unsubscribe() && !g->latest());
  g->disconnect();
  auto next=F::login();
#ifdef TEST_CTP
  ++next.trader.SessionID;
#endif
  assert(g->connect(12) && g->login(12,next) && g->stage()==Stage::ReadOnly);
  Request old{Query::Order,12,1};
  assert(g->query(old) && g->page({old,true,0},&cancelled));
  auto previous=g->rows(old);
  assert(previous && previous->size()==1 && std::get<Order>(previous->front()).system==o.system);
  assert(!g->activate({b.scope,7,12,801,true}) && g->submit(a,Id("000003"),121)==Step::Refused);
  assert(g->owner().exposure(10)->held==3);
  assert(g->positions().position(Direction::Long)==longs);
}

#if defined(TEST_CTP) || defined(TEST_TAP)
void buy_to_close(const std::filesystem::path& path,Offset offset) {
  const bool today=offset==Offset::CloseToday;
  const bool mixed=offset==Offset::Close;
  // The generic TAP close takes three prior lots and one today lot. The
  // explicit CTP offsets must leave the other bucket completely untouched.
  Risk::Initial initial{3,2,today ? 4U : mixed ? 2U : 1U,
                        today ? 1U : mixed ? 3U : 4U,Risk::CloseRule::YesterdayFirst};
  auto g=start(path,offset,initial);
  const auto b=F::binding();
  assert(query<Instrument>(*g,Query::Instrument,1,F::instrument()).tradable);
  assert(g->activate({b.scope,7,11,701,true}) && g->subscribe());
  const auto longs=g->positions().position(Direction::Long);
  auto shorts=[&] { return g->positions().position(Direction::Short); };
  Ticket a{},blocked{};
  assert(g->depth({11,1,103,104},F::depth(),105,105,a)==Step::Reserved);
  assert(shorts().frozen_today==(today ? 4U : mixed ? 1U : 0U));
  assert(shorts().frozen_yesterday==4-shorts().frozen_today && shorts().available()==1);
  assert(g->submit(a,Id("000001"),106)==Step::Submitted);
  F::check_insert(g->protocol(),offset);
  assert(g->depth({11,2,107,108},F::depth(),109,109,blocked)==Step::Observed);
  assert(blocked==Ticket{} && g->latest()->sequence==2 && g->owner().exposure(10)->held==4);
  // Use the inspected outbound offset verbatim in native callbacks.
  auto status=[&](State state,U n) {
    auto r=F::order("000001",sys1,state,n);
#ifdef TEST_CTP
    r.CombOffsetFlag[0]=g->protocol().input.CombOffsetFlag[0];
#else
    r.PositionEffect=g->protocol().input.PositionEffect;
#endif
    return r;
  };
  auto execution=[&](Text id) {
    auto r=F::trade("000001",sys1,id,1);
#ifdef TEST_CTP
    r.OffsetFlag=g->protocol().input.CombOffsetFlag[0];
#else
    r.PositionEffect=g->protocol().input.PositionEffect;
#endif
    return r;
  };
  assert(g->order(11,status(State::Working,0),110)==Outcome::Applied);
  assert(g->trade(11,execution("000123"),111)==Outcome::Applied);
  assert(shorts().available()==1 && shorts().frozen_today+shorts().frozen_yesterday==3);
  assert(g->cancel(a,801,112)==Step::CancelRequested);
  F::check_cancel(g->protocol(),sys1);
  assert(g->order(11,status(State::Cancelled,1),113)==Outcome::Applied);
  assert(shorts().available()==1 && !g->confirm(a,{703,1,4,true,false}));
  const auto late=execution("000124");
  assert(g->trade(11,late,114)==Outcome::Applied);
  assert(g->trade(11,late,115)==Outcome::Duplicate);
  const auto pending=shorts();
  assert(pending.today==(today || mixed ? 2U : 1U) && pending.yesterday==3-pending.today);
  assert(pending.frozen_today==(today ? 2U : mixed ? 1U : 0U));
  assert(pending.frozen_yesterday==2-pending.frozen_today && pending.available()==1);
  const auto o=query<Order>(*g,Query::Order,2,status(State::Cancelled,2));
  const auto t=query<Trade>(*g,Query::Trade,3,late);
  assert(o.offset==offset && t.offset==offset && o.filled==2 && o.system==t.system);
  assert(!g->confirm(a,{703,1,4,true,true}) && shorts()==pending);
  assert(g->confirm(a,{704,2,5,true,true}) && g->confirm(a,{704,2,5,true,true}));
  assert(shorts().available()==3 && g->positions().position(Direction::Long)==longs);
  assert(g->owner().exposure(10)->held==2);
}
#endif

void close_capabilities(const std::filesystem::path& dir) {
#ifdef TEST_CTP
  buy_to_close(dir/"today",Offset::CloseToday);
  buy_to_close(dir/"prior",Offset::CloseYesterday);
#elif defined(TEST_TAP)
  buy_to_close(dir/"mixed-close",Offset::Close);
  assert(!start(dir/"unsupported-prior",Offset::CloseYesterday));
  auto g=start(dir/"unsupported-today",Offset::CloseToday,{0,0,4,0});
  assert(query<Instrument>(*g,Query::Instrument,1,F::instrument()).tradable);
  assert(!g->activate({F::binding().scope,7,11,701,true}));
  assert(g->stage()==Stage::Synchronizing && g->positions().position(Direction::Short).available()==4);
#else
  assert(!start(dir/"unsupported-close",Offset::Close));
#endif
}

void exceptions(const std::filesystem::path& dir) {
  for (auto state:{State::Rejected,State::Filled,State::Working}) {
    auto g=start(dir/std::to_string(int(state)));
    assert(query<Instrument>(*g,Query::Instrument,1,F::instrument()).tradable);
    assert(g->activate({F::binding().scope,7,11,701,true}) && g->subscribe());
    Ticket t{};
    assert(g->depth({11,1,103,104},F::depth(),105,105,t)==Step::Reserved);
    assert(g->submit(t,Id("000001"),106)==Step::Submitted);
    auto order=F::order("000001",sys1,state,state==State::Filled ? 4 : 0);
    if (state==State::Rejected) {
      assert(g->order(11,order,107)==Outcome::Applied);
      assert(g->owner().exposure(10)->held==4);
    } else {
      // Cumulative volume without individual trades or stale connection.
      assert(g->order(state==State::Filled ? 11 : 10,order,107)==Outcome::Frozen);
      assert(!g->owner().position(10,7,99).value() && g->owner().exposure(10)->held==4);
    }
  }
}

void effects() {
  const auto b=F::binding();
  for (auto effect:{Offset::Open,Offset::Close,Offset::CloseToday,Offset::CloseYesterday,
                   Offset::Unknown,Offset::Net}) {
    P protocol;
    assert(protocol.login(b,F::login()));
    Submit input{{7,902},{0,MemoryRouteKindV1::Submit,
        {602,101,1,10,902,1,802,7,99,4,501,Side::Buy,100,31},1,0,602,0,0,4},
        Id("000001"),effect};
    const bool supported=effect==Offset::Open ||
      ((P::vendor==Vendor::Ctp || P::vendor==Vendor::Tap) &&
       (effect==Offset::Close || effect==Offset::CloseToday)) ||
      (P::vendor==Vendor::Tap && effect==Offset::Net) ||
      (P::vendor==Vendor::Ctp && effect==Offset::CloseYesterday);
    assert(protocol.insert(b,input)==supported);
    if (supported) F::check_insert(protocol,effect);
  }
}
}

static int exercise_counter() {
  char tmp[]="/tmp/counter-sdk-XXXXXX";
  assert(mkdtemp(tmp));
  static_assert(!std::is_convertible_v<Bridge*,ITradeGateway*>);
  F::check_protocol();
  effects();
  sequence(tmp);
  close_capabilities(tmp);
  exceptions(tmp);
  std::filesystem::remove_all(tmp);
  return 0;
}
