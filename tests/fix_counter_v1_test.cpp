#ifdef NDEBUG
#undef NDEBUG
#endif
#include "in_memory_execution_fixture.hpp"
#include <gtrader/execution_projection/continuous_counter_v1.hpp>
#include <gtrader/execution_projection/fix_protocol_v1.hpp>
#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <initializer_list>
#include <string>

namespace {
using namespace gtrader::execution_projection;
using namespace gtrader::execution_projection::counter;
using Bridge=ContinuousCounterV1<FixProtocol>;
using Step=BusinessStepV1;
using Path=std::filesystem::path;
constexpr Text fill_id="20241128-XCME-ESZ4-000001-01";

Text utc() noexcept { return "20241128-10:11:12.123"; }
Binding binding() {
  return {Vendor::Fix,{1,10,7,99,31,90,7,42,20241128,300,20,3,7},
      {{1,1,"USD",2},{2,1,"America/Chicago"},{1,10,300,1},
       {7,99,1,1,2,{25,2},{1,0},{50,0}}},
      Id("VENUE"),Id("CLIENT"),Id("A"),Id("A"),Id("XCME"),Id("ES"),Id("ESZ4"),{}};
}

fix::Frame inbound(Text type,Text sequence,std::initializer_list<fix::Field> fields,
                   Text peer="VENUE") {
  fix::Frame f;
  assert(f.start(type) && f.add(49,peer) && f.add(56,"CLIENT") && f.add(34,sequence) &&
         f.add(52,utc()));
  for (auto [tag,value]:fields) assert(f.add(tag,value));
  assert(f.finish());
  return f;
}

fix::View sent(const Bridge& g,Text type,Text sequence) {
  fix::View v(g.protocol().outbound());
  assert(v.valid() && v.get(35)==type && v.get(34)==sequence && v.get(52)==utc());
  assert(v.get(49)=="CLIENT" && v.get(56)=="VENUE");
  return v;
}

auto open(const Path& path,Ticket& ticket) {
  const auto b=binding();
  BusinessGroupConfigV1 config{{1,99,7,11},{},{5,{}},{7,99,99,11,5},95,12,32};
  BusinessPartitionV1 p{b.scope,gtrader::test::MemoryFixture{}.strategy,b.reference,
                        902,1,802,602,8,91,43,1,{}};
  p.order_capacity=p.strategy.max_sequence=2;
  config.partitions.push_back(p);
  config.active_slots=2;
  MemoryBusinessGroupV1::Replay::Funding funds{config.group,10,b.reference.currency,90000,100,2};
  auto g=Bridge::start(b,config,{config.group,20241128,1,90},{4,1ULL<<30,18,100},funds,path,4);
  auto logon=inbound("A","1",{{98,"0"},{108,"30"}});
  assert(g && g->connect(11) && g->login(11,fix::Login{logon.view(),utc,1,1,30,9001,9002}));
  assert(sent(*g,"A","1").get(108)=="30" && g->stage()==Stage::Synchronizing);
  Permit permit{b.scope,7,11,701,true};
  assert(!g->activate(permit));
  Request req{Query::Instrument,11,1};
  assert(g->query(req) && sent(*g,"c","2").get(320)=="1");
  auto security=inbound("d","2",{{320,"1"},{322,"response"},{323,"1"},{55,"ESZ4"},
      {167,"FUT"},{207,"XCME"},{231,"50"},{15,"USD"},{9001,"0.25"},{9002,"Y"}});
  FixProtocol::NativeInstrument instrument{security.view()};
  assert(g->page({req,true,0},&instrument));
  auto rows=g->rows(req);
  assert(rows && rows->size()==1 && std::get<Instrument>(rows->front()).tradable);
  assert(g->activate(permit) && g->subscribe());
  auto subscription=sent(*g,"V","3");
  assert(subscription.get(262)=="1" && subscription.get(263)=="1" &&
         subscription.count(269)==2 && subscription.get(55)=="ESZ4");
  auto snapshot=inbound("W","3",{{262,"1"},{55,"ESZ4"},{167,"FUT"},{207,"XCME"},
      {268,"2"},{269,"0"},{270,"24.5"},{271,"2"},{269,"1"},{270,"24.75"},{271,"4"}});
  assert(g->depth({11,1,103,104},FixProtocol::Depth{snapshot.view()},105,105,ticket)==Step::Reserved);
  assert(g->latest()->bid_ticks==98 && g->latest()->ask_ticks==99);
  assert(g->submit(ticket,Id("C801"),106)==Step::Refused);
  assert(g->submit(ticket,Id("bad\x01ref"),106)==Step::Refused);
  assert(g->submit(ticket,Id("000001"),106)==Step::Submitted);
  auto request=sent(*g,"D","4");
  assert(request.get(1)=="A" && request.get(11)=="000001" && request.get(55)=="ESZ4" &&
         request.get(54)=="1" && request.get(38)=="4" && request.get(40)=="2" &&
         request.get(44)=="25.00" && request.get(77)=="O" && request.get(59)=="0");
  const std::string original(g->protocol().outbound());
  assert(g->submit(ticket,Id("000002"),107)==Step::Replay);
  assert(g->protocol().outbound()==original && g->owner().exposure(10)->held==4);
  return g;
}

fix::Frame ack(Text seq,Text peer="VENUE",Text exec="accepted") {
  return inbound("8",seq,{{1,"A"},{37,"1001"},{11,"000001"},{17,exec},{150,"0"},
      {39,"0"},{55,"ESZ4"},{167,"FUT"},{207,"XCME"},{54,"1"},{77,"O"},{38,"4"},
      {40,"2"},{44,"25"},{59,"0"},{15,"USD"},{75,"20241128"},{14,"0"},{151,"4"},{6,"0"}},peer);
}

void lifecycle(const Path& path,bool foreign_cancel,bool conflict=false,bool reuse_id=false) {
  Ticket ticket{};
  auto g=open(path,ticket);
  auto accepted=ack("4","VENUE",reuse_id ? fill_id : "accepted");
  assert(g->order(11,FixProtocol::NativeOrder{accepted.view()},108)==Outcome::Applied);
  auto fill_report=[](Text sequence,bool changed=false) {
    return inbound("8",sequence,{{1,"A"},{37,"1001"},{11,"000001"},{17,fill_id},{150,"F"},
      {39,"1"},{55,"ESZ4"},{167,"FUT"},{207,"XCME"},{54,"1"},{77,"O"},{38,"4"},
      {40,"2"},{44,"25"},{59,"0"},{15,"USD"},{75,"20241128"},{32,"1"},{31,"24.75"},
      {14,changed ? "2" : "1"},{151,changed ? "2" : "3"},{6,"24.75"}});
  };
  auto fill=fill_report("5");
  if (reuse_id) {
    assert(g->trade(11,FixProtocol::NativeTrade{fill.view()},109)==Outcome::Frozen);
    assert(g->owner().position(10,7,99)==0 && g->owner().exposure(10)->held==4);
    return;
  }
  assert(g->trade(11,FixProtocol::NativeTrade{fill.view()},109)==Outcome::Applied);
  if (conflict) {
    auto different=fill_report("6",true);
    assert(g->trade(11,FixProtocol::NativeTrade{different.view()},110)==Outcome::Frozen);
    assert(g->owner().position(10,7,99)==1 && g->owner().exposure(10)->held==3);
    return;
  }
  auto duplicate=fill_report("6");
  assert(g->trade(11,FixProtocol::NativeTrade{duplicate.view()},110)==Outcome::Duplicate);
  assert(g->owner().position(10,7,99)==1 && g->owner().exposure(10)->held==3);
  assert(g->cancel(ticket,801,111)==Step::CancelRequested);
  auto cancel=sent(*g,"F","5");
  assert(cancel.get(11)=="C801" && cancel.get(41)=="000001" && cancel.get(37)=="1001");
  const std::string original(g->protocol().outbound());
  assert(g->cancel(ticket,801,112)==Step::Replay);
  assert(g->protocol().outbound()==original);
  auto cancelled=inbound("8","7",{{1,"A"},{37,"1001"},{11,foreign_cancel ? "C802" : "C801"},
      {41,"000001"},
      {17,"cancelled"},{150,"4"},{39,"4"},{55,"ESZ4"},{167,"FUT"},{207,"XCME"},
      {54,"1"},{77,"O"},{38,"4"},{40,"2"},{44,"25"},{59,"0"},{15,"USD"},
      {75,"20241128"},{14,"1"},{151,"0"},{6,"24.75"}});
  auto result=g->order(11,FixProtocol::NativeOrder{cancelled.view()},113);
  assert(result==(foreign_cancel ? Outcome::Frozen : Outcome::Applied));
  assert(g->owner().position(10,7,99)==1 && g->owner().exposure(10)->held==3);
  if (foreign_cancel) {
    assert(g->stage()==Stage::Frozen && g->cancel(ticket,802,114)==Step::Refused);
    return;
  }
  assert(g->unsubscribe() && !g->latest() && sent(*g,"V","6").get(263)=="2");
  g->disconnect();
  assert(g->submit(ticket,Id("000003"),114)==Step::Refused);
}

void bad_acknowledgement(const Path& path,Text bytes) {
  Ticket ticket{};
  auto g=open(path,ticket);
  assert(g->order(11,FixProtocol::NativeOrder{bytes},108)==Outcome::Frozen);
  assert(g->stage()==Stage::Frozen && g->owner().position(10,7,99)==0);
  assert(g->owner().exposure(10)->held==4);
  assert(g->submit(ticket,Id("000002"),109)==Step::Refused);
  assert(g->cancel(ticket,801,110)==Step::Refused);
}
}

