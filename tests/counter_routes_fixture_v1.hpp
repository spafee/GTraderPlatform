#pragma once
#include <gtrader/execution_projection/continuous_counter_v1.hpp>
#include <gtrader/execution_projection/fix_protocol_v1.hpp>
#include "ibkr_protocol_fixture_v1.hpp"
#include "cqg_protocol_fixture_v1.hpp"
#ifdef GTRADER_COUNTER_ALL_NATIVE
#include "ctp_protocol_fixture_v1.hpp"
#include "tap_protocol_fixture_v1.hpp"
#endif
#include <charconv>
#include <cstdlib>
#include <initializer_list>
#include <type_traits>
#include <variant>

namespace gtrader::execution_projection::counter {

// One independent order, report, correction and quote stream per route.
// All routes use the same four-lot strategy at 100 ticks.
inline BusinessPartitionV1 route_partition(const Binding& b,std::size_t i,U orders) {
  const auto& s=b.scope;
  strategy_sim::StrategyIntentConfigV1 strategy{
    {s.tenant_id,s.feed_id,s.feed_partition,s.feed_epoch},s.account_id,s.book_id,
    s.venue_id,s.instrument_id,Side::Buy,100,4,99+i*orders,orders,10};
  return {s,strategy,b.reference,902+i,1,802+i,602+i,4*orders,501+i,601+i,1,{},orders};
}

struct FixRouteFixture {
  using Protocol=FixProtocol;
  static Binding binding() {
    return {Vendor::Fix,{1,10,7,99,31,90,7,42,20241128,300,20,3,7},
      {{1,1,"USD",2},{2,1,"America/Chicago"},{1,10,300,1},
       {7,99,1,1,2,{25,2},{1,0},{50,0}}},
      Id("VENUE"),Id("CLIENT"),Id("A"),Id("A"),Id("XCME"),Id("ES"),Id("ESZ4"),{}};
  }
  static Text utc() noexcept { return "20241128-10:11:12.123"; }
  static void inbound(fix::Frame& f,Text type,U sequence,std::initializer_list<fix::Field> fields) {
    if (!f.start(type) || !f.add(49,"VENUE") || !f.add(56,"CLIENT") ||
        !fix::add(f,34,sequence) || !f.add(52,utc())) std::abort();
    for (auto [tag,value]:fields) if (!f.add(tag,value)) std::abort();
    if (!f.finish()) std::abort();
  }
  static fix::Frame inbound(Text type,U sequence,std::initializer_list<fix::Field> fields) {
    fix::Frame f;
    inbound(f,type,sequence,fields);
    return f;
  }
  static fix::Frame report(const Protocol& p,Text ref,U seq,U cumulative,U cancel,
                           U lots=0,Text execution={},U day=20241128) {
    fix::Frame f;
    auto status=cancel ? "4" : !lots ? "0" : cumulative==4 ? "2" : "1";
    if (!f.start("8") || !f.add(49,"VENUE") || !f.add(56,"CLIENT") ||
        !fix::add(f,34,p.expected_inbound()) || !f.add(52,utc()) || !f.add(1,"A") ||
        !f.add(37,ref) ||
        !(cancel ? fix::add(f,11,cancel,"C") && f.add(41,ref) : f.add(11,ref)) ||
        !(lots ? f.add(17,execution) : fix::add(f,17,seq,cancel ? "X" : "A")) ||
        !f.add(150,lots ? "F" : status) || !f.add(39,status) || !f.add(55,"ESZ4") ||
        !f.add(167,"FUT") || !f.add(207,"XCME") || !f.add(54,"1") || !f.add(77,"O") ||
        !f.add(38,"4") || !f.add(40,"2") || !f.add(44,"25") || !f.add(59,"0") ||
        !f.add(15,"USD") || !fix::add(f,75,day) ||
        (lots && (!fix::add(f,32,lots) || !f.add(31,"24.75"))) ||
        !fix::add(f,14,cumulative) || !fix::add(f,151,cancel ? 0 : 4-cumulative) ||
        !f.add(6,cumulative ? "24.75" : "0") || !f.finish()) std::abort();
    return f;
  }
};

// The native references intentionally collide between simulated accounts.
template<class F> struct RouteFixtureV1 {
  using Protocol=typename F::Protocol;
  using Bridge=ContinuousCounterV1<Protocol>;
  static constexpr Vendor vendor=Protocol::vendor;
  U connection{};
  Id account;
  U day{20241128};
  Offset offset{Offset::Open};
#ifdef GTRADER_COUNTER_ALL_NATIVE
  char ctp_offset() const {
    return offset==Offset::CloseToday ? THOST_FTDC_OF_CloseToday :
           offset==Offset::CloseYesterday ? THOST_FTDC_OF_CloseYesterday : THOST_FTDC_OF_Open;
  }
  char tap_offset() const {
    return offset==Offset::Close ? ITapTrade::TAPI_PositionEffect_COVER :
                                  ITapTrade::TAPI_PositionEffect_OPEN;
  }
#endif
  static Binding binding(std::size_t i=0) {
    auto b=F::binding();
    auto& s=b.scope;
    s.account_id=b.reference.book.account_id=10+i;
    s.book_id=b.reference.book.book_id=300+i;
    s.venue_id=b.reference.instrument.venue_id=7+i;
    s.instrument_id=b.reference.instrument.instrument_id=99+i;
    s.venue_session_id=201+i;
    s.producer_id=401+i;
    s.partition_key=7+i;
    s.epoch=42+i;
    s.feed_id=20+i;
    if constexpr (vendor==Vendor::Ibkr)
      b.investor=b.cash_account=reference(i+1,"DU");
    if constexpr (vendor==Vendor::Ctp) {
      b.reference.currency.id=b.reference.instrument.quote_currency_id=2;
      b.reference.calendar.id=b.reference.instrument.calendar_id=3;
    }
    return b;
  }
  static Id reference(U seq,Text prefix={}) {
    if (!seq || seq>999999 || prefix.size()>2) std::abort();
    char digits[8]{};
    std::copy(prefix.begin(),prefix.end(),digits);
    for (auto i=prefix.size()+6;i>prefix.size();seq/=10) digits[--i]=char('0'+seq%10);
    return Id(Text(digits,prefix.size()+6));
  }
  bool start(Bridge& g,const Binding& b,U segment,U conn,U first_event,bool atomic_amend=false) {
    day=b.scope.trading_day;
    if (day!=20241128 && day!=20241129) return false;
    connection=conn;
    account=b.investor;
    if (!g.connect(conn)) return false;
    Request r{Query::Instrument,conn,1};
    if constexpr (vendor==Vendor::Fix) {
      auto logon=F::inbound("A",1,{{98,"0"},{108,"30"}});
      if (!g.login(conn,{logon.view(),F::utc,1,1,30,9001,9002}) || !g.query(r)) return false;
      auto response=F::inbound("d",2,{{320,"1"},{322,"I1"},{323,"1"},{55,"ESZ4"},
          {167,"FUT"},{207,"XCME"},{231,"50"},{15,"USD"},{9001,"0.25"},{9002,"Y"}});
      typename Protocol::NativeInstrument instrument{response.view()};
      if (!g.page({r,true,0},&instrument)) return false;
    } else {
      auto instrument=F::instrument();
      auto login=F::login();
      if constexpr (vendor==Vendor::Ibkr) login.managed_account=account;
      if constexpr (vendor==Vendor::Ibkr) login.trading_day=day;
      if constexpr (vendor==Vendor::Cqg) login.day=day;
#ifdef GTRADER_COUNTER_ALL_NATIVE
      if (day==20241129) {
        if constexpr (vendor==Vendor::Ctp) {
          login.market.TradingDay[7]=login.trader.TradingDay[7]=login.settlement.ConfirmDate[7]='9';
        } else if constexpr (vendor==Vendor::Tap) {
          login.market.TradeDate[9]=login.trader.TradeDate[9]='9';
        }
      }
#endif
      if (!g.login(conn,login) || !g.query(r) || !g.page({r,true,0},&instrument)) return false;
    }
    auto rows=g.rows(r);
    return rows && rows->size()==1 && std::get<Instrument>(rows->front()).tradable &&
           g.activate({b.scope,segment,conn,first_event,true,atomic_amend}) && g.subscribe();
  }
  // Storage is private to this route. Each quote is still fully encoded
  // after B. The synchronous decoder borrows the bytes only for this call.
  [[no_unique_address]] std::conditional_t<vendor==Vendor::Fix,fix::Frame,std::monostate> input{};
  Text snapshot(U sequence) requires (vendor==Vendor::Fix) {
    F::inbound(input,"W",sequence,{{262,"1"},{55,"ESZ4"},
      {167,"FUT"},{207,"XCME"},{268,"2"},{269,"0"},{270,"24.5"},{271,"2"},
      {269,"1"},{270,"24.75"},{271,"4"}});
    return input.view();
  }
  BusinessStepV1 depth(Bridge& g,Clock c,U evaluated,U now,Ticket& t) {
    if constexpr (vendor==Vendor::Fix) {
      return g.depth(c,{snapshot(g.protocol().expected_inbound())},evaluated,now,t);
    } else {
      auto d=F::depth();
#ifdef GTRADER_COUNTER_ALL_NATIVE
      if (day==20241129) {
        if constexpr (vendor==Vendor::Ctp) d.TradingDay[7]=d.ActionDay[7]='9';
        if constexpr (vendor==Vendor::Tap) d.DateTimeStamp[9]='9';
      }
#endif
      return g.depth(c,d,evaluated,now,t);
    }
  }
  BusinessStepV1 submit(Bridge& g,Ticket t,U seq,U now) const {
    return g.submit(t,reference(seq),now);
  }
  bool received(const Bridge& g,U seq) const {
    const auto& p=g.protocol();
    const auto ref=reference(seq);
    if constexpr (vendor==Vendor::Fix) {
      fix::View v(p.outbound());
      return v.valid() && v.get(35)=="D" && v.get(11)==ref.view() && v.get(1)=="A" &&
        v.get(55)=="ESZ4" && v.get(54)=="1" && v.get(38)=="4" && v.get(40)=="2" &&
        v.get(44)=="25.00" && v.get(77)=="O";
    } else if constexpr (vendor==Vendor::Ibkr) {
      const auto& r=p.input;
      return r.order_ref==ref && r.order_id==int(seq) && r.account==account &&
        r.contract==F::contract() && r.action.view()=="BUY" && r.order_type.view()=="LMT" &&
        r.total==4 && r.limit==25;
    } else if constexpr (vendor==Vendor::Cqg) {
      // ClientMsg, order account + contract + client id, LMT/DAY/BUY at 2500,
      // open instruction and Decimal quantity 4 (sint64).
      const auto bytes=p.outgoing.data();
      std::array<std::uint8_t,21> terms{8,34,24,42,34,6,0,0,0,0,0,0,40,2,56,1,72,1,80,136,39};
      std::copy(ref.view().begin(),ref.view().end(),terms.begin()+6);
      constexpr std::array<std::uint8_t,8> open{248,1,1,146,2,2,8,8};
      return !bytes.empty() && bytes[0]==0x1a && std::ranges::search(bytes,terms).size() &&
             std::ranges::search(bytes,open).size();
#ifdef GTRADER_COUNTER_ALL_NATIVE
    } else if constexpr (vendor==Vendor::Ctp) {
      const auto& r=p.input;
      return offline::read(r.OrderRef)==ref.view() && offline::read(r.InvestorID)=="invest" &&
        offline::read(r.InstrumentID)=="rb2501" && r.Direction==THOST_FTDC_D_Buy &&
        r.CombOffsetFlag[0]==ctp_offset() && r.OrderPriceType==THOST_FTDC_OPT_LimitPrice &&
        r.VolumeTotalOriginal==4 && r.LimitPrice==20;
    } else if constexpr (vendor==Vendor::Tap) {
      const auto& r=p.input;
      return offline::read(r.RefString)==ref.view() && offline::read(r.AccountNo)=="invest" &&
        offline::read(r.ContractNo)=="2412" && r.OrderSide==ITapTrade::TAPI_SIDE_BUY &&
        r.PositionEffect==tap_offset() &&
        r.OrderType==ITapTrade::TAPI_ORDER_TYPE_LIMIT && r.OrderQty==4 && r.OrderPrice==25;
#endif
    }
  }
  Outcome accept(Bridge& g,U seq,U now) const {
    auto ref=reference(seq);
    if constexpr (vendor==Vendor::Fix) {
      auto message=F::report(g.protocol(),ref.view(),seq,0,0,0,{},day);
      return g.order(connection,{message.view()},now);
    } else {
      auto r=F::order(ref.view(),ref.view(),State::Working,0);
      if constexpr (vendor==Vendor::Ibkr) r.terms.account=account;
#ifdef GTRADER_COUNTER_ALL_NATIVE
      if constexpr (vendor==Vendor::Ctp) {
        if (day==20241129) r.TradingDay[7]='9';
        r.CombOffsetFlag[0]=ctp_offset();
      }
      if constexpr (vendor==Vendor::Tap) r.PositionEffect=tap_offset();
#endif
      return g.order(connection,r,now);
    }
  }
  Outcome fill(Bridge& g,U seq,U trade_id,U lots,U now,U cumulative=0) const {
    auto ref=reference(seq),execution=reference(trade_id);
    if constexpr (vendor==Vendor::Fix) {
      auto message=F::report(g.protocol(),ref.view(),seq,cumulative ? cumulative : lots,
                             0,lots,execution.view(),day);
      return g.trade(connection,{message.view()},now);
    } else {
      auto r=F::trade(ref.view(),ref.view(),execution.view(),lots);
      if constexpr (vendor==Vendor::Ibkr) r.account=account;
#ifdef GTRADER_COUNTER_ALL_NATIVE
      if constexpr (vendor==Vendor::Ctp) {
        if (day==20241129) r.TradingDay[7]='9';
        r.OffsetFlag=ctp_offset();
      }
      if constexpr (vendor==Vendor::Tap) r.PositionEffect=tap_offset();
#endif
      return g.trade(connection,r,now);
    }
  }
  Outcome cancelled(Bridge& g,U seq,U id,U filled,U now) const {
    auto ref=reference(seq);
    if constexpr (vendor==Vendor::Fix) {
      auto message=F::report(g.protocol(),ref.view(),seq,filled,id,0,{},day);
      return g.order(connection,{message.view()},now);
    } else {
      auto r=F::order(ref.view(),ref.view(),State::Cancelled,filled);
      if constexpr (vendor==Vendor::Ibkr) r.terms.account=account;
      if constexpr (vendor==Vendor::Cqg) r.cl_order_id=reference(seq,"C-");
#ifdef GTRADER_COUNTER_ALL_NATIVE
      if constexpr (vendor==Vendor::Ctp) {
        if (day==20241129) r.TradingDay[7]='9';
        r.CombOffsetFlag[0]=ctp_offset();
      }
      if constexpr (vendor==Vendor::Tap) r.PositionEffect=tap_offset();
#endif
      return g.order(connection,r,now);
    }
  }
};
}
