#pragma once

#include <gtrader/execution_projection/cqg_protocol_v1.hpp>
#include <cassert>
#include <limits>

namespace gtrader::execution_projection::counter {
struct CqgFixture {
  using Protocol=CqgProtocol;
  static Binding binding() {
    return {Vendor::Cqg,{1,10,7,99,31,90,7,42,20241128,300,20,3,7},
      {{1,1,"USD",2},{2,1,"America/Chicago"},{1,10,300,1},
       {7,99,1,1,2,{25,2},{1,0},{50,0}}},
      Id("FCM"),Id("observer"),Id("SIM-17"),Id("SIM-17"),Id("GLBX"),Id("EP"),Id("F.US.EPZ24"),{}};
  }
  static Protocol::Login login() {
    return {0,2,303,Id("FCM"),Id("observer"),Id("SIM-17"),Id("F.US.EPZ24"),17,42,
            20241128,1732800600,0.01,true,true};
  }
  static Protocol::Depth depth() { return {42,2450,2475,{20,-1},{4,0},true}; }
  static Protocol::NativeInstrument instrument() {
    return {42,Id("F.US.EPZ24"),Id("GLBX"),Id("EP"),Id("USD"),0.01,0.25,12.5,1,true,true,true};
  }
  static Protocol::NativeFunds funds() { return {17,Id("USD"),1000,900,100,true}; }
  static Protocol::NativePosition position() { return {17,42,Id("12"),{1,0},false,false}; }
  static Protocol::NativeOrder order(Text ref,Text system,State state,U filled) {
    Protocol::Number status{};
    switch (state) {
      case State::Pending: status=1; break;
      case State::Rejected: status=2; break;
      case State::Working:
      case State::Partial: status=3; break;
      case State::CancelPending: status=5; break;
      case State::Cancelled: status=7; break;
      case State::Filled: status=8; break;
      default: break;
    }
    Protocol::NativeOrder r{17,42,Id(ref),Id(system),Id(system),{},status,2,1,1,1,2500,
                             {4,0},Protocol::Decimal{static_cast<Amount>(filled),0},false};
    if (status==7) {
      r.cl_order_id=Id("C-000001");
      r.orig_cl_order_id=Id(ref);
    }
    return r;
  }
  static Protocol::NativeTrade trade(Text ref,Text sys,Text id,U lots) {
    return {17,42,Id(ref),Id(sys),Id(sys),Id(id),11,1,1,{static_cast<Amount>(lots),0},2475,24.75};
  }
  static Submit command() {
    return {{7,902},{0,MemoryRouteKindV1::Submit,
        {602,101,1,10,902,1,802,7,99,4,501,Side::Buy,100,31},1,0,602,0,0,4},
        Id("000001"),Offset::Open};
  }
  static Cancel cancellation() {
    return {{7,902},{0,MemoryRouteKindV1::CancelRequest,command().command.plan,1,0,801,0,801}};
  }
  static bool contains(const Protocol& p,Text text) {
    const auto data=p.outgoing.data();
    return std::search(data.begin(),data.end(),text.begin(),text.end())!=data.end();
  }
  static void check_insert(const Protocol& p,Offset effect) {
    auto bytes=p.outgoing.data();
    assert(effect==Offset::Open && !bytes.empty() && bytes[0]==0x1a && contains(p,"000001"));
    const std::array<std::uint8_t,3> scaled{0x50,0x88,0x27}; // sint64 field 10 = 2500
    assert(std::search(bytes.begin(),bytes.end(),scaled.begin(),scaled.end())!=bytes.end());
  }
  static void check_cancel(const Protocol& p,Text sys) {
    assert(contains(p,sys) && contains(p,"C-000001"));
  }
  static void check_protocol() {
    Protocol p;
    const auto b=binding();
    auto l=login();
    l.result_code=1;
    assert(!p.login(b,l));
    l=login();
    l.authorized=false;
    assert(!p.login(b,l));
    l=login();
    ++l.day;
    assert(!p.login(b,l));
    l=login();
    l.orders_snapshot_complete=false;
    assert(!p.login(b,l) && !p.insert(b,command()) && p.outgoing.data().empty());
    assert(p.login(b,login()));
    auto md=depth();
    md.ask_volume={15,-1};
    assert(!p.decode(b,md));
    md=depth();
    ++md.ask_scaled;
    assert(!p.decode(b,md));
    auto meta=instrument();
    meta.open_close_type=0;
    assert(!p.decode(b,meta));
    meta=instrument();
    meta.fixed_tick=false;
    assert(!p.decode(b,meta));
    meta=instrument();
    meta.correct_price_scale=0.1;
    assert(!p.decode(b,meta));
    auto cash=funds();
    cash.purchasing_power.reset();
    assert(!p.decode(b,cash));
    cash.purchasing_power=std::numeric_limits<double>::infinity();
    assert(!p.decode(b,cash));
    cash=funds();
    cash.currency=Id("EUR");
    assert(!p.decode(b,cash));
    auto pos=position();
    pos.is_yesterday.reset();
    auto detail=p.decode(b,pos);
    assert(detail && !detail->today && !detail->long_frozen && !detail->short_frozen);
    pos.qty={INT64_MAX,1};
    assert(!p.decode(b,pos));
    auto r=order("000001","1001",State::Cancelled,1);
    r.orig_cl_order_id=Id("000002");
    assert(!p.decode(b,r));
    r=order("000001","1001",State::Working,0);
    r.chain_order_id=Id("1002");
    assert(!p.decode(b,r));
    r=order("000001","1001",State::Working,0);
    r.fill_qty.reset();
    assert(!p.decode(b,r));
    r=order("000001","1001",State::Working,0);
    r.status=10; // DISCONNECTED
    assert(!p.decode(b,r));
    auto t=trade("000001","1001","000123",1);
    t.transaction_status=13;
    assert(!p.decode(b,t));
    t.transaction_status=11;
    t.price_correct=24.5;
    assert(!p.decode(b,t));
    t.price_correct=24.75;
    t.account_id=18;
    assert(!p.decode(b,t));
    auto s=command();
    s.reference=Id("C-000001");
    assert(!p.insert(b,s) && p.outgoing.data().empty());
    assert(p.insert(b,command()));
    check_insert(p,Offset::Open);
    assert(p.withdraw(b,cancellation(),*p.decode(b,order("000001","1001",State::Working,0))));
    check_cancel(p,"1001");
    const Protocol::Number completed[]={1,2};
    const Request trades{Query::Trade,11,5};
    assert(!Protocol::snapshot_end(trades,4,completed));
    assert(!Protocol::snapshot_end({Query::Funds,11,5},5,completed));
    assert(!Protocol::snapshot_end({Query::Instrument,11,5},5,completed));
    const auto end=Protocol::snapshot_end(trades,5,completed);
    assert(end && end->request==trades && end->last && !end->error);
    for (auto q:{Query::Instrument,Query::Funds,Query::Position,Query::Order,Query::Trade}) {
      assert(p.request(b,{q,11,static_cast<U>(q)+1}) && !p.outgoing.data().empty());
      assert(p.outgoing.data().front()==(q==Query::Instrument ? 0x0a : 0x12));
    }
  }
};
}
