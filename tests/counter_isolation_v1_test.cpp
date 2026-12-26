#ifdef NDEBUG
#undef NDEBUG
#endif
#include "ibkr_protocol_fixture_v1.hpp"
#include "cqg_protocol_fixture_v1.hpp"
#include <gtrader/execution_projection/fix_protocol_v1.hpp>
#include <gtrader/execution_projection/offline_gateway_v1.hpp>
#include <cassert>
#include <initializer_list>

namespace {
using namespace gtrader::execution_projection::counter;
Text utc() noexcept { return "20241128-10:11:12.123"; }

fix::Frame message(Text type,U sequence,std::initializer_list<fix::Field> fields) {
  fix::Frame f;
  assert(f.start(type) && f.add(49,"EX") && f.add(56,"TRADER") &&
         fix::add(f,34,sequence) && f.add(52,utc()));
  for (const auto& field:fields) assert(f.add(field.tag,field.value));
  assert(f.finish());
  return f;
}

Binding distinct(Binding b,U account) {
  b.scope.account_id=b.reference.book.account_id=account;
  b.scope.book_id=b.reference.book.book_id=300+account;
  b.scope.venue_session_id=100+account;
  b.scope.producer_id=200+account;
  return b;
}

struct Sink final:IReportSink {
  U count{},lots{};
  Scope scope{};
  bool apply(const Report& r) override {
    assert(r.scope==scope && r.fact.source_sequence==2+count &&
           r.fact.event_id==1000*scope.account_id+count);
    assert(r.reference==Id("000001") && r.system==Id("1001"));
    if (count) {
      assert(r.execution==Id("42"));
      lots+=r.fact.lots;
    }
    ++count;
    return true;
  }
};
}

// Independent owners deliberately use identical local order, connection,
// client, venue order and execution IDs. Only their bindings distinguish them.
int main() {
  Sink a,b,c;
  OfflineGatewayV1<IbkrProtocol> ib(distinct(IbkrFixture::binding(),10),a,1,1,4);
  OfflineGatewayV1<CqgProtocol> cq(distinct(CqgFixture::binding(),11),b,1,1,4);
  auto binding=distinct(IbkrFixture::binding(),12);
  binding.vendor=Vendor::Fix;
  binding.broker=Id("EX");
  binding.user=Id("TRADER");
  binding.cash_account=binding.investor=Id("A");
  OfflineGatewayV1<FixProtocol> fx(binding,c,1,1,4);
  a.scope=ib.binding().scope;
  b.scope=cq.binding().scope;
  c.scope=fx.binding().scope;
  ICounterGateway* ports[]={&ib,&cq,&fx};
  for (auto* port:ports) assert(port->connect(11));
  auto login=message("A",1,{{98,"0"},{108,"30"}});
  assert(ib.login(11,IbkrFixture::login()) && cq.login(11,CqgFixture::login()) &&
         fx.login(11,{login.view(),utc,1,1,30,9001,9002}));
  for (auto* port:ports) {
    const auto& s=port->binding().scope;
    assert(port->activate({s,7,11,1000*s.account_id,true}));
    auto command=CqgFixture::command();
    command.ticket=port->identify(command.ticket.order);
    command.command.plan.account_id=s.account_id;
    command.command.plan.expected_venue_session_id=s.venue_session_id;
    command.command.event_id+=s.account_id;
    assert(port->submit(command));
  }
  auto ack=message("8",2,{{37,"1001"},{11,"000001"},{17,"ACK"},{150,"0"},{39,"0"},
      {1,"A"},{55,"ESZ4"},{167,"FUT"},{207,"CME"},{54,"1"},{38,"4"},{40,"2"},
      {44,"25"},{15,"USD"},{59,"0"},{151,"4"},{14,"0"},{6,"0"},{75,"20241128"},{77,"O"}});
  assert(fx.order(11,{ack.view()})==Outcome::Applied);
  assert(cq.order(11,CqgFixture::order("000001","1001",State::Working,0))==Outcome::Applied);
  assert(ib.order(11,IbkrFixture::order("000001","1001",State::Working,0))==Outcome::Applied);
  assert(cq.trade(11,CqgFixture::trade("000001","1001","42",2))==Outcome::Applied);
  auto alien=CqgFixture::trade("000001","1001","43",1);
  ++alien.account_id;
  assert(cq.trade(11,alien)==Outcome::Frozen);
  assert(ib.trade(11,IbkrFixture::trade("000001","1001","42",1))==Outcome::Applied);
  auto fill=message("8",3,{{37,"1001"},{11,"000001"},{17,"42"},{150,"F"},{39,"1"},
      {1,"A"},{55,"ESZ4"},{167,"FUT"},{207,"CME"},{54,"1"},{38,"4"},{40,"2"},
      {44,"25"},{15,"USD"},{59,"0"},{32,"3"},{31,"24.75"},{151,"1"},{14,"3"},
      {6,"24.75"},{75,"20241128"},{77,"O"}});
  assert(fx.trade(11,{fill.view()})==Outcome::Applied);
  assert(a.count==2 && b.count==2 && c.count==2 && a.lots==1 && b.lots==2 && c.lots==3);
  assert(cq.stage()==Stage::Frozen && ib.stage()==Stage::Ready && fx.stage()==Stage::Ready);
}
