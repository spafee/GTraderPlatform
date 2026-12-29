#ifdef NDEBUG
#undef NDEBUG
#endif
#include <gtrader/execution_projection/fix_protocol_v1.hpp>
#include <cassert>
#include <climits>
#include <initializer_list>
#include <string>

namespace {
using namespace gtrader::execution_projection;
using namespace gtrader::execution_projection::counter;
const Binding b{Vendor::Fix,{1,10,7,99,31,90,7,42,20241128,300,20,3,7},
    {{1,1,"USD",2},{2,1,"America/Chicago"},{1,10,300,1},
     {7,99,1,1,2,{25,2},{1,0},{50,0}}},
    Id("VENUE"),Id("CLIENT"),Id("A"),Id("A"),Id("XCME"),Id("ES"),Id("ESZ4"),{}};
const AmendCommand first{{7,12,9},{Id("000001"),Id("1001"),0,Side::Buy,Offset::Open,
                                   State::Working,100,4,0},301,1,3,99,Id("000002")};

Text utc() noexcept { return "20241128-10:11:12.123"; }

// Rebuild lengths and checksums even for negative cases. A missing override
// value removes the tag, a previously absent tag is appended to the message.
fix::Frame inbound(Text type,Text seq,std::initializer_list<fix::Field> fields,
                   fix::Field change={}) {
  fix::Frame f;
  assert(f.start(type) && f.add(49,"VENUE") && f.add(56,"CLIENT") &&
         f.add(34,seq) && f.add(52,utc()));
  for (auto [tag,value]:fields) {
    if (tag==change.tag) {
      value=change.value;
      change={};
    }
    if (!value.empty()) assert(f.add(tag,value));
  }
  if (change.tag) assert(f.add(change.tag,change.value));
  assert(f.finish());
  return f;
}

FixProtocol start() {
  FixProtocol p;
  auto logon=inbound("A","1",{{98,"0"},{108,"30"}});
  assert(p.login(b,{logon.view(),utc,1,1,30,9001,9002}));
  return p;
}

fix::Frame accepted(Text seq,fix::Field change={}) {
  return inbound("8",seq,{{1,"A"},{37,"1001"},{11,"000002"},{41,"000001"},{17,"R1"},
      {150,"5"},{39,"0"},{55,"ESZ4"},{167,"FUT"},{207,"XCME"},{54,"1"},{77,"O"},
      {38,"3"},{40,"2"},{44,"24.75"},{59,"0"},{15,"USD"},{75,"20241128"},{14,"0"},
      {151,"3"},{6,"0"}},change);
}

fix::Frame rejected(Text seq,fix::Field change={}) {
  return inbound("9",seq,{{1,"A"},{37,"1001"},{11,"000002"},{41,"000001"},
                           {39,"0"},{434,"2"},{102,"2"}},change);
}

void encoding() {
  auto p=start();
  auto previous=std::string(p.outbound());
  const auto refuse=[&](auto mutate) {
    auto c=first;
    mutate(c);
    assert(!p.amend(b,c) && p.outbound()==previous);
  };
  refuse([](auto& c){c.id=0;});
  refuse([](auto& c){c.revision=0;});
  refuse([](auto& c){c.reference=c.current.reference;});
  refuse([](auto& c){c.reference=Id("C301");});
  refuse([](auto& c){c.reference=Id("bad\x01ref");});
  refuse([](auto& c){c.current.system=Id("NONE");});
  refuse([](auto& c){c.current.offset=Offset::Close;});
  refuse([](auto& c){c.current.state=State::Cancelled;});
  refuse([](auto& c){c.lots=0;});
  refuse([](auto& c){c.lots=U(INT32_MAX)+1;});
  refuse([](auto& c){c.current.filled=3; c.current.state=State::Partial;});
  refuse([](auto& c){c.limit_ticks=0;});
  refuse([](auto& c){c.limit_ticks=1'000'000'001;});
  refuse([](auto& c){c.lots=4; c.limit_ticks=100;});
  assert(p.amend(b,first));
  fix::View v(p.outbound());
  assert(v.valid() && v.get(35)=="G" && v.get(34)=="2" && v.get(41)=="000001" &&
         v.get(11)=="000002" && v.get(37)=="1001" && v.get(54)=="1" && v.get(60)==utc() &&
         v.get(1)=="A" && v.get(55)=="ESZ4" && v.get(167)=="FUT" && v.get(207)=="XCME" &&
         v.get(38)=="3" && v.get(44)=="24.75" && v.get(40)=="2" && v.get(15)=="USD" &&
         v.get(59)=="0" && v.get(77)=="O");
}

void lifecycle() {
  auto p=start();
  assert(p.amend(b,first));
  auto pending=inbound("8","2",{{1,"A"},{37,"1001"},{11,"000002"},{41,"000001"},{17,"P1"},
      {150,"E"},{39,"E"},{55,"ESZ4"},{167,"FUT"},{207,"XCME"},{54,"1"},{77,"O"},
      {38,"4"},{40,"2"},{44,"25"},{59,"0"},{15,"USD"},{75,"20241128"},{14,"0"},
      {151,"4"},{6,"0"}});
  auto result=p.decode_amend(b,{pending.view()});
  assert(result && result->state==AmendState::Pending && result->report_id==Id("P1") &&
         result->lots==4 && result->limit_ticks==100);
  result=p.decode_amend(b,{accepted("3").view()});
  assert(result && result->state==AmendState::Accepted && result->report_id==Id("R1") &&
         result->previous==first.current.reference && result->reference==first.reference &&
         result->system==first.current.system && result->lots==3 && result->limit_ticks==99 &&
         result->side==Side::Buy && result->offset==Offset::Open &&
         !result->filled && !result->error);
  auto fill=inbound("8","4",{{1,"A"},{37,"1001"},{11,"000002"},{17,"T1"},{150,"F"},
      {39,"1"},{55,"ESZ4"},{167,"FUT"},{207,"XCME"},{54,"1"},{77,"O"},{38,"3"},
      {40,"2"},{44,"24.75"},{59,"0"},{15,"USD"},{75,"20241128"},{32,"1"},{31,"24.5"},
      {14,"1"},{151,"2"},{6,"24.5"}});
  auto trade=p.decode(b,FixProtocol::NativeTrade{fill.view()});
  assert(trade && trade->reference==first.reference && trade->terms &&
         trade->terms->original==3 && trade->terms->cumulative==1 && trade->terms->limit==99);
  Order current{result->reference,result->system,0,Side::Buy,Offset::Open,State::Partial,
                result->limit_ticks,result->lots,trade->lots};
  assert(p.amend(b,{first.ticket,current,302,2,2,99,Id("000003")}));
  fix::View request(p.outbound());
  assert(request.get(35)=="G" && request.get(34)=="3" && request.get(41)=="000002" &&
         request.get(11)=="000003" && request.get(38)=="2" && request.get(44)=="24.75");
  auto second=inbound("8","5",{{1,"A"},{37,"1001"},{11,"000003"},{41,"000002"},{17,"R2"},
      {150,"5"},{39,"1"},{55,"ESZ4"},{167,"FUT"},{207,"XCME"},{54,"1"},{77,"O"},
      {38,"2"},{40,"2"},{44,"24.75"},{59,"0"},{15,"USD"},{75,"20241128"},{14,"1"},
      {151,"1"},{6,"24.5"}});
  result=p.decode_amend(b,{second.view()});
  assert(result && result->state==AmendState::Accepted && result->previous==current.reference &&
         result->reference==Id("000003") && result->lots==2 && result->filled==1);
  current.reference=result->reference;
  current.lots=result->lots;
  Cancel c{first.ticket,{0,MemoryRouteKindV1::CancelRequest,
      {1,2,1,10,12,1,3,7,99,4,4,Side::Buy,100,31},1,0,801,0,801}};
  assert(p.withdraw(b,c,current));
  fix::View cancel(p.outbound());
  assert(cancel.get(35)=="F" && cancel.get(34)=="4" && cancel.get(41)=="000003" &&
         cancel.get(11)=="C801" && cancel.get(37)=="1001" && cancel.get(38)=="2");
}

void replies() {
  auto p=start();
  auto deny=p.decode_amend(b,{rejected("2").view()});
  assert(deny && deny->state==AmendState::Rejected && deny->error==2 &&
         deny->previous==first.current.reference && deny->reference==first.reference &&
         deny->system==first.current.system && !deny->report_id && deny->partial==false);
  auto late=p.decode_amend(b,{rejected("3",{102,"0"}).view()});
  assert(late && late->state==AmendState::Rejected && late->error==-1);
  auto partial=start().decode_amend(b,{rejected("2",{39,"1"}).view()});
  assert(partial && partial->state==AmendState::Rejected && partial->partial==true);
  for (fix::Field change:std::initializer_list<fix::Field>{{1,"B"},{11,"000001"},{41,{}},
      {11,"C1"},{37,"NONE"},{39,"1"},{150,"E"},{150,"I"},{150,"F"},{17,{}},{54,"3"},
      {15,"EUR"},{55,"ESZ5"},{75,"20241129"},{77,"C"},{44,"24.76"},{38,"0"},{151,"2"},
      {14,"3"},{6,"1"},{32,"1"},{31,"25"},{19,"T1"},{584,"2"},{790,"2"},{434,"2"},{102,"2"}})
    assert(!start().decode_amend(b,{accepted("2",change).view()}));
  for (fix::Field change:std::initializer_list<fix::Field>{{1,"B"},{41,{}},{11,"000001"},
      {37,"NONE"},{39,"8"},{434,"1"},{434,{}},{102,{}},{102,"1"},{102,"4"},{102,"7"},
      {150,"5"},{17,"R1"},{14,"1"},{207,"XCME"},{44,"24.75"},{32,"1"},{584,"2"}})
    assert(!start().decode_amend(b,{rejected("2",change).view()}));
  // Optional Text and TransactTime preserve both acceptance and refusal.
  for (auto reply:{accepted,rejected}) {
    const auto decode=[&](fix::Field extra) {
      return start().decode_amend(b,{reply("2",extra).view()});
    };
    const auto expected=decode({});
    assert(expected && decode({58,"note"})==expected && decode({60,utc()})==expected);
    assert(!decode({60,"20241128-25:00:00"}));
    for (unsigned tag:{2U,433U,435U,9001U,UINT_MAX})
      assert(!decode({tag,"x"}));
  }
  // An extension is never part of the low-tag bitmap. An otherwise
  // valid frame still consumes its session sequence on profile rejection.
  for (unsigned tag:{63U,64U,128U,256U,266U,272U,434U,9001U,UINT_MAX}) {
    auto session=start();
    assert(!session.decode_amend(b,{accepted("2",{tag,"2"}).view()}));
    if (tag==128) continue; // disallowed session header, deactivates session
    assert(session.expected_inbound()==3);
    assert(session.decode_amend(b,{accepted("3").view()}));
  }
  assert(!start().decode(b,FixProtocol::NativeOrder{accepted("2").view()}));
  assert(!start().decode(b,FixProtocol::NativeTrade{accepted("2").view()}));
  assert(!p.decode_amend(b,{accepted("5").view()}) && p.outbound().empty());
  assert(!p.amend(b,first));
}
}

int main() {
  encoding();
  lifecycle();
  replies();
}
