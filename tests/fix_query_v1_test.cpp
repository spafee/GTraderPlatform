#ifdef NDEBUG
#undef NDEBUG
#endif
#include <gtrader/execution_projection/offline_gateway_v1.hpp>
#include <gtrader/execution_projection/fix_protocol_v1.hpp>
#include <cassert>
#include <cstdlib>
#include <initializer_list>
#include <string>

namespace {
using namespace gtrader::execution_projection::counter;
using P=FixProtocol;
Text utc() noexcept { return "20241128-09:30:00"; }
auto frame(Text type,U seq,std::initializer_list<fix::Field> fields) {
  fix::Frame f;
  assert(f.start(type) && f.add(49,"B") && f.add(56,"U") &&
         fix::add(f,34,seq) && f.add(52,utc()));
  for (auto [tag,value]:fields) assert(f.add(tag,value));
  assert(f.finish());
  return f;
}
struct Scenario final:IReportSink {
  Binding b{Vendor::Fix,{1,10,7,99,31,90,7,42,20241128,300,20,3,7},
      {{1,1,"USD",2},{2,1,"America/Chicago"},{1,10,300,1},
       {7,99,1,1,2,{25,2},{1,0},{50,0}}},
      Id("B"),Id("U"),Id("A"),Id("A"),Id("XCME"),Id("ES"),Id("ESZ4"),{}};
  OfflineGatewayV1<P> g{b,*this,2,4,8};
  bool apply(const Report&) override { std::abort(); }
  Scenario() {
    auto logon=frame("A",4,{{98,"0"},{108,"30"}});
    assert(g.connect(11) && g.login(11,{logon.view(),utc,4,8,30,9201,9202}));
  }
  template<class Native> Row one(Query q,U n,Text message,unsigned tag,const fix::Frame& f) {
    Request r{q,11,n};
    assert(g.query(r));
    fix::View request(g.protocol().outbound());
    assert(request.get(35)==message && fix::number(request.get(tag))==n);
    Native row{f.view()};
    assert(g.page({r,true,0},&row));
    auto rows=g.rows(r);
    assert(rows && rows->size()==1 && g.stage()==Stage::Synchronizing);
    return rows->front();
  }
};
void queries() {
  Scenario s;
  auto d=frame("d",5,{{320,"10"},{322,"I1"},{323,"1"},{55,"ESZ4"},{167,"FUT"},
    {207,"XCME"},{231,"50"},{15,"USD"},{9201,"0.250"},{9202,"Y"}});
  auto i=s.one<P::NativeInstrument>(Query::Instrument,10,"c",320,d);
  assert(std::get<Instrument>(i).tradable);
  auto ba=frame("BA",6,{{908,"C1"},{909,"11"},{910,"3"},{912,"Y"},{1,"A"},
    {15,"USD"},{899,"-2.10"},{900,"101.45"},{715,"20241128"}});
  auto f=std::get<Funds>(s.one<P::NativeFunds>(Query::Funds,11,"BB",909,ba));
  assert(f.margin_excess==-210 && f.net_value==10145 && !f.balance && !f.available);
  auto ap=frame("AP",7,{{721,"P1"},{710,"12"},{727,"1"},{728,"0"},{715,"20241128"},
    {453,"1"},{448,"U"},{447,"D"},{452,"3"},{1,"A"},{581,"1"},{55,"ESZ4"},
    {167,"FUT"},{207,"XCME"},{15,"USD"},{730,"24.75"},{731,"1"},{734,"24"},
    {702,"1"},{703,"SOD"},{704,"0"},{705,"2"},{753,"1"},{707,"CASH"},{708,"0"}});
  auto pos=std::get<Position>(s.one<P::NativePosition>(Query::Position,12,"AN",710,ap));
  assert(pos.direction==Direction::Short && pos.prior_at_open==2 && !pos.today);
  auto ord=frame("8",8,{{37,"V1"},{11,"001"},{584,"13"},{912,"Y"},{17,"report"},
    {150,"I"},{39,"1"},{1,"A"},{55,"ESZ4"},{167,"FUT"},{207,"XCME"},{54,"1"},
    {38,"3"},{40,"2"},{44,"25"},{15,"USD"},{59,"0"},{151,"1"},{14,"2"},
    {6,"24.75"},{75,"20241128"},{77,"O"}});
  auto o=std::get<Order>(s.one<P::NativeOrder>(Query::Order,13,"AF",584,ord));
  assert(o.state==State::Partial && o.filled==2 && o.limit_ticks==100);
  auto ae=frame("AE",9,{{571,"T1"},{568,"14"},{912,"Y"},{17,"exec1"},{570,"Y"},
    {55,"ESZ4"},{167,"FUT"},{207,"XCME"},{32,"2"},{31,"24.75"},{75,"20241128"},
    {60,utc()},{552,"1"},{54,"1"},{37,"V1"},{11,"001"},{1,"A"},{77,"O"}});
  auto t=std::get<Trade>(s.one<P::NativeTrade>(Query::Trade,14,"AD",568,ae));
  assert(t.system==o.system && t.reference==o.reference && t.price_ticks==99 && t.lots==2);
}
void faults() {
  Scenario s;
  auto heartbeat=frame("0",5,{});
  assert(s.g.admin(11,heartbeat.view())==SessionEvent::Heartbeat);
  auto test=frame("1",6,{{112,"probe"}});
  assert(s.g.admin(11,test.view())==SessionEvent::Reply);
  fix::View reply(s.g.protocol().outbound());
  assert(reply.get(35)=="0" && reply.get(112)=="probe" && reply.get(34)=="9");
  auto logout=frame("5",7,{});
  assert(s.g.admin(11,logout.view())==SessionEvent::Logout && s.g.stage()==Stage::Offline);
  Scenario retry;
  auto resend=frame("2",5,{{7,"1"},{16,"0"}});
  assert(retry.g.admin(11,resend.view())==SessionEvent::Invalid && retry.g.stage()==Stage::Frozen);
  Scenario invalid;
  assert(!invalid.g.query({static_cast<Query>(-1),11,3}));
  Scenario correction;
  Request trades{Query::Trade,11,2};
  auto bust=frame("AE",5,{{571,"T2"},{568,"2"},{912,"Y"},{17,"exec2"},{570,"Y"},
    {150,"H"},{572,"T1"},{55,"ESZ4"},{167,"FUT"},{207,"XCME"},{32,"2"},{31,"24.75"},
    {75,"20241128"},{60,utc()},{552,"1"},{54,"1"},{37,"V1"},{11,"001"},{1,"A"},{77,"O"}});
  P::NativeTrade cancel{bust.view()};
  assert(correction.g.query(trades) && !correction.g.page({trades,true,0},&cancel));
  assert(!correction.g.rows(trades) && correction.g.stage()==Stage::Frozen);
  Scenario partial;
  Request snapshot{Query::Funds,11,3};
  auto head=frame("BA",5,{{908,"C1"},{909,"3"},{910,"3"},{912,"N"},{1,"A"},{15,"USD"},
                         {899,"2"},{900,"200"},{715,"20241128"}});
  P::NativeFunds first{head.view()};
  assert(partial.g.query(snapshot) && partial.g.page({snapshot,false,0},&first));
  assert(!partial.g.end({snapshot,true,0}) && !partial.g.rows(snapshot));
  assert(partial.g.stage()==Stage::Frozen);
  Scenario alias;
  Request q{Query::Funds,11,3};
  auto padded=frame("BA",5,{{908,"C1"},{909,"03"},{910,"3"},{912,"Y"},{1,"A"},{15,"USD"},
                          {899,"2"},{900,"200"},{715,"20241128"}});
  P::NativeFunds aliased{padded.view()};
  assert(alias.g.query(q) && !alias.g.page({q,true,0},&aliased) && !alias.g.rows(q));
  Scenario wrong;
  Request r{Query::Funds,11,3};
  auto f=frame("BA",5,{{908,"C1"},{909,"2"},{910,"3"},{912,"Y"},{1,"A"},{15,"USD"},
                      {899,"2"},{900,"200"},{715,"20241128"}});
  P::NativeFunds row{f.view()};
  assert(wrong.g.query(r) && !wrong.g.page({r,true,0},&row) && !wrong.g.rows(r));
  assert(wrong.g.stage()==Stage::Frozen);
  for (auto value:{"nan","-0.25","0.1","1e6","0.251","18446744073709551617"})
    assert(!fix::price(s.b,value));
}
void timestamps() {
  for (Text valid:{"00010101-00:00:00","20000229-23:59:59.999","20240229-00:00:00.000",
                   "99991231-23:59:59"}) {
    assert(fix::timestamp(valid));
    std::string wire(valid);
    for (std::size_t i=0;i<wire.size();++i) {
      for (unsigned c=0;c<256;++c) {
        if (c==unsigned(valid[i]) || (valid[i]>='0' && valid[i]<='9' && c>='0' && c<='9')) continue;
        wire[i]=static_cast<char>(c);
        assert(!fix::timestamp(wire));
      }
      wire[i]=valid[i];
    }
  }
  for (Text bad:{"","00000101-00:00:00","19000229-00:00:00","20230229-00:59:00",
                 "20241301-00:00:00","20240431-00:00:00","20240101-24:00:00",
                 "20240101-23:60:00","20240101-23:59:60","20240101-23:59:59.",
                 "20240101-23:59:59.00","20240101-23:59:59.0000"})
    assert(!fix::timestamp(bad));
}
}
int main() {
  timestamps();
  queries();
  faults();
}
