#ifdef NDEBUG
#undef NDEBUG
#endif
#include "in_memory_execution_fixture.hpp"
#include <gtrader/execution_projection/continuous_counter_v1.hpp>
#include <cstdlib>
#include <cassert>
#include <limits>
#include <type_traits>

namespace {
using namespace gtrader::execution_projection::counter;
using Kind=gtrader::execution_projection::MemoryRouteKindV1;

// Already decoded rows let default CI exercise the same gateway without an SDK.
struct Protocol {
  static constexpr Vendor vendor=Vendor::Ctp;
  using Login=bool;
  using Depth=Book;
  using NativeOrder=Order;
  using NativeTrade=Trade;
  using NativePosition=Position;
  using NativeFunds=Funds;
  using NativeInstrument=Instrument;
  bool login(const Binding&,const Login& ok) { return ok; }
  bool subscription(const Binding&,bool) { return true; }
  bool request(const Binding&,Query) { return true; }
  bool insert(const Binding&,const Submit&) { return true; }
  bool withdraw(const Binding&,const Cancel&,const Order&) { return true; }
  template<class T> std::optional<T> decode(const Binding&,const T& row) const { return row; }
};

Binding binding() {
  return {Vendor::Ctp,{1,10,7,99,31,90,7,42,20241128,300,20,3,7},
      {{1,1,"CNY",2},{2,1,"Asia/Shanghai"},{1,10,300,1},{7,99,1,1,2,{2,1},{1,0},{10,0}}},
      Id("9999"),Id("user"),Id("A"),Id("cash"),Id("SHFE"),Id("rb"),Id("rb2501"),{}};
}
Submit submit(U n) {
  return {{7,900+n},{0,Kind::Submit,{600+n,100+n,1,10,900+n,1,800+n,7,99,4,500+n,
          Side::Buy,100,31},n,0,600+n,0,0,4},Id(n==1 ? "000001" : "000002"),Offset::Open};
}
Order working(U n) {
  return {submit(n).reference,Id(n==1 ? " 001" : " 002"),0,Side::Buy,Offset::Open,
          State::Working,100,4,0,3,4};
}
Trade fill(U n,Text id,U lots=1) {
  const auto r=working(n);
  return {r.reference,r.system,Id(id),0,r.side,r.offset,99,lots};
}
struct Sink final:IReportSink {
  std::array<Report,8> reports{};
  std::size_t count{};
  bool reject{};
  bool apply(const Report& r) override {
    if (reject) return false;
    assert(count<reports.size());
    const auto n=r.ticket.order-900;
    const auto input=submit(n);
    assert((n==1 || n==2) && r.ticket.issuer && r.ticket.order==input.ticket.order && r.ticket.segment==input.ticket.segment && r.scope==binding().scope);
    assert(r.reference==input.reference && r.system==working(n).system && r.offset==input.offset);
    assert(r.fact.plan==input.command.plan && r.fact.quote_sequence==n);
    assert(r.fact.source_sequence==2+count && r.fact.event_id==701+count);
    reports[count++]=r;
    return true;
  }
};
struct Fixture {
  Sink sink;
  OfflineGatewayV1<Protocol> gateway{binding(),sink,2,2,8};
  ICounterGateway& port=gateway;
  Permit grant{binding().scope,7,11,701,true};
  Submit bound(U n) {
    auto s=submit(n);
    s.ticket=port.identify(s.ticket.order);
    return s;
  }
  void login() {
    assert(port.stage()==Stage::Offline && port.connect(11));
    assert(port.stage()==Stage::Connecting && gateway.login(11,true));
    assert(port.stage()==Stage::Synchronizing);
  }
  void ready() {
    login();
    assert(port.activate(grant) && port.stage()==Stage::Ready);
  }
  void two() {
    ready();
    assert(port.submit(bound(1)) && port.submit(bound(2)));
    assert(gateway.order(11,working(1))==Outcome::Applied);
    assert(gateway.order(11,working(1))==Outcome::Duplicate);
    assert(gateway.order(11,working(2))==Outcome::Applied);
  }
};

void native_ids() {
  static_assert(sizeof(Id)==81 && std::is_trivially_copyable_v<Id>);
  Id previous;
  assert(!previous && previous.view().empty());
  for (std::size_t n=1;n<=80;++n) {
    std::string text(n,'0');
    if (n>1) text[0]=' ';
    if (n>2) text.back()=char(0x80+n);
    const Id value(text);
    assert(value && value.view()==text && value!=previous);
    previous=value;
    text.back()='x';
    assert(previous==value && previous.view()==value.view() && previous!=Id(text));
    text.back()='\0';
    assert(!Id(text) && Id(text).view().empty());
  }
  assert(!Id(std::string(81,'0')) && Id(std::string(81,'0'))==Id{});
  previous=Id("001");
  assert(previous.view()=="001" && previous!=Id("1") && previous!=Id("01"));
}

void model() {
  native_ids();
  auto b=binding();
  assert(b.valid() && ticks(b,19.8)==99 && !ticks(b,19.81));
  assert(money(b,-1.23)==-123 && money(b,0)==0 && !money(b,0.001));
  assert(!ticks(b,std::numeric_limits<double>::infinity()));
  assert(!money(b,std::numeric_limits<double>::quiet_NaN()));
  assert(Id(" 01").view()==" 01" && !Id(Text("a\0b",3)) && !Id(std::string(81,'x')));
  ++b.scope.instrument_id;
  assert(!b.valid());
  b=binding();
  b.scope.trading_day=20240230;
  assert(!b.valid());
}

void admission() {
  Fixture login_error;
  assert(!login_error.port.subscribe() && login_error.port.connect(11));
  assert(!login_error.gateway.login(11,false) && !login_error.port.activate(login_error.grant));
  Fixture stale_login;
  assert(stale_login.port.connect(11) && !stale_login.gateway.login(10,true));
  Fixture f;
  f.login();
  assert(!f.port.submit(f.bound(1)));
  Fixture stale;
  stale.login();
  ++stale.grant.scope.epoch;
  assert(!stale.port.activate(stale.grant));
  Fixture shared;
  shared.login();
  shared.grant.exclusive=false;
  assert(!shared.port.activate(shared.grant));
  Fixture revoked;
  revoked.ready();
  assert(revoked.port.submit(revoked.bound(1)));
  revoked.port.disconnect();
  assert(!revoked.port.latest() && revoked.port.connect(12) && revoked.gateway.login(12,true));
  revoked.grant.connection=12;
  assert(revoked.port.stage()==Stage::ReadOnly && !revoked.port.activate(revoked.grant));
  assert(!revoked.port.submit(revoked.bound(2)) && !revoked.sink.count);
  for (auto offset:{Offset::Unknown,Offset::Close,Offset::CloseToday,Offset::CloseYesterday,Offset::Net}) {
    Fixture close;
    close.ready();
    auto command=close.bound(1);
    command.offset=offset;
    assert(!close.port.submit(command));
  }
  Fixture duplicate;
  duplicate.ready();
  assert(duplicate.port.submit(duplicate.bound(1)));
  auto clash=duplicate.bound(2);
  clash.reference=submit(1).reference;
  assert(!duplicate.port.submit(clash));
}

struct TickProtocol : Protocol {
  using Depth=TickBook;
  std::optional<TickBook> decode_ticks(const Binding&,const Depth& row) const { return row; }
};

void native_ticks() {
  for (const TickBook bad:{TickBook{0,99,2,4},TickBook{-1,99,2,4},TickBook{99,99,2,4},
      TickBook{100,99,2,4},TickBook{98,1'000'000'001,2,4},TickBook{98,99,0,4}}) {
    Sink sink;
    OfflineGatewayV1<TickProtocol> g{binding(),sink,2,2,8};
    assert(g.connect(11) && g.login(11,true) && g.subscribe());
    assert(g.depth({11,1,103,104},{98,1'000'000'000,2,4}));
    const Quote expected{{1,20,3,7},1,7,99,103,104,binding().day(),98,1'000'000'000,2,4};
    assert(g.latest() && *g.latest()==expected);
    assert(!g.depth({11,2,104,105},bad) && !g.latest());
  }
}

void market() {
  Fixture f;
  f.ready();
  const Book book{19.6,19.8,2,4};
  assert(f.port.subscribe() && f.gateway.depth({11,1,103,104},book));
  const auto* q=f.port.latest();
  const Quote expected{{1,20,3,7},1,7,99,103,104,binding().day(),98,99,2,4};
  assert(q && *q==expected);
  assert(f.port.unsubscribe() && !f.port.latest());
  for (Book invalid:{Book{19.8,19.8,2,4},Book{19.61,19.8,2,4},Book{19.6,19.8,2,0}}) {
    Fixture bad;
    bad.ready();
    assert(bad.port.subscribe() && bad.gateway.depth({11,1,103,104},book));
    assert(!bad.gateway.depth({11,2,104,105},invalid) && !bad.port.latest());
  }
  for (Clock clock:{Clock{10,1,103,104},Clock{11,2,103,104},Clock{11,1,105,104}}) {
    Fixture bad;
    bad.ready();
    assert(bad.port.subscribe() && !bad.gateway.depth(clock,book) && !bad.port.latest());
  }
}

void queries() {
  Fixture f;
  f.login();
  Request req{Query::Position,11,1};
  Position p{};
  p.direction=Direction::Long;
  p.lots=3;
  p.today=1;
  assert(f.port.query(req) && f.gateway.page({req,false,0},&p) && !f.port.rows(req));
  p.direction=Direction::Short;
  p.lots=2;
  assert(f.gateway.page({req,true,0},&p));
  auto result=f.port.rows(req);
  assert(result && result->size()==2 && std::get<Position>((*result)[0]).lots==3 &&
         std::get<Position>((*result)[1]).direction==Direction::Short);
  Request empty{Query::Trade,11,2};
  assert(f.port.query(empty) && !f.port.rows(req) && f.gateway.end({empty,true,0}));
  auto rows=f.port.rows(empty);
  assert(rows && rows->empty() && f.port.stage()==Stage::Synchronizing);
  f.port.disconnect();
  assert(!f.port.rows(empty));
  Fixture overflow;
  overflow.login();
  assert(overflow.port.query(req) && overflow.gateway.page({req,false,0},&p));
  assert(overflow.gateway.page({req,false,0},&p));
  assert(!overflow.gateway.page({req,true,0},&p) && !overflow.port.rows(req));
  Fixture wrong_kind;
  wrong_kind.login();
  const auto wrong=working(1);
  assert(wrong_kind.port.query(req) && !wrong_kind.gateway.page({req,true,0},&wrong));
  assert(!wrong_kind.port.rows(req));
  for (Page page:{Page{{Query::Position,11,2},true,0},Page{{Query::Position,10,1},true,0},
                 Page{req,true,42}}) {
    Fixture bad;
    bad.login();
    assert(bad.port.query(req) && bad.gateway.page({req,false,0},&p));
    assert(!bad.gateway.page(page,&p) && !bad.port.rows(req));
  }
}

void interleaved() {
  Fixture f;
  f.two();
  assert(f.gateway.trade(11,fill(2,"0002",4))==Outcome::Applied);
  assert(f.gateway.trade(11,fill(2,"0002",4))==Outcome::Duplicate);
  assert(f.gateway.trade(11,fill(1,"0001"))==Outcome::Applied);
  const auto a=f.bound(1);
  Cancel c{a.ticket,{0,Kind::CancelRequest,a.command.plan,1,0,801,0,801}};
  assert(f.port.cancel(c));
  auto cancelled=working(1);
  cancelled.state=State::Cancelled;
  cancelled.filled=1;
  assert(f.gateway.order(11,cancelled)==Outcome::Applied);
  const auto& r=f.sink.reports;
  assert(f.sink.count==5 && r[0].fact.kind==Kind::Accepted && r[1].fact.kind==Kind::Accepted);
  assert(r[2].execution.view()=="0002" && r[2].fact.lots==4 && r[3].execution.view()=="0001" &&
         r[3].fact.price_ticks==99 && r[3].fact.execution_id!=r[2].fact.execution_id);
  assert(r[4].fact.kind==Kind::Cancelled && r[4].fact.cancel_request_id==801 && r[4].fact.lots==3);
}

void halted() {
  Fixture f;
  f.ready();
  assert(f.port.submit(f.bound(1)) && f.gateway.order(11,working(1))==Outcome::Applied);
  Request r{Query::Instrument,11,1};
  auto i=binding().reference.instrument;
  Instrument halt{i.price_tick,i.contract_multiplier,false,0};
  assert(f.port.query(r) && f.gateway.page({r,true,0},&halt));
  assert(!f.port.submit(f.bound(2)));
  assert(f.gateway.trade(11,fill(1,"01"))==Outcome::Applied);
  auto a=f.bound(1);
  Cancel c{a.ticket,{0,Kind::CancelRequest,a.command.plan,1,0,801,0,801}};
  assert(f.port.cancel(c));
  auto pending=working(1);
  pending.state=State::CancelPending;
  assert(f.gateway.order(11,pending)==Outcome::Frozen);
}

void bridge() {
  using namespace gtrader::execution_projection;
  using Step=BusinessStepV1;
  using Bridge=ContinuousCounterV1<Protocol>;
  char dir[]="/tmp/unified-counter-XXXXXX";
  assert(mkdtemp(dir));
  auto b=binding();
  BusinessGroupConfigV1 a{{1,99,7,11},{},{5,{}},{7,99,99,11,5},95,12,32};
  BusinessPartitionV1 p{b.scope,gtrader::test::MemoryFixture{}.strategy,b.reference,
                        902,1,802,602,8,91,43,1,{}};
  p.order_capacity=p.strategy.max_sequence=1;
  a.partitions.push_back(p);
  a.active_slots=2;
  auto g=Bridge::start(b,a,{a.group,20241128,1,90},{4,1ULL<<30,18,100},
      {a.group,10,b.reference.currency,900,100,2},std::filesystem::path(dir)/"segment",2);
  assert(g && g->connect(11) && g->login(11,true));
  Request r{Query::Instrument,11,1};
  const auto& i=b.reference.instrument;
  Instrument instrument{i.price_tick,i.contract_multiplier,true,0};
  assert(!g->activate({b.scope,7,11,701,true}));
  assert(g->query(r) && g->page({r,true,0},&instrument));
  assert(g->activate({b.scope,7,11,701,true}) && g->subscribe());
  Ticket ticket{};
  assert(g->depth({11,1,103,104},{19.6,19.8,2,4},105,105,ticket)==Step::Reserved);
  assert(g->submit(ticket,Id("000001"),106)==Step::Submitted);
  assert(g->order(11,working(1),107)==Outcome::Applied);
  assert(g->trade(11,fill(1,"001",4),108)==Outcome::Applied);
  assert(g->owner().position(10,7,99)==4 && !g->owner().exposure(10)->held);
  g.reset();
  std::filesystem::remove_all(dir);
}

void conflicts() {
  for (auto conflict:{fill(1,"01",2),fill(2,"01")}) {
    Fixture f;
    f.two();
    assert(f.gateway.trade(11,fill(1,"01"))==Outcome::Applied);
    assert(f.gateway.trade(11,conflict)==Outcome::Frozen);
    assert(f.port.stage()==Stage::Frozen && f.sink.count==3);
  }
  Fixture failed;
  failed.ready();
  assert(failed.port.submit(failed.bound(1)));
  failed.sink.reject=true;
  assert(failed.gateway.order(11,working(1))==Outcome::Frozen);
  failed.sink.reject=false;
  assert(failed.port.stage()==Stage::Frozen && !failed.port.submit(failed.bound(2)));
  assert(failed.gateway.order(11,working(1))==Outcome::Frozen && !failed.sink.count);
}
}

int main() {
  model();
  admission();
  native_ticks();
  market();
  queries();
  interleaved();
  conflicts();
  halted();
  bridge();
}
