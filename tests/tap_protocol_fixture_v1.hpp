#pragma once
#include <gtrader/execution_projection/tap_protocol_v1.hpp>
#include <gtrader/execution_projection/offline_gateway_v1.hpp>
#ifdef TEST_TAP
#include "in_memory_execution_fixture.hpp"
#include <gtrader/execution_projection/continuous_counter_v1.hpp>
#endif
#include <cassert>
#include <cstdlib>

namespace gtrader::execution_projection::counter {
struct TapFixture {
  using Protocol=TapProtocol;
  static Binding binding() {
    return {Vendor::Tap,{1,10,7,99,31,90,7,42,20241128,300,20,3,7},
      {{1,1,"USD",2},{2,1,"America/Chicago"},{1,10,300,1},
       {7,99,1,1,2,{25,2},{1,0},{50,0}}},
      {},Id("user"),Id("invest"),Id("invest"),Id("CME"),Id("ES"),Id("2412"),Id("USD")};
  }
  static void set(auto& field,Text value) {
    if (!value.empty() && !offline::put(field,value)) std::abort();
  }
  static void product(auto& r) {
    set(r.ExchangeNo,"CME");
    set(r.CommodityNo,"ES");
    r.CommodityType=ITapTrade::TAPI_COMMODITY_TYPE_FUTURES;
  }
  static void contract(auto& r) {
    set(r.ContractNo1,"2412");
    r.CallOrPutFlag1=r.CallOrPutFlag2=ITapTrade::TAPI_CALLPUT_FLAG_NONE;
  }
  static void account(auto& r) {
    product(r);
    set(r.AccountNo,"invest");
    set(r.ContractNo,"2412");
    r.CallOrPutFlag=ITapTrade::TAPI_CALLPUT_FLAG_NONE;
  }
  static Protocol::Login login() {
    Protocol::Login l{};
    set(l.trader.UserNo,"user");
    set(l.market.UserNo,"user");
    set(l.trader.TradeDate,"2024-11-28");
    set(l.market.TradeDate,"2024-11-28");
    set(l.account.AccountNo,"invest");
    l.account.AccountState=ITapTrade::TAPI_ACCOUNT_STATE_NORMAL;
    l.account.AccountTradeRight=ITapTrade::TAPI_ACCOUNT_TRADING_RIGHT_NORMAL;
    l.market_ready=true;
    l.trade_ready=0;
    return l;
  }
  static Protocol::Depth depth() {
    Protocol::Depth r{};
    product(r.Contract.Commodity);
    contract(r.Contract);
    set(r.CurrencyNo,"USD");
    set(r.DateTimeStamp,"2024-11-28 09:30:00.100");
    r.TradingState='3';
    r.QBidPrice[0]=24.5;
    r.QAskPrice[0]=24.75;
    r.QBidQty[0]=2;
    r.QAskQty[0]=4;
    return r;
  }
  static Protocol::NativeOrder order(Text ref,Text sys,State state,U filled) {
    Protocol::NativeOrder r{};
    account(r);
    set(r.RefString,ref);
    set(r.OrderNo,sys);
    set(r.OrderInsertUserNo,"user");
    r.ServerFlag='S';
    r.OrderType=ITapTrade::TAPI_ORDER_TYPE_LIMIT;
    r.OrderSource=ITapTrade::TAPI_ORDER_SOURCE_PROGRAM;
    r.TimeInForce=ITapTrade::TAPI_ORDER_TIMEINFORCE_GFD;
    r.OrderSide=ITapTrade::TAPI_SIDE_BUY;
    r.PositionEffect=ITapTrade::TAPI_PositionEffect_OPEN;
    r.HedgeFlag=ITapTrade::TAPI_HEDGEFLAG_T;
    r.CallOrPutFlag2=ITapTrade::TAPI_CALLPUT_FLAG_NONE;
    r.IsDeleted=r.IsBackInput=r.IsAddOne=r.AddOneIsValid=ITapTrade::APIYNFLAG_NO;
    r.OrderPrice=25;
    r.OrderQty=4;
    r.OrderMatchQty=static_cast<ITapTrade::TAPIUINT32>(filled);
    switch (state) {
      case State::Pending: r.OrderState=ITapTrade::TAPI_ORDER_STATE_SUBMIT; break;
      case State::Working: r.OrderState=ITapTrade::TAPI_ORDER_STATE_QUEUED; break;
      case State::Partial: r.OrderState=ITapTrade::TAPI_ORDER_STATE_PARTFINISHED; break;
      case State::Filled: r.OrderState=ITapTrade::TAPI_ORDER_STATE_FINISHED; break;
      case State::Cancelled:
        r.OrderState=filled ? ITapTrade::TAPI_ORDER_STATE_LEFTDELETED :
                              ITapTrade::TAPI_ORDER_STATE_CANCELED;
        break;
      case State::Rejected:
        r.ErrorCode=1;
        r.OrderState=ITapTrade::TAPI_ORDER_STATE_FAIL;
        break;
      case State::CancelPending: r.OrderState=ITapTrade::TAPI_ORDER_STATE_CANCELING; break;
      default: r.OrderState=ITapTrade::TAPI_ORDER_STATE_DELETED; break;
    }
    return r;
  }
  static Protocol::NativeTrade trade(Text,Text sys,Text id,U lots) {
    Protocol::NativeTrade r{};
    account(r);
    set(r.OrderNo,sys);
    set(r.MatchNo,id);
    r.ServerFlag='S';
    r.MatchSource=ITapTrade::TAPI_MATCH_SOURCE_PROGRAM;
    r.MatchSide=ITapTrade::TAPI_SIDE_BUY;
    r.PositionEffect=ITapTrade::TAPI_PositionEffect_OPEN;
    r.MatchQty=static_cast<ITapTrade::TAPIUINT32>(lots);
    r.MatchPrice=24.75;
    r.IsDeleted=r.IsAddOne=ITapTrade::APIYNFLAG_NO;
    return r;
  }
  static Protocol::NativePosition position() {
    Protocol::NativePosition r{};
    account(r);
    set(r.PositionNo," 0000101");
    set(r.CommodityCurrencyGroup,"USD");
    set(r.CommodityCurrency,"USD");
    r.MatchSide=ITapTrade::TAPI_SIDE_BUY;
    r.HedgeFlag=ITapTrade::TAPI_HEDGEFLAG_T;
    r.PositionQty=1;
    r.IsHistory=ITapTrade::APIYNFLAG_NO;
    return r;
  }
  static Protocol::NativeFunds funds() {
    Protocol::NativeFunds r{};
    set(r.AccountNo,"invest");
    set(r.CurrencyGroupNo,"USD");
    set(r.CurrencyNo,"USD");
    r.Balance=1000;
    r.Equity=1020;
    r.Available=900;
    r.AccountIntialMargin=100;
    r.FrozenDeposit=10;
    r.FrozenFee=1;
    r.FrozenFund=9;
    return r;
  }
  static Protocol::NativeInstrument instrument() {
    Protocol::NativeInstrument r{};
    product(r.commodity);
    product(r.contract);
    contract(r.contract);
    set(r.commodity.CurrencyGroupNo,"USD");
    set(r.commodity.TradeCurrency,"USD");
    r.commodity.ContractSize=50;
    r.commodity.CommodityTickSize=0.25;
    r.commodity.OpenCloseMode=ITapTrade::TAPI_CLOSE_MODE_OPENCOVER;
    r.contract.ContractType=ITapTrade::TAPI_CONTRACT_TYPE_TRADEQUOTE;
    r.tradable=true;
    return r;
  }
  static void check_insert(const Protocol& p,Offset offset) {
    const auto& x=p.input;
    assert(offline::read(x.AccountNo)=="invest" && offline::read(x.ExchangeNo)=="CME" &&
           offline::read(x.CommodityNo)=="ES" && offline::read(x.ContractNo)=="2412" &&
           x.CommodityType==ITapTrade::TAPI_COMMODITY_TYPE_FUTURES &&
           x.OrderType==ITapTrade::TAPI_ORDER_TYPE_LIMIT && x.OrderQty==4 && x.OrderPrice==25 &&
           x.OrderSide==ITapTrade::TAPI_SIDE_BUY && x.HedgeFlag==ITapTrade::TAPI_HEDGEFLAG_T &&
           x.AddOneIsValid==ITapTrade::APIYNFLAG_NO && offline::read(x.RefString)=="000001");
    switch (offset) {
      case Offset::Net: assert(x.PositionEffect==ITapTrade::TAPI_PositionEffect_NONE); break;
      case Offset::Open: assert(x.PositionEffect==ITapTrade::TAPI_PositionEffect_OPEN); break;
      case Offset::Close: assert(x.PositionEffect==ITapTrade::TAPI_PositionEffect_COVER); break;
      case Offset::CloseToday: assert(x.PositionEffect==ITapTrade::TAPI_PositionEffect_COVER_TODAY); break;
      default: std::abort();
    }
  }
  static void check_cancel(const Protocol& p,Text sys) {
    assert(p.action.ServerFlag=='S' && offline::read(p.action.OrderNo)==sys &&
           offline::read(p.action.RefString)=="000001");
  }
  static void action_errors() {
    const auto b=binding();
    Protocol p;
    assert(p.login(b,login()));
    NativeActionMapV1 ids(b,11,2);
    Submit s{{7,902},{0,MemoryRouteKindV1::Submit,
      {602,101,1,10,902,1,802,7,99,4,501,Side::Buy,100,31},1,0,602,0,0,4},
      Id("000001"),Offset::Open};
    assert(p.insert(b,s));
    auto immediate=p.outgoing_action.failure(11,-2);
    assert(immediate && immediate->request_id==602 && !immediate->native_id);
    assert(ids.record(11,991,p.outgoing_action));
    auto row=order("000001"," 001",State::Working,0);
    auto o=p.decode(b,row);
    Cancel c{{7,902},{0,MemoryRouteKindV1::CancelRequest,s.command.plan,1,0,801,0,801}};
    assert(o && p.withdraw(b,c,*o) && ids.record(11,495,p.outgoing_action));
    auto submit=Protocol::action_error(ids,11,991,7,nullptr);
    assert(submit && submit->kind==MemoryRouteKindV1::Submit && submit->reference==s.reference &&
           submit->account==b.investor && submit->scope==b.scope && submit->request_id==602 &&
           submit->native_id==991 && submit->connection==11 && submit->error==7);
    ITapTrade::TapAPIOrderActionRsp rsp{ITapTrade::APIORDER_DELETE,nullptr};
    auto cancel=Protocol::action_error(ids,11,495,9,&rsp);
    assert(cancel && cancel->kind==MemoryRouteKindV1::CancelRequest &&
           cancel->request_id==801 && cancel->reference==s.reference);
    assert(!Protocol::action_error(ids,11,991,9,&rsp));
    assert(!Protocol::action_error(ids,11,495,0,&rsp));
    assert(!Protocol::action_error(ids,11,801,9,&rsp));
    assert(!Protocol::action_error(ids,12,495,9,&rsp));
    rsp.OrderInfo=&row;
    assert(Protocol::action_error(ids,11,495,9,&rsp)==cancel);
    set(row.OrderNo," 002");
    assert(!Protocol::action_error(ids,11,495,9,&rsp));
    set(row.OrderNo," 001");
    set(row.AccountNo,"other");
    assert(!Protocol::action_error(ids,11,495,9,&rsp));
    assert(!ids.record(11,991,p.outgoing_action));
    assert(!Protocol::action_error(ids,11,991,9,nullptr));
    assert(Protocol::action_error(ids,11,495,9,nullptr)==cancel);
  }
  static void sessions() {
    const auto b=binding();
    Protocol p;
    assert(p.login(b,login()));
    TapQueryMapV1 ids(b,11);
    Request r{Query::Funds,11,1};
    assert(p.request(b,r.kind) && ids.record(r,918));
    assert(!p.request(b,r.kind) && !ids.record({Query::Funds,11,2},919));
    assert(std::holds_alternative<std::monostate>(p.query_request));
    assert(!ids.subscribed(11,r.kind) && !ids.record({Query::Order,11,2},918));
    assert(ids.response(r.kind,12,918,ITapTrade::APIYNFLAG_YES,0).error);
    assert(ids.response(r.kind,11,1,ITapTrade::APIYNFLAG_YES,0).error);
    assert(ids.response(Query::Order,11,918,ITapTrade::APIYNFLAG_YES,0).error);
    auto first=ids.response(r.kind,11,918,ITapTrade::APIYNFLAG_NO,0);
    assert(first.request==r && !first.last && !first.error && !ids.confirm(first));
    auto tail=ids.response(r.kind,11,918,ITapTrade::APIYNFLAG_YES,0);
    assert(tail.request==r && tail.last && !tail.error && !ids.subscribed(11,r.kind));
    auto f=funds();
    assert(!p.update(ids,b,11,f) && p.route(b,f)==Protocol::Route::Local);
    assert(ids.confirm(tail) && !ids.confirm(tail));
    f.Available=120;
    auto change=p.update(ids,b,11,f);
    assert(change && change->available==12000 && !p.update(ids,b,12,f));
    set(f.CurrencyNo,"EUR");
    assert(p.route(b,f)==Protocol::Route::OtherBinding && !p.update(ids,b,11,f));
    set(f.AccountNo,"other");
    assert(p.route(b,f)==Protocol::Route::Invalid);
    auto pos=position();
    assert(p.route(b,pos)==Protocol::Route::Local && !p.update(ids,b,11,pos));
    set(pos.ContractNo,"2503");
    assert(p.route(b,pos)==Protocol::Route::OtherBinding);
    set(pos.AccountNo,"other");
    assert(p.route(b,pos)==Protocol::Route::Invalid);
    assert(ids.subscribed(11,r.kind) && !ids.subscribed(12,r.kind));
    assert(ids.response(r.kind,11,918,ITapTrade::APIYNFLAG_YES,0).error);
    for (auto kind:{Query::Position,Query::Order,Query::Trade}) {
      assert(p.request(b,kind) && !p.request(b,kind));
      const auto id=static_cast<unsigned>(kind);
      assert(ids.record({kind,11,id},id+10));
      auto fail=ids.response(kind,11,id+10,'?',0);
      assert(fail.error && !ids.confirm(fail) && !ids.subscribed(11,kind));
    }
    assert(p.login(b,login()) && p.request(b,r.kind));
    TapQueryMapV1 next(b,12);
    assert(next.record({r.kind,12,1},918));
    assert(next.response(r.kind,11,918,ITapTrade::APIYNFLAG_YES,0).error);
    assert(next.confirm(next.response(r.kind,12,918,ITapTrade::APIYNFLAG_YES,0)));
    assert(next.record({Query::Position,12,2},1001));
    assert(next.confirm(next.response(Query::Position,12,1001,ITapTrade::APIYNFLAG_YES,0)));
    auto updated=p.update(next,b,12,position());
    assert(updated && updated->lots==1);
    auto wrong=b;
    ++wrong.scope.account_id;
    assert(!p.update(next,wrong,12,position()));
  }
  static Protocol::Login simulator_login(const Binding& b,const Protocol::NativeInstrument& inst) {
    auto l=login();
    set(l.trader.LastSettleTime,"2024-11-27 17:00:00");
    set(l.market.UserNo,"quote-only");
    std::memset(l.market.TradeDate,0,sizeof l.market.TradeDate);
    l.quote_authority={Id("sim-status"),5};
    auto& s=l.simulator.emplace();
    s.binding=b;
    s.connection=11;
    s.market_user=Id("quote-only");
    s.calendar_request=61;
    s.calendar_reply=61;
    s.calendar_error=0;
    set(s.calendar.CurrTradeDate,"2024-11-28");
    set(s.calendar.LastSettlementDate,"2024-11-27");
    s.instrument=inst;
    return l;
  }
  static void simulator_fields() {
    const auto b=binding();
    auto l=simulator_login(b,instrument());
    auto d=depth();
    std::memset(d.CurrencyNo,0,sizeof d.CurrencyNo);
    d.TradingState=0;
    const Clock c{11,1,103,104};
    Protocol p;
    assert(p.login(b,l,11) && p.subscription(b,true));
    assert(!p.decode(b,d,c));
    // Even a native continuous status alone carries no trade day or currency.
    d.TradingState='3';
    assert(!p.decode(b,d,c));
    d.TradingState=0;
    d.state_evidence=TapQuoteStateV1{Id("sim-status"),b.scope,b.day(),b.exchange,b.product,
        b.contract,Id(offline::read(d.DateTimeStamp)),c,103,107,'3',105};
    assert(p.decode(b,d,c));
    assert(!d.TradingState && !d.CurrencyNo[0] && !l.market.TradeDate[0]);
    auto bad=d;
    bad.TradingState='N';
    assert(!p.decode(b,bad,c));
    bad=d;bad.CurrencyNo[1]='X';
    assert(!p.decode(b,bad,c));
    bad=d;set(bad.CurrencyNo,"EUR");
    assert(!p.decode(b,bad,c));
    bad=d;++bad.state_evidence.value().quote_clock.sequence;
    assert(!p.decode(b,bad,c));
    auto changed=b;++changed.reference.instrument.revision;
    assert(!p.decode(changed,d,c) && !p.login(changed,l,11));
    auto reject=[&](auto change){
      auto wrong=simulator_login(b,instrument());
      change(wrong,wrong.simulator.value());
      assert(!p.login(b,wrong,11) && !p.subscription(b,true) && !p.decode(b,d,c));
    };
    reject([](auto&,auto& s){ ++s.connection; });
    reject([](auto&,auto& s){ ++s.calendar_reply; });
    reject([](auto&,auto& s){ s.calendar_error=1; });
    reject([](auto&,auto& s){ s.calendar_error.reset(); });
    reject([](auto&,auto& s){ s.market_user=Id("foreign"); });
    reject([](auto&,auto& s){ set(s.calendar.CurrTradeDate,"2024-11-29"); });
    reject([](auto&,auto& s){ set(s.calendar.LastSettlementDate,"2024-11-26"); });
    reject([](auto&,auto& s){ set(s.instrument.commodity.TradeCurrency,"EUR"); });
    reject([](auto&,auto& s){ set(s.instrument.contract.ContractNo1,"2501"); });
    reject([](auto&,auto& s){ s.instrument.tradable=false; });
    reject([](auto& a,auto&){ set(a.trader.LastSettleTime,"2024-11-27 25:00:00"); });
    reject([](auto& a,auto&){ set(a.market.TradeDate,"2024-11-27"); });
    reject([](auto& a,auto&){ a.market.TradeDate[1]='X'; });
    reject([](auto& a,auto&){ a.quote_authority={}; });
    reject([](auto& a,auto&){ set(a.trader.LastSettleTime,"2024-11-28 17:00:00"); });
    assert(!p.login(b,l,12));
    l.simulator.reset();
    assert(!p.login(b,l,11));
    assert(p.login(b,login(),11) && p.subscription(b,true));
    assert(!p.decode(b,d,c) && p.decode(b,depth(),c));
  }
  static void quote_state() {
    const auto b=binding();
    const Clock c{11,1,105,110};
    ::TapAPIQuoteWhole native=depth();
    native.TradingState=0;
    set(native.DateTimeStamp,"2024-11-27 23:59:59.999"); // Overnight.
    Protocol::Depth d{native};
    const TapQuoteStateV1 state{Id("sim-status"),b.scope,b.day(),b.exchange,b.product,b.contract,
        Id(offline::read(native.DateTimeStamp)),c,100,121,'3',120};
    Protocol p;
    auto l=login();
    assert(p.login(b,l,11) && p.subscription(b,true));
    assert(!p.decode(b,d,c));
    d.state_evidence=state;
    assert(!p.decode(b,d,c)); // No authority configured.
    l.quote_authority={state.authority,0};
    assert(p.login(b,l,11) && p.subscription(b,true) && !p.decode(b,d,c));
    l.quote_authority={state.authority,20};
    assert(p.login(b,l,12) && p.subscription(b,true) && !p.decode(b,d,c));
    assert(p.login(b,l) && p.subscription(b,true) && !p.decode(b,d,c));
    assert(p.login(b,l,11) && !p.decode(b,d,c));
    assert(p.subscription(b,true));
    assert(!p.decode(b,native,c) && !p.decode(b,d));
    assert(p.decode(b,d,c) && d.TradingState==0 && native.TradingState==0);
    for (char bad:{'0','1','2','4','5','6','N','I','R','?',' '}) {
      auto conflict=d;
      conflict.TradingState=bad;
      assert(!p.decode(b,conflict,c));
      conflict=d;
      conflict.state_evidence->state=bad;
      assert(!p.decode(b,conflict,c));
      conflict.TradingState='3';
      assert(!p.decode(b,conflict,c));
    }
    auto reject=[&](auto change) {
      auto invalid=d;
      change(*invalid.state_evidence);
      assert(!p.decode(b,invalid,c));
    };
    reject([](auto& e){ e.state=0; });
    reject([](auto& e){ e.authority=Id("secondary"); });
    reject([](auto& e){ e.exchange=Id("NYMEX"); });
    reject([](auto& e){ e.product=Id("CL"); });
    reject([](auto& e){ e.contract=Id("2503"); });
    reject([](auto& e){ ++e.scope.instrument_id; });
    reject([](auto& e){ ++e.scope.venue_session_id; });
    reject([](auto& e){ ++e.scope.feed_id; });
    reject([](auto& e){ ++e.scope.feed_partition; });
    reject([](auto& e){ ++e.scope.feed_epoch; });
    reject([](auto& e){ ++e.scope.trading_day; });
    reject([](auto& e){ ++e.day.calendar_revision; });
    reject([](auto& e){ --e.day.yyyymmdd; });
    reject([](auto& e){ ++e.quote_clock.connection; });
    reject([](auto& e){ ++e.quote_clock.sequence; });
    reject([](auto& e){ ++e.quote_clock.exchange_ns; });
    reject([](auto& e){ ++e.quote_clock.receive_ns; });
    reject([](auto& e){ e.quote_timestamp=Id("2024-11-28 00:00:00.000"); });
    reject([](auto& e){ e.observed_ns=0; });
    reject([](auto& e){ e.observed_ns=106; });
    reject([](auto& e){ --e.observed_ns; }); // Outside policy age.
    reject([](auto& e){ --e.valid_until_ns; }); // Exclusive end.
    reject([](auto& e){ e.now_ns=109; });
    auto malformed=d;
    malformed.QBidQty[0]=0;
    assert(!p.decode(b,malformed,c));
    malformed=d;
    set(malformed.Contract.ContractNo1,"2503");
    assert(!p.decode(b,malformed,c));
    auto rebound=b;
    ++rebound.scope.feed_epoch;
    auto other=d;
    other.state_evidence->scope=rebound.scope;
    assert(!p.decode(rebound,other,c));
    other=d;
    other.state_evidence->quote_clock.sequence=0;
    assert(!p.decode(b,other,other.state_evidence->quote_clock));
    assert(p.login(b,login(),11) && p.subscription(b,true) && !p.decode(b,d,c));

    struct Sink final:IReportSink { bool apply(const Report&) override { return false; } } sink;
    OfflineGatewayV1<Protocol> gateway(b,sink,1,1,1);
    assert(gateway.connect(11) && gateway.login(11,l) && gateway.subscribe());
    assert(gateway.activate({b.scope,7,11,701,true}));
    assert(gateway.depth(c,d) && gateway.latest());
    // A previous quote's proof must not advance the live feed.
    assert(!gateway.depth({11,2,105,110},d) && !gateway.latest());
    assert(gateway.restriction()==Restriction::MarketData);
  }
#ifdef TEST_TAP
  static void checked_quote(bool simulator,U expiry=0,U age=20,U submit_at=0,bool allowed=false) {
    using Bridge=ContinuousCounterV1<Protocol>;
    const auto b=binding();
    BusinessGroupConfigV1 group{{1,99,7,11},{},{5,{}},{7,99,99,11,5},95,12,32};
    BusinessPartitionV1 part{b.scope,gtrader::test::MemoryFixture{}.strategy,b.reference,
                             902,1,802,602,8,91,43,1,{}};
    part.order_capacity=part.strategy.max_sequence=2;
    group.partitions.push_back(part);
    group.active_slots=2;
    MemoryBusinessGroupV1::Replay::Funding funds{group.group,10,b.reference.currency,90000,100,2};
    char path[]="/tmp/tap-quote-XXXXXX";
    assert(mkdtemp(path));
    auto g=Bridge::start(b,group,{group.group,20241128,1,90},{4,1ULL<<30,18,100},
                         funds,path,4,0,Offset::Open,{});
    auto l=simulator ? simulator_login(b,instrument()) : login();
    l.quote_authority={Id("sim-status"),age};
    assert(g && g->connect(11) && g->login(11,l));
    const Request r{Query::Instrument,11,1};
    const auto i=instrument();
    assert(g->query(r) && g->page({r,true,0},&i));
    assert(g->activate({b.scope,7,11,701,true}) && g->subscribe());
    auto d=depth();
    d.TradingState=0;
    const Clock c{11,1,103,104};
    d.state_evidence=TapQuoteStateV1{l.quote_authority.source,b.scope,b.day(),
      b.exchange,b.product,b.contract,Id(offline::read(d.DateTimeStamp)),c,100,105,'3',104};
    Ticket ticket{};
    if (simulator) std::memset(d.CurrencyNo,0,sizeof d.CurrencyNo);
    if (expiry) {
      d.state_evidence->valid_until_ns=expiry;
      d.state_evidence->now_ns=105;
      assert(g->depth(c,d,105,105,ticket)==BusinessStepV1::Reserved);
      // A fresh quote for another order cannot extend this ticket.
      Ticket second{};
      if (submit_at>=expiry) {
        const Clock next{11,2,105,106};
        d.state_evidence->quote_clock=next;
        d.state_evidence->valid_until_ns=120;
        d.state_evidence->now_ns=107;
        assert(g->depth(next,d,107,107,second)==BusinessStepV1::Reserved);
      }
      const auto result=g->submit(ticket,Id("1"),submit_at);
      if (allowed) {
        assert(result==BusinessStepV1::Submitted);
        // An already recorded command remains idempotent after expiry.
        assert(g->submit(ticket,Id("1"),150)==BusinessStepV1::Replay);
      } else {
        assert(result==BusinessStepV1::Refused && g->owner().exposure(10)->held);
        assert(g->submit(ticket,Id("1"),106)==BusinessStepV1::Refused);
        if (second.order) {
          // Refusal did not claim the reference or taint the second ticket.
          assert(g->submit(second,Id("1"),109)==BusinessStepV1::Submitted);
          assert(g->withdraw_unsent(ticket,110)==BusinessStepV1::Withdrawn);
          assert(g->submit(second,Id("1"),130)==BusinessStepV1::Replay);
        } else {
          assert(g->withdraw_unsent(ticket,150)==BusinessStepV1::Withdrawn);
          assert(!g->owner().exposure(10)->held);
        }
      }
    } else {
      if (simulator) d.state_evidence.reset();
      assert(g->depth(c,d,105,105,ticket)==BusinessStepV1::Refused);
      assert(!g->latest() && g->restriction()==Restriction::MarketData);
      assert(ticket==Ticket{} && !g->owner().exposure(10)->held);
    }
    g.reset();
    std::filesystem::remove_all(path);
  }
#endif
  static void check_protocol() {
    simulator_fields();
    quote_state();
#ifdef TEST_TAP
    for (bool simulator:{false,true}) {
      checked_quote(simulator);
      checked_quote(simulator,107,20,107,false);
      checked_quote(simulator,107,20,106,true);
      checked_quote(simulator,120,7,108,false);
      checked_quote(simulator,120,7,107,true);
      checked_quote(simulator,120,UINT64_MAX,106,true);
      checked_quote(simulator,120,20,104,false);
    }
#endif
    action_errors();
    sessions();
    Protocol p;
    const auto b=binding();
    auto l=login();
    l.trade_ready.reset();
    assert(!p.login(b,l));
    l.trade_ready=1;
    assert(!p.login(b,l));
    l=login();
    l.market_ready=false;
    assert(!p.login(b,l));
    l=login();
    set(l.market.TradeDate,"2024-11-27");
    assert(!p.login(b,l));
    l=login();
    set(l.account.AccountNo,"user");
    assert(!p.login(b,l));
    l=login();
    l.account.AccountTradeRight=ITapTrade::TAPI_ACCOUNT_TRADING_RIGHT_CLOSE;
    assert(!p.login(b,l) && !p.subscription(b,true));
    assert(p.login(b,login()) && p.subscription(b,true));
    assert(offline::read(p.subscription_request.Commodity.CommodityNo)=="ES" &&
           offline::read(p.subscription_request.ContractNo1)=="2412");
    auto d=depth();
    d.TradingState='4';
    assert(!p.decode(b,d));
    d=depth();
    set(d.Contract.ContractNo2,"2503");
    assert(!p.decode(b,d));
    d=depth();
    for (auto bad:{"2024-02-30 11:20:21.000","2024-11-28 24:00:00.000",
                   "2024-11-28 11:60:21.000","2024-11-28 11:20:60.000",
                   "2024-11-28 11:20:21.00x","2024-11-28 11-20:21.000"}) {
      set(d.DateTimeStamp,bad);
      assert(!p.decode(b,d));
    }
    set(d.DateTimeStamp,"2024-11-27 23:59:59.999");
    assert(p.decode(b,d));
    auto i=instrument();
    auto ordinary=p.decode(b,i);
    assert(ordinary && Protocol::supports(*ordinary,Offset::Open) &&
           Protocol::supports(*ordinary,Offset::Close) &&
           !Protocol::supports(*ordinary,Offset::CloseToday) &&
           !Protocol::supports(*ordinary,Offset::CloseYesterday));
    i.commodity.OpenCloseMode=ITapTrade::TAPI_CLOSE_MODE_CLOSETODAY;
    auto split=p.decode(b,i);
    assert(split && Protocol::supports(*split,Offset::CloseToday) &&
           Protocol::supports(*split,Offset::Close) &&
           !Protocol::supports(*split,Offset::CloseYesterday) &&
           !Protocol::supports(*split,Offset::Net) && !Protocol::supports(*split,Offset::Unknown));
    split->tradable=false;
    assert(!Protocol::supports(*split,Offset::Open));
    split->tradable=true;
    split->native_close_mode='?';
    assert(!Protocol::supports(*split,Offset::Open));
    i.tradable.reset();
    assert(!p.decode(b,i));
    i=instrument();
    i.commodity.OpenCloseMode=ITapTrade::TAPI_CLOSE_MODE_NONE;
    const auto net=p.decode(b,i);
    assert(net && net->native_close_mode=='N' && Protocol::supports(*net,Offset::Net));
    for (auto explicit_side:{Offset::Open,Offset::Close,Offset::CloseToday,
                            Offset::CloseYesterday,Offset::Unknown})
      assert(!Protocol::supports(*net,explicit_side));
    assert(!Protocol::supports(*ordinary,Offset::Net));
    for (char bad:{'U','?',char(0)}) {
      i.commodity.OpenCloseMode=bad;
      assert(!p.decode(b,i));
    }
    auto n=order("ref"," 001",State::Working,0);
    auto fnet=trade("ref"," 001","0001",1);
    n.PositionEffect=fnet.PositionEffect=ITapTrade::TAPI_PositionEffect_NONE;
    auto decoded=p.decode(b,n);
    auto match=p.decode(b,fnet);
    assert(decoded && decoded->offset==Offset::Net && match && match->offset==Offset::Net);
    n.PositionEffect=fnet.PositionEffect='?';
    assert(!p.decode(b,n) && !p.decode(b,fnet));
    assert(p.request(b,Query::Order));
    const auto q=std::get<ITapTrade::TapAPIOrderQryReq>(p.query_request);
    assert(q.OrderQryType==ITapTrade::TAPI_ORDER_QRY_TYPE_ALL &&
           offline::read(q.AccountNo)=="invest" && offline::read(q.CommodityNo)=="ES");
    auto f=funds();
    const auto cash=p.decode(b,f);
    assert(cash && cash->equity==102000 && cash->balance==100000 && cash->margin==10000 &&
           cash->frozen_fee==100 && cash->frozen_margin==1000 && cash->frozen_total==900 &&
           !cash->frozen_cash);
    set(f.CurrencyGroupNo,"EUR");
    assert(!p.decode(b,f));
    auto pos=position();
    pos.IsHistory=ITapTrade::APIYNFLAG_YES;
    auto history=p.decode(b,pos);
    assert(history && history->detail.view()==" 0000101" && history->today==0 &&
           !history->prior_at_open && !history->long_frozen && !history->short_frozen);
    pos.IsHistory='?';
    assert(!p.decode(b,pos));
    auto ord=order("ref"," 001",State::Working,0);
    ord.ServerFlag=0;
    assert(!p.decode(b,ord));
    ord=order("ref"," 001",State::CancelPending,1);
    ord.ErrorCode=1;
    assert(!p.decode(b,ord));
    assert(!p.decode(b,order("ref"," 001",State::Filled,1)));
    auto t=trade("ref"," 001","0001",1);
    t.IsDeleted=ITapTrade::APIYNFLAG_YES;
    assert(!p.decode(b,t));
    t.IsDeleted=ITapTrade::APIYNFLAG_NO;
    t.IsAddOne=ITapTrade::APIYNFLAG_YES;
    assert(!p.decode(b,t));
  }
};
}