void depth_groups() {
  const auto b=binding();
  for (bool reverse:{false,true}) {
    FixProtocol protocol,exact;
    const auto login=inbound("A","1",{{98,"0"},{108,"30"}});
    for (auto* p:{&protocol,&exact})
      assert(p->login(b,{login.view(),utc,1,1,30,9001,9002}) && p->subscription(b,true));
    auto frame=reverse ?
      inbound("W","2",{{262,"1"},{55,"ESZ4"},{167,"FUT"},{207,"XCME"},{9003,"extra"},
          {268,"2"},{269,"1"},{270,"24.75"},{271,"4"},{269,"0"},{270,"24.5"},{271,"2"},{9004,"end"}}) :
      inbound("W","2",{{262,"1"},{55,"ESZ4"},{167,"FUT"},{207,"XCME"},{9003,"extra"},
          {268,"2"},{269,"0"},{270,"24.5"},{271,"2"},{269,"1"},{270,"24.75"},{271,"4"},{9004,"end"}});
    const auto ticks=exact.decode_ticks(b,{frame.view()});
    assert(ticks && ticks->bid==98 && ticks->ask==99 && ticks->bid_lots==2 && ticks->ask_lots==4);
    const auto book=protocol.decode(b,FixProtocol::Depth{frame.view()});
    assert(book && book->bid==24.5 && book->ask==24.75 && book->bid_lots==2 && book->ask_lots==4);
    assert(exact.expected_inbound()==3 && protocol.expected_inbound()==3);
    const auto single=inbound("W","3",{{262,"1"},{55,"ESZ4"},{167,"FUT"},{207,"XCME"},
        {268,"1"},{269,"0"},{270,"24.5"},{271,"2"}});
    assert(!protocol.decode(b,FixProtocol::Depth{single.view()}));
    assert(!exact.decode_ticks(b,{single.view()}));
    const auto crossed=inbound("W","4",{{262,"1"},{55,"ESZ4"},{167,"FUT"},{207,"XCME"},
        {268,"2"},{269,"0"},{270,"25"},{271,"2"},{269,"1"},{270,"24.75"},{271,"4"}});
    assert(!protocol.decode(b,FixProtocol::Depth{crossed.view()}));
    assert(!exact.decode_ticks(b,{crossed.view()}));
    const auto depth=[](Text seq,Text ask) {
      return inbound("W",seq,{{262,"1"},{55,"ESZ4"},{167,"FUT"},{207,"XCME"},
          {268,"2"},{269,"0"},{270,"24.5"},{271,"2"},{269,"1"},{270,ask},{271,"4"}});
    };
    assert(!exact.decode_ticks(b,{depth("5","24.751").view()}));
    assert(!exact.decode_ticks(b,{depth("6","24.74").view()}));
    assert(!exact.decode_ticks(b,{depth("7","250000000.25").view()}));
    const auto limit=exact.decode_ticks(b,{depth("8","250000000.00").view()});
    assert(limit && limit->ask==1'000'000'000 && exact.expected_inbound()==9);
    assert(!exact.decode_ticks(b,{depth("8","24.75").view()}));
    assert(exact.expected_inbound()==9 && exact.outbound().empty());
  }
}

int main() {
  depth_groups();
  char dir[]="/tmp/fix-counter-XXXXXX";
  assert(mkdtemp(dir));
  const Path root(dir);
  lifecycle(root/"lifecycle",false);
  lifecycle(root/"foreign-cancel",true);
  lifecycle(root/"conflicting-cumulative",false,true);
  lifecycle(root/"reused-id",false,false,true);
  bad_acknowledgement(root/"gap",ack("5").view());
  bad_acknowledgement(root/"foreign",ack("4","OTHER").view());
  auto corrupt=std::string(ack("4").view());
  corrupt[corrupt.size()-2]^=1;
  bad_acknowledgement(root/"damaged",corrupt);
  std::filesystem::remove_all(root);
}
