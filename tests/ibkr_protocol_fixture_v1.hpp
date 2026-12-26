#pragma once
#include <gtrader/execution_projection/ibkr_protocol_v1.hpp>
#include <cassert>

namespace gtrader::execution_projection::counter {
struct IbkrFixture {
  using Protocol=IbkrProtocol;
  static Binding binding() {
    return {Vendor::Ibkr,{1,10,7,99,31,90,7,42,20241128,300,20,3,7},
      {{1,1,"USD",2},{2,1,"America/Chicago"},{1,10,300,1},{7,99,1,1,2,{25,2},{1,0},{50,0}}},
      Id("IBKR"),Id("user"),Id("DU001"),Id("DU001"),Id("CME"),Id("ES"),Id("ESZ4"),{}};
  }
  static Protocol::Contract contract() {
    return {901,Id("FUT"),Id("ES"),Id("CME"),Id("USD"),Id("ESZ4")};
  }
  static Protocol::Login login() {
    return {Id("user"),Id("DU001"),17,1,contract(),20241128,true,true,Side::Buy};
  }
  static Protocol::Depth depth() { return {1,24.5,24.75,2,4}; }
  static Protocol::NativeInstrument instrument() { return {contract(),0.25,50,true}; }
  static Protocol::NativePosition position() { return {contract(),Id("DU001"),1}; }
  static Protocol::NativeFunds funds() {
    return {Id("DU001"),Id("USD"),Id("AvailableFunds"),Id("900.00")};
  }
  static int parse(Text s) {
    if (s.empty()) return 0;
    int n{};
    const auto result=std::from_chars(s.data(),s.data()+s.size(),n);
    assert(result.ec==std::errc{} && result.ptr==s.data()+s.size());
    return n;
  }
  static Protocol::NativeOrder order(Text ref,Text sys,State state,U filled) {
    Protocol::NativeOrder r{{contract(),Id("DU001"),Id(ref),Id("BUY"),Id("LMT"),Id("DAY"),
                             17,parse(ref),4,25},{},filled,4-filled,parse(sys),0};
    switch (state) {
      case State::Pending: r.status=Id("PendingSubmit"); break;
      case State::Working:
      case State::Partial: r.status=Id("Submitted"); break;
      case State::Filled: r.status=Id("Filled"); break;
      case State::Cancelled: r.status=Id("Cancelled"); break;
      case State::Rejected: r.error=201; r.status=Id("Inactive"); break;
      case State::CancelPending: r.status=Id("PendingCancel"); break;
      default: break;
    }
    return r;
  }
  static Protocol::NativeTrade trade(Text ref,Text sys,Text id,U lots) {
    return {contract(),Id("DU001"),Id(ref),Id(id),Id("BOT"),Id("CME"),17,
            parse(ref),parse(sys),lots,24.75,false};
  }
  static void check_insert(const Protocol& p,Offset offset) {
    const auto& r=p.input;
    assert(offset==Offset::Open && r.account.view()=="DU001" && r.contract==contract() &&
           r.order_ref.view()=="000001" && r.order_id==1 && r.client_id==17 &&
           r.action.view()=="BUY" && r.order_type.view()=="LMT" && r.tif.view()=="DAY" &&
           r.total==4 && r.limit==25);
  }
  static void check_cancel(const Protocol& p,Text sys) {
    assert(sys=="1001" && p.action.order_id==1);
  }
  static void check_protocol() {
    Protocol p;
    auto b=binding();
    auto l=login();
    l.exclusive_flat_start=false;
    assert(!p.login(b,l));
    l=login();
    l.managed_account=Id("DU002");
    assert(!p.login(b,l));
    assert(p.login(b,login()));
    auto d=depth();
    assert(!p.decode(b,d) && p.subscription(b,true) && p.decode(b,d));
    assert(p.subscription(b,false) && p.subscription(b,true) && !p.decode(b,d));
    d.ticker=2;
    d.ask_past_high=true;
    assert(!p.decode(b,d));
    auto i=instrument();
    i.contract.sec_type=Id("CONTFUT");
    assert(!p.decode(b,i));
    assert(p.request(b,{Query::Funds,11,2}) && p.query_request.tag.view()=="AvailableFunds");
    auto f=funds();
    f.value=Id("-0.45");
    const auto parsed=p.decode(b,f);
    assert(parsed && parsed->available==-45 && !parsed->balance && !parsed->equity);
    for (Text invalid:{"1.005","1.",".45","-","1e3","92233720368547758.08","NaN"}) {
      f.value=Id(invalid);
      assert(!p.decode(b,f));
    }
    f=funds();
    f.tag=Id("BuyingPower");
    assert(!p.decode(b,f));
    auto pos=position();
    pos.signed_lots=-7;
    auto short_pos=p.decode(b,pos);
    assert(short_pos && short_pos->lots==7 && short_pos->direction==Direction::Short &&
           !short_pos->today && !short_pos->short_frozen);
    auto o=order("000001","1001",State::Working,0);
    ++o.terms.client_id;
    assert(!p.decode(b,o));
    o=order("000001","1001",State::Rejected,0);
    o.error=0;
    assert(!p.decode(b,o));
    o=order("000001","1001",State::Working,0);
    o.remaining=2;
    assert(!p.decode(b,o));
    auto t=trade("000001","1001","00017b0e.65da4d31.01.01",1);
    assert(p.decode(b,t));
    t.execution=Id("00017b0e.65da4d31.01.02");
    assert(!p.decode(b,t));
    t.execution=Id("00017b0e.65da4d31.01.01.01");
    assert(!p.decode(b,t));
    t.execution=Id("123");
    t.side=Id("SLD");
    assert(!p.decode(b,t));
    t.side=Id("BOT");
    ++t.order_id;
    assert(!p.decode(b,t));
    Submit s{{1,3},{0,MemoryRouteKindV1::Submit,{1,2,1,10,3,1,4,7,99,4,5,Side::Buy,100,31},
                   1,0,1,0,0,4},Id("000001"),Offset::Open};
    l=login();
    l.next_valid_id=100;
    assert(p.login(b,l) && !p.insert(b,s));
    s.reference=Id("100");
    assert(p.insert(b,s) && !p.insert(b,s));
    s.reference=Id("101");
    s.command.plan.side=Side::Sell;
    assert(!p.insert(b,s));
  }
};
}
