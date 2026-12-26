#pragma once
#include <gtrader/execution_projection/tap_protocol_v1.hpp>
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
  static void check_protocol() {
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
    i.tradable.reset();
    assert(!p.decode(b,i));
    i=instrument();
    i.commodity.OpenCloseMode=ITapTrade::TAPI_CLOSE_MODE_NONE;
    assert(!p.decode(b,i));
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
