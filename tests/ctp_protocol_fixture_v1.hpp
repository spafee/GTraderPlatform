#pragma once
#include <gtrader/execution_projection/ctp_protocol_v1.hpp>
#include <gtrader/execution_projection/offline_gateway_v1.hpp>
#include <cassert>
#include <cstdlib>
#include <utility>

namespace gtrader::execution_projection::counter {
struct CtpFixture {
  using Protocol=CtpProtocol;
  static Binding binding() {
    return {Vendor::Ctp,{1,10,7,99,31,90,7,42,20241128,300,20,3,7},
      {{1,1,"CNY",2},{2,1,"Asia/Shanghai"},{1,10,300,1},
       {7,99,1,1,2,{2,1},{1,0},{100,0}}},
      Id("9999"),Id("user"),Id("invest"),Id("cash"),Id("SHFE"),Id("rb"),Id("rb2501"),{}};
  }
  static void set(auto& field,Text value) {
    if (!value.empty() && !offline::put(field,value)) std::abort();
  }
  static void contract(auto& r) {
    set(r.ExchangeID,"SHFE");
    set(r.InstrumentID,"rb2501");
  }
  static void account(auto& r) {
    contract(r);
    set(r.TradingDay,"20241128");
    set(r.BrokerID,"9999");
    set(r.InvestorID,"invest");
  }
  static Protocol::Login login() {
    Protocol::Login l{};
    auto identity=[](auto& r) {
      set(r.BrokerID,"9999");
      set(r.UserID,"user");
    };
    identity(l.authentication);
    identity(l.market);
    identity(l.trader);
    set(l.authentication.AppID,"simulator");
    l.authentication.AppType=THOST_FTDC_APP_TYPE_Investor;
    set(l.market.TradingDay,"20241128");
    set(l.trader.TradingDay,"20241128");
    set(l.trader.MaxOrderRef,"0");
    l.trader.FrontID=3;
    l.trader.SessionID=4;
    auto& s=l.settlement;
    set(s.BrokerID,"9999");
    set(s.InvestorID,"invest");
    set(s.AccountID,"cash");
    set(s.CurrencyID,"CNY");
    set(s.ConfirmDate,"20241128");
    set(s.ConfirmTime,"08:59:01");
    return l;
  }
  static Protocol::Depth depth() {
    Protocol::Depth r{};
    contract(r);
    set(r.TradingDay,"20241128");
    set(r.ActionDay,"20241128");
    set(r.UpdateTime,"09:30:00");
    r.BidPrice1=19.6;
    r.AskPrice1=19.8;
    r.BidVolume1=2;
    r.AskVolume1=4;
    return r;
  }
  static Protocol::NativeOrder order(Text ref,Text sys,State state,U filled) {
    Protocol::NativeOrder r{};
    account(r);
    set(r.AccountID,"cash");
    set(r.CurrencyID,"CNY");
    set(r.OrderRef,ref);
    set(r.OrderSysID,sys);
    r.FrontID=3;
    r.SessionID=4;
    r.Direction=THOST_FTDC_D_Buy;
    r.CombOffsetFlag[0]=THOST_FTDC_OF_Open;
    r.CombHedgeFlag[0]=THOST_FTDC_HF_Speculation;
    r.OrderPriceType=THOST_FTDC_OPT_LimitPrice;
    r.TimeCondition=THOST_FTDC_TC_GFD;
    r.VolumeCondition=THOST_FTDC_VC_AV;
    r.ContingentCondition=THOST_FTDC_CC_Immediately;
    r.LimitPrice=20;
    r.VolumeTotalOriginal=4;
    r.VolumeTraded=static_cast<int>(filled);
    r.VolumeTotal=4-r.VolumeTraded;
    r.OrderSubmitStatus=THOST_FTDC_OSS_Accepted;
    switch (state) {
      case State::Pending:
        r.OrderSubmitStatus=THOST_FTDC_OSS_InsertSubmitted;
        r.OrderStatus=THOST_FTDC_OST_Unknown;
        break;
      case State::Working: r.OrderStatus=THOST_FTDC_OST_NoTradeQueueing; break;
      case State::Partial: r.OrderStatus=THOST_FTDC_OST_PartTradedQueueing; break;
      case State::Filled: r.OrderStatus=THOST_FTDC_OST_AllTraded; break;
      case State::Cancelled: r.OrderStatus=THOST_FTDC_OST_Canceled; break;
      case State::Rejected:
        r.OrderSubmitStatus=THOST_FTDC_OSS_InsertRejected;
        r.OrderStatus=THOST_FTDC_OST_Canceled;
        break;
      case State::CancelPending:
        r.OrderSubmitStatus=THOST_FTDC_OSS_CancelSubmitted;
        r.OrderStatus=filled ? THOST_FTDC_OST_PartTradedQueueing : THOST_FTDC_OST_NoTradeQueueing;
        break;
      default: r.OrderStatus=THOST_FTDC_OST_Unknown; break;
    }
    return r;
  }
  static Protocol::NativeTrade trade(Text ref,Text sys,Text id,U lots) {
    Protocol::NativeTrade r{};
    account(r);
    set(r.OrderRef,ref);
    set(r.OrderSysID,sys);
    set(r.TradeID,id);
    r.Direction=THOST_FTDC_D_Buy;
    r.OffsetFlag=THOST_FTDC_OF_Open;
    r.HedgeFlag=THOST_FTDC_HF_Speculation;
    r.TradeType=THOST_FTDC_TRDT_Common;
    r.Volume=static_cast<int>(lots);
    r.Price=19.8;
    return r;
  }
  static Protocol::NativePosition position() {
    Protocol::NativePosition r{};
    account(r);
    r.PosiDirection=THOST_FTDC_PD_Long;
    r.HedgeFlag=THOST_FTDC_HF_Speculation;
    r.PositionDate=THOST_FTDC_PSD_Today;
    r.Position=r.TodayPosition=1;
    return r;
  }
  static Protocol::NativeFunds funds() {
    Protocol::NativeFunds r{};
    set(r.BrokerID,"9999");
    set(r.AccountID,"cash");
    set(r.TradingDay,"20241128");
    set(r.CurrencyID,"CNY");
    r.BizType=THOST_FTDC_BZTP_Future;
    r.Balance=1000;
    r.Available=900;
    r.CurrMargin=100;
    return r;
  }
  static Protocol::NativeInstrument instrument() {
    Protocol::NativeInstrument r{};
    contract(r);
    set(r.ProductID,"rb");
    r.ProductClass=THOST_FTDC_PC_Futures;
    r.IsTrading=1;
    r.PriceTick=0.2;
    r.VolumeMultiple=100;
    r.PositionDateType=THOST_FTDC_PDT_UseHistory;
    return r;
  }
  static void check_insert(const Protocol& p,Offset offset) {
    auto& x=p.input;
    assert(offline::read(x.BrokerID)=="9999" && offline::read(x.InvestorID)=="invest" &&
           offline::read(x.AccountID)=="cash" && offline::read(x.ExchangeID)=="SHFE" &&
           offline::read(x.InstrumentID)=="rb2501" && x.VolumeTotalOriginal==4 &&
           x.Direction==THOST_FTDC_D_Buy && x.LimitPrice==20 && x.OrderPriceType==THOST_FTDC_OPT_LimitPrice &&
           x.CombHedgeFlag[0]==THOST_FTDC_HF_Speculation);
    switch (offset) {
      case Offset::Open: assert(x.CombOffsetFlag[0]==THOST_FTDC_OF_Open); break;
      case Offset::Close: assert(x.CombOffsetFlag[0]==THOST_FTDC_OF_Close); break;
      case Offset::CloseToday: assert(x.CombOffsetFlag[0]==THOST_FTDC_OF_CloseToday); break;
      case Offset::CloseYesterday: assert(x.CombOffsetFlag[0]==THOST_FTDC_OF_CloseYesterday); break;
      default: std::abort();
    }
  }
  static void check_cancel(const Protocol& p,Text sys) {
    assert(p.action.OrderActionRef>0 && p.action.FrontID==3 && p.action.SessionID==4 &&
           offline::read(p.action.OrderSysID)==sys && p.action.ActionFlag==THOST_FTDC_AF_Delete);
  }
  static void action_errors() {
    Protocol p;
    const auto b=binding();
    assert(p.login(b,login()));
    NativeActionMapV1 ids(b,11,2);
    Submit s{{7,902},{0,MemoryRouteKindV1::Submit,
      {602,101,1,10,902,1,802,7,99,4,501,Side::Buy,100,31},1,0,602,0,0,4},
      Id("000001"),Offset::Open};
    assert(p.insert(b,s));
    auto submitted=p.input;
    assert(submitted.RequestID>0 && !ids.record(10,submitted.RequestID,p.outgoing_action));
    assert(ids.record(11,submitted.RequestID,p.outgoing_action));
    auto immediate=p.outgoing_action.failure(11,-2);
    assert(immediate && immediate->request_id==602 && immediate->error==-2);
    auto o=p.decode(b,order("000001"," 001",State::Working,0));
    Cancel c{{7,902},{0,MemoryRouteKindV1::CancelRequest,s.command.plan,1,0,801,0,801}};
    assert(o && p.withdraw(b,c,*o));
    const auto& action=p.action;
    assert(action.RequestID!=submitted.RequestID && ids.record(11,action.RequestID,p.outgoing_action));
    CThostFtdcRspInfoField info{};
    assert(!Protocol::action_error(ids,11,&submitted,&info,submitted.RequestID));
    info.ErrorID=35;
    // The second call must not erase the first request. OnRsp and OnErrRtn
    // report the same underlying error using different native structures.
    auto insert=Protocol::action_error(ids,11,&submitted,&info,submitted.RequestID);
    assert(insert && insert->kind==MemoryRouteKindV1::Submit && insert->request_id==602 &&
           insert->account==b.investor && insert->reference==s.reference &&
           insert->scope==b.scope && insert->connection==11 && insert->error==35);
    assert(Protocol::action_error(ids,11,&submitted,&info)==insert);
    assert(!Protocol::action_error(ids,11,&submitted,nullptr));
    assert(!Protocol::action_error(ids,12,&submitted,&info));
    assert(!Protocol::action_error(ids,11,&submitted,&info,action.RequestID));
    set(submitted.InvestorID,"other");
    assert(!Protocol::action_error(ids,11,&submitted,&info));
    auto rejected=Protocol::action_error(ids,11,&action,&info,action.RequestID);
    assert(rejected && rejected->kind==MemoryRouteKindV1::CancelRequest &&
           rejected->request_id==801 && rejected->reference==s.reference);
    const CThostFtdcInputOrderActionField* absent=nullptr;
    assert(Protocol::action_error(ids,11,absent,&info,action.RequestID)==rejected);
    assert(!Protocol::action_error(ids,11,absent,&info,submitted.RequestID));
    CThostFtdcOrderActionField err{};
    contract(err);
    set(err.BrokerID,"9999"); set(err.UserID,"user"); set(err.InvestorID,"invest");
    set(err.OrderRef,"000001"); set(err.OrderSysID," 001");
    err.ActionFlag=action.ActionFlag;
    err.OrderActionRef=action.OrderActionRef;
    err.FrontID=action.FrontID; err.SessionID=action.SessionID;
    err.RequestID=action.RequestID;
    assert(Protocol::action_error(ids,11,&err,&info)==rejected);
    ++err.SessionID;
    assert(!Protocol::action_error(ids,11,&err,&info));
  }
  static CThostFtdcSettlementInfoConfirmField simnow_confirmation() {
    auto s=login().settlement;
    std::fill_n(s.AccountID,sizeof s.AccountID,0);
    std::fill_n(s.CurrencyID,sizeof s.CurrencyID,0);
    return s;
  }
  static Protocol::Login simnow_start(U connection,int confirmation=41,int account=42) {
    auto l=login();
    l.settlement={};
    l.simnow.emplace(binding(),l.trader,connection,confirmation,account);
    return l;
  }
  static Protocol::Login simnow_login(U connection) {
    auto l=simnow_start(connection);
    auto s=simnow_confirmation();
    auto f=funds();
    if (!l.simnow->settlement(connection,3,4,41,&s,nullptr,true) ||
        !l.simnow->funds(connection,3,4,42,&f,nullptr,true)) std::abort();
    return l;
  }
  static void simnow_bound_fields() {
    auto b=binding();
    b.cash_account=b.investor=b.user;
    auto s=simnow_confirmation();
    set(s.InvestorID,"user");
    auto f=funds();
    set(f.AccountID,"user");
    f.BizType=0;
    auto i=instrument();
    auto d=depth();
    std::fill_n(d.ExchangeID,sizeof d.ExchangeID,0);
    auto o=order("000001"," 001",State::Working,0);
    set(o.InvestorID,"user"); set(o.UserID,"user");
    std::fill_n(o.AccountID,sizeof o.AccountID,0);
    std::fill_n(o.CurrencyID,sizeof o.CurrencyID,0);
    auto l=login(); l.settlement={};
    std::fill_n(l.market.UserID,sizeof l.market.UserID,0);
    std::fill_n(l.market.BrokerID,sizeof l.market.BrokerID,0);
    CThostFtdcSpecificInstrumentField ack{};
    set(ack.InstrumentID,b.contract.view());
    auto bind=[&](auto& response,const auto& row,const auto& instrument,const auto& receipt) {
      response.simnow.emplace(b,response.trader,11,41,42,true);
      auto& evidence=response.simnow.value();
      assert(evidence.funds_query().BizType==THOST_FTDC_BZTP_Future);
      assert(evidence.funds(11,3,4,42,&row,nullptr,true));
      assert(evidence.settlement(11,3,4,41,&s,nullptr,true));
      return evidence.market(b,11,b.broker,b.user,instrument,receipt);
    };
    Protocol p;
    assert(!p.login(b,l,11) && !p.decode(b,d) && !p.decode(b,f));
    auto wrong=l;
    auto other=ack;
    set(other.InstrumentID,"rb0000");
    assert(!bind(wrong,f,i,other) && !p.login(b,wrong,11));
    auto stop=i;
    stop.IsTrading=0;
    assert(!bind(wrong,f,stop,ack));
    auto cash=f;
    cash.BizType=THOST_FTDC_BZTP_Stock;
    assert(bind(wrong,cash,i,ack) && !p.login(b,wrong,11));
    auto changed=b;
    ++changed.reference.calendar.revision;
    wrong.simnow.emplace(b,wrong.trader,11,41,42,true);
    auto& pending=wrong.simnow.value();
    assert(pending.funds(11,3,4,42,&f,nullptr,true));
    assert(pending.settlement(11,3,4,41,&s,nullptr,true));
    assert(!pending.market(changed,11,b.broker,b.user,i,ack));
    assert(!p.login(b,wrong,11));
    assert(bind(l,f,i,ack) && p.login(b,l,11));
    assert(!p.decode(b,d) && p.subscription(b,true) && p.decode(b,d));
    assert(!p.decode(b,o) && !p.decode(b,f)); // No unbound funding or order fallback.
    assert(!l.market.UserID[0] && !d.ExchangeID[0] && !l.simnow.value().account()->BizType);
    Submit sub{{7,902},{0,MemoryRouteKindV1::Submit,
      {602,101,1,10,902,1,802,7,99,4,501,Side::Buy,100,31},1,0,602,0,0,4},
      Id("000001"),Offset::Open};
    assert(p.insert(b,sub) && p.decode(b,o) && p.decode_query(b,o));
    auto bad=o;
    ++bad.SessionID;
    assert(!p.decode_query(b,bad));
    bad=o;set(bad.OrderRef,"000002");assert(!p.decode(b,bad));
    bad=o;set(bad.CurrencyID,"CNY");assert(!p.decode(b,bad));
    bad=o;set(bad.UserID,"other");assert(!p.decode(b,bad));
    auto bumped=b;++bumped.scope.epoch;
    assert(!p.decode(bumped,o) && !p.decode(bumped,d));
    assert(!p.decode(changed,o) && !p.decode(changed,d));
    auto foreign=d;set(foreign.ExchangeID,"DCE");assert(!p.decode(b,foreign));
    assert(!p.login(changed,l,11));
    wrong=l;set(wrong.market.UserID,"other");assert(!p.login(b,wrong,11));
    assert(!p.decode(b,o) && !p.decode(b,d));
    wrong=l;wrong.simnow.reset();assert(!p.login(b,wrong,11));
    wrong=l;assert(!wrong.simnow.value().market(b,11,b.broker,b.user,i,ack));
    assert(!p.login(b,wrong,11));
    wrong=l;assert(!p.login(b,wrong,12));
  }
  static void simnow_admission() {
    simnow_bound_fields();
    struct Sink final:IReportSink {
      bool apply(const Report&) override { std::abort(); }
    } sink;
    const auto b=binding();
    auto check=[&](const Protocol::Login& l,bool expected,U connection=11) {
      OfflineGatewayV1<Protocol> gateway(b,sink,2,2,2);
      assert(gateway.connect(connection));
      assert(gateway.login(connection,l)==expected);
      assert(gateway.stage()==(expected ? Stage::Synchronizing : Stage::Frozen));
    };
    auto l=login();
    l.settlement=simnow_confirmation();
    check(l,false);
    l=simnow_login(11);
    check(l,true);
    check(l,false,12);
    Protocol p;
    assert(!p.login(b,l)); // no gateway connection to compare
    assert(!l.simnow->confirmation()->AccountID[0] && !l.simnow->confirmation()->CurrencyID[0]);
    const auto& q=l.simnow->funds_query();
    const auto& sq=l.simnow->settlement_query();
    assert(offline::read(q.BrokerID)=="9999" && offline::read(q.InvestorID)=="invest" &&
           !q.AccountID[0] && !q.CurrencyID[0] && !q.BizType &&
           offline::read(sq.BrokerID)=="9999" && offline::read(sq.InvestorID)=="invest" &&
           !sq.AccountID[0] && !sq.CurrencyID[0]);
    assert(p.login(b,l,11));
    auto other=b;
    ++other.scope.epoch;
    assert(!p.login(other,l,11) && !p.subscription(b,true));
    other=b;
    ++other.reference.currency.revision;
    assert(!p.login(other,l,11));
    auto bad=l;
    ++bad.trader.SessionID;
    check(bad,false);
    bad=l;
    ++bad.trader.FrontID;
    check(bad,false);
    bad=l;
    bad.settlement=login().settlement;
    check(bad,false);
    bad=l;
    bad.settlement_error.ErrorID=1;
    check(bad,false);

    auto s=simnow_confirmation();
    auto f=funds();
    // A separate empty final callback is allowed only after exactly one row.
    l=simnow_start(11);
    assert(l.simnow->funds(11,3,4,42,&f,nullptr,false));
    assert(l.simnow->settlement(11,3,4,41,&s,nullptr,false));
    check(l,false);
    assert(l.simnow->settlement(11,3,4,41,nullptr,nullptr,true));
    check(l,false);
    assert(l.simnow->funds(11,3,4,42,nullptr,nullptr,true));
    check(l,true);
    assert(!l.simnow->funds(11,3,4,42,nullptr,nullptr,true));
    check(l,false);

    CThostFtdcRspInfoField error{};
    error.ErrorID=9;
    for (auto invalid : {simnow_start(11,41,41),simnow_start(11,0,42),simnow_start(11,41,-1)})
      assert(!invalid.simnow->settlement(11,3,4,41,&s,nullptr,true));
    for (bool account : {true,false}) {
      auto send=[&](Protocol::Login& response,U connection,int front,int session,int request,
                    bool row,bool last,const CThostFtdcRspInfoField* info=nullptr) {
        if (account) return response.simnow.value().funds(connection,front,session,request,
                                                  row ? &f : nullptr,info,last);
        return response.simnow.value().settlement(connection,front,session,request,
                                           row ? &s : nullptr,info,last);
      };
      const auto id=account ? 42 : 41;
      auto start=simnow_start(11);
      if (account) assert(start.simnow->settlement(11,3,4,41,&s,nullptr,true));
      else assert(start.simnow->funds(11,3,4,42,&f,nullptr,true));
      check(start,false);
      auto reject=[&](U connection,int front,int session,int request,bool row,bool last,
                      const CThostFtdcRspInfoField* info=nullptr) {
        auto invalid=login();
        invalid.settlement={};
        invalid.simnow.emplace(start.simnow.value());
        assert(!send(invalid,connection,front,session,request,row,last,info));
        assert(!send(invalid,11,3,4,id,true,true)); // a good retry cannot repair it
        check(invalid,false);
      };
      reject(12,3,4,id,true,true);
      reject(11,2,4,id,true,true);
      reject(11,3,7,id,true,true);
      reject(11,3,4,account ? 41 : 42,true,true);
      reject(11,3,4,id,false,true);
      reject(11,3,4,id,false,false);
      reject(11,3,4,id,true,true,&error);
      assert(send(start,11,3,4,id,true,false));
      check(start,false);
      reject(11,3,4,id,true,true);
      reject(11,3,4,id,false,true,&error);
    }

    auto verify_rows=[&](const auto& confirmation,const auto& cash,bool expected=false) {
      auto response=simnow_start(11);
      assert(response.simnow.value().settlement(11,3,4,41,&confirmation,nullptr,true));
      assert(response.simnow.value().funds(11,3,4,42,&cash,nullptr,true));
      check(response,expected);
    };
    verify_rows(login().settlement,f,true);
    auto r=s;
    set(r.AccountID,"cash"); verify_rows(r,f);
    r=s; set(r.CurrencyID,"CNY"); verify_rows(r,f);
    r=login().settlement; set(r.AccountID,"other"); verify_rows(r,f);
    r=login().settlement; set(r.CurrencyID,"USD"); verify_rows(r,f);
    r=s; set(r.BrokerID,"1234"); verify_rows(r,f);
    r=s; set(r.InvestorID,"other"); verify_rows(r,f);
    r=s; ++r.ConfirmDate[7]; verify_rows(r,f);
    r=s; set(r.ConfirmTime,"24:00:00"); verify_rows(r,f);
    r=s; std::fill_n(r.CurrencyID,sizeof r.CurrencyID,'X'); verify_rows(r,f);
    auto cash=f;
    set(cash.AccountID,"other"); verify_rows(s,cash);
    cash=f; set(cash.BrokerID,"1234"); verify_rows(s,cash);
    cash=f; set(cash.CurrencyID,"USD"); verify_rows(s,cash);
    cash=f; ++cash.TradingDay[7]; verify_rows(s,cash);
    cash=f; cash.BizType=0; verify_rows(s,cash);
    cash=f; cash.FrozenCash=-1; verify_rows(s,cash);
  }
  static void check_protocol() {
    simnow_admission();
    action_errors();
    Protocol p;
    auto b=binding();
    auto l=login();
    l.auth_error.ErrorID=1;
    assert(!p.login(b,l));
    l=login();
    ++l.market.TradingDay[7];
    assert(!p.login(b,l));
    l=login();
    set(l.settlement.AccountID,"invest");
    assert(!p.login(b,l));
    l=login();
    set(l.trader.MaxOrderRef,"bad");
    assert(!p.login(b,l));
    set(l.trader.MaxOrderRef,"000011");
    assert(p.login(b,l));
    assert(p.request(b,Query::Funds));
    auto q=std::get<CThostFtdcQryTradingAccountField>(p.query_request);
    assert(offline::read(q.AccountID)=="cash" && offline::read(q.InvestorID)=="invest" &&
           offline::read(q.CurrencyID)=="CNY" && q.BizType==THOST_FTDC_BZTP_Future);
    auto f=funds();
    set(f.AccountID,"invest");
    assert(!p.decode(b,f));
    auto pos=position();
    pos.HedgeFlag=THOST_FTDC_HF_Hedge;
    assert(!p.decode(b,pos));
    auto ord=order("11"," 001",State::Working,0);
    ++ord.SessionID;
    assert(!p.decode(b,ord));
    ord=order("11"," 001",State::Working,0);
    ord.OrderSubmitStatus=THOST_FTDC_OSS_CancelRejected;
    assert(!p.decode(b,ord));
    auto t=trade("11"," 001","0001",1);
    t.OffsetFlag=THOST_FTDC_OF_ForceOff;
    assert(!p.decode(b,t));
    Submit s{{1,3},{0,MemoryRouteKindV1::Submit,{1,2,1,10,3,1,4,7,99,4,5,Side::Buy,100,31},
                   1,0,1,0,0,4},Id("11"),Offset::Open};
    assert(!p.insert(b,s));
    s.reference=Id("12");
    s.offset=Offset::Net;
    assert(!p.insert(b,s));
    // Only exercise native encoding, never grant close authority.
    for (auto [offset,ref] : {std::pair{Offset::Close,"12"}, {Offset::CloseToday,"13"},
                              {Offset::CloseYesterday,"14"}}) {
      s.reference=Id(ref);
      s.offset=offset;
      assert(p.insert(b,s));
      check_insert(p,offset);
      assert(!p.insert(b,s));
    }
  }
};
}
