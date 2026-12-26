#ifdef NDEBUG
#undef NDEBUG
#endif
#include <gtrader/execution_projection/counter_account_cut_v1.hpp>
#include "counter_audit_fixture_v1.hpp"
#include "cqg_protocol_fixture_v1.hpp"
#include "in_memory_execution_fixture.hpp"
#include <cstdlib>

namespace {
using namespace gtrader;
using namespace execution_projection;
using namespace execution_projection::counter;
using Cut=CounterAccountCutV1;
using F=CqgFixture;
using Routes=CounterRoutesV1;
using Step=BusinessStepV1;
using Adapter=ContinuousCounterV1<CqgProtocol>;
using Path=std::filesystem::path;
using Funding=MemoryBusinessGroupV1::Replay::Funding;
constexpr U day=20241129;
// The two days have 4 headers each. Day one has 4 orders, one correction
// and either 4 or 5 fills. Amendments themselves make no owner cash entry.
constexpr U through=43,unresolved_through=40;
constexpr std::array<Text,4> clients{"000001","000002","000003","000001"};
constexpr std::array<Text,4> systems{"1001","1002","1003","1001"};

struct Plan {
  BusinessGroupConfigV1 first{{1,99,7,11},{},{5,{}},{7,99,99,11,5},95,12,32,8};
  BusinessGroupConfigV1 next{};
  std::array<Routes::Route,4> routes{};
  std::array<Funding,2> funding{{{first.group,10,F::binding().reference.currency,90000,100,2},
                                 {first.group,20,F::binding().reference.currency,50000,50,1}}};

  Plan() {
    const auto b=F::binding();
    BusinessPartitionV1 p{b.scope,test::MemoryFixture{}.strategy,b.reference,902,1,802,602,24,91,43,1,{}};
    p.order_capacity=p.strategy.max_sequence=2;
    for (U i=0;i<4;++i) {
      if (i==2) p.scope.instrument_id=p.reference.instrument.instrument_id=p.strategy.instrument=100;
      if (i==3) {
        p.scope.instrument_id=p.reference.instrument.instrument_id=p.strategy.instrument=99;
        p.scope.account_id=p.reference.book.account_id=p.strategy.account=20;
        p.scope.book_id=p.reference.book.book_id=p.strategy.book=400;
      }
      first.partitions.push_back(p);
      auto& r=routes[i];
      r={b,4,8};
      r.binding.scope=p.scope;
      r.binding.reference=p.reference;
      if (i==2) r.binding.contract=Id("F.US.EPH25");
      else if (i==3) r.binding.investor=r.binding.cash_account=Id("SIM-18");
      else r.initial={1,2,3,4};
      ++p.order;
      ++p.plan;
      ++p.reservation;
      ++p.scope.partition_key;
      p.scope.feed_partition=++p.strategy.source.partition;
      p.strategy.intent_id_base+=200;
    }
    next=ContinuousTradingV1::successor(first,day).value();
  }
};

Adapter& send(Routes& group,const BusinessGroupConfigV1& c,U i,U now,Ticket& t) {
  auto* a=group.attach<CqgProtocol>(i,c.group.generation);
  const auto& scope=c.partitions[i].scope;
  auto login=F::login();
  login.day=scope.trading_day;
  auto meta=F::instrument();
  auto depth=F::depth();
  auto ack=F::order(clients[i],systems[i],State::Working,0);
  if (i==2) {
    login.symbol=meta.contract_symbol=Id("F.US.EPH25");
    login.contract_id=meta.contract_id=depth.contract_id=ack.contract_id=43;
  }
  if (i==3) {
    login.account=Id("SIM-18");
    login.account_id=ack.account_id=18;
  }
  Request request{Query::Instrument,11,1};
  assert(a && a->connect(11) && a->login(11,login) && a->query(request) && a->page({request,true,0},&meta));
  assert(a->activate({scope,c.group.generation,11,701+i*100,true,true}) && a->subscribe());
  assert(a->depth({11,1,now-2,now-1},depth,now,now,t)==Step::Reserved);
  assert(a->submit(t,Id(clients[i]),now+1)==Step::Submitted);
  assert(a->order(11,ack,now+2)==Outcome::Applied);
  return *a;
}

runtime::ReplaySealV1 record(const Plan& plan,CounterAuditFixtureV1& archive,const Path& dir,bool pending=false) {
  const auto& c=plan.first;
  auto group=Routes::start(c,{c.group,20241128,1,90},{3,1ULL<<30,18,100},plan.funding,
                           dir/"original",plan.routes,2,archive.journal);
  assert(group);
  Ticket t{};
  auto& a=send(*group,c,0,105,t);
  assert(a.trade(11,F::trade("000001","1001","000123",2),108)==Outcome::Applied);
  const auto original=t;
  auto& b=send(*group,c,1,109,t);
  assert(b.trade(11,F::trade("000002","1002","000124",4),112)==Outcome::Applied);
  // One original fill revised to three lots at the new price.
  const auto& p=c.partitions[1];
  const auto& s=p.scope;
  const U id=20001,trade=802;
  const execution::ExecutionCorrectionV2 correction{
    id,s.tenant_id,s.venue_id,p.correction_producer,p.correction_epoch,1,id,trade,
    {s.tenant_id,s.venue_id,s.venue_session_id,trade},0,1,execution::CorrectionKindV2::Replace,
    {s.tenant_id,p.correction_producer,s.partition_key,p.correction_epoch,id},
    {s.tenant_id,s.producer_id,s.partition_key,s.epoch,trade},
    contracts::ReplacementTradeV2{s.account_id,s.instrument_id,Side::Buy,t.order,1,3,98}};
  assert(b.correct(t,"000124",correction,113)==Step::Corrected);
  auto& other=send(*group,c,2,114,t);
  auto& separate=send(*group,c,3,118,t);
  const Amend amend{original,30001,1,3,99,Id("000004")};
  assert(a.amend(amend,121)==AmendResult::Requested);
  const auto& next=plan.next;
  assert(group->arm(next,{next.group,day,2,130},dir/"next") && group->advance(130));
  if (!pending) {
    auto ack=F::order("000004","1001",State::Partial,2);
    ack.qty={3,0};
    ack.order_id=Id("2001");
    ack.orig_cl_order_id=Id("000001");
    ack.scaled_limit_price=2475;
    CqgProtocol::NativeAmend reply{ack,9,Id("000001"),Id("000004"),0,40001};
    assert(a.amend_report(11,reply,131)==AmendResult::Accepted);
    auto after=F::trade("000004","1001","000126",1);
    after.order_id=Id("2001");
    assert(a.trade(11,after,132)==Outcome::Applied);
  }
  auto& fresh=send(*group,next,0,135,t);
  assert(fresh.trade(11,F::trade("000001","1001","000123",1),138)==Outcome::Applied);
  auto late=F::trade("000003","1003","000125",1);
  late.contract_id=43;
  assert(other.trade(11,late,139)==Outcome::Applied);
  auto separate_fill=F::trade("000001","1001","000123",4);
  separate_fill.account_id=18;
  assert(separate.trade(11,separate_fill,140)==Outcome::Applied);
  const std::array configs{c,next};
  return archive.verify(group->owner(),configs,plan.routes,plan.funding,pending ? 5 : 6,pending);
}

// Script for an independent observer. Neither archive contents, owner state,
// local order IDs nor bridge outputs supply any expected business value.
struct Independent {
  std::array<Cut::Member,6> members{};
  std::array<Row,4> orders{},trades{},positions{};
  std::array<Row,2> changed{};
  std::array<Row,1> cash{};
  std::vector<Cut::Answer> answers;

  explicit Independent(const Plan& p,bool pending=false) {
    for (U i=0;i<6;++i) {
      const bool old=i<3;
      const auto& config=old ? p.first : p.next;
      const auto index=i%3;
      auto& m=members[i];
      m.binding=p.routes[index].binding;
      m.binding.scope=config.partitions[index].scope;
      m.window={p.first.group,config.group.generation,index,old ? 1U : 2U,11,71,
                old ? (pending ? 21U : 22U) : 8U,8001,pending ? unresolved_through : through};
      m.requests={21+4*i,22+4*i,0,0};
      if (i==3 || i==5) m.requests[2]=23+4*i;
      if (i==3) m.requests[3]=24+4*i;
      if (i<4) {
        const U filled=i==0 ? 2 : i==1 ? 3 : 1;
        const Id client(clients[index]),system(systems[index]);
        orders[i]=Order{client,system,0,Side::Buy,Offset::Open,State::Partial,100,4,filled};
        trades[i]=Trade{client,system,Id(index==0 ? "000123" : index==1 ? "000124" : "000125"),
                        0,Side::Buy,Offset::Open,i==1 ? 98 : 99,filled};
      }
      if (i==0 && !pending) {
        const Id client("000004"),system("1001");
        orders[0]=Order{client,system,0,Side::Buy,Offset::Open,State::Filled,99,3,3};
        std::get<Order>(orders[0]).native_system=Id("2001");
        changed[0]=trades[0];
        std::get<Trade>(changed[0]).terms=Trade::Terms{4,2,100};
        changed[1]=Trade{client,system,Id("000126"),0,Side::Buy,Offset::Open,99,1};
        std::get<Trade>(changed[1]).native_system=Id("2001");
        std::get<Trade>(changed[1]).terms=Trade::Terms{3,3,99};
      }
      add(i,0,Query::Order,i<4 ? std::span<Row>(&orders[i],1) : std::span<Row>{});
      if (!i && !pending) add(i,1,Query::Trade,changed);
      else add(i,1,Query::Trade,i<4 ? std::span<Row>(&trades[i],1) : std::span<Row>{});
    }
    positions={position(Direction::Long,1,pending ? 8 : 9),position(Direction::Short,0,7),
               position(Direction::Long,0,1),position(Direction::Short,0,0)};
    add(3,2,Query::Position,{positions.data(),2},Cut::Holds{{0,0,pending ? 6U : 5U},{}});
    add(5,2,Query::Position,{positions.data()+2,2},Cut::Holds{{0,0,3},{}});
    Funds f{};
    f.currency=Id("USD");
    const Amount filled=pending ? 7 : 8;
    f.balance=90000-filled*2;
    f.commission=filled*2;
    f.margin=filled*100;
    f.frozen_margin=(16-filled)*100;
    f.frozen_fee=(16-filled)*2;
    f.available=90000-16*102;
    cash[0]=f;
    add(3,3,Query::Funds,cash);
  }
  static Position position(Direction d,U today,U yesterday) {
    Position p{};
    p.direction=d;
    p.lots=today+yesterday;
    p.today=today;
    return p;
  }
  void add(U i,U k,Query kind,std::span<const Row> rows,std::optional<Cut::Holds> h={}) {
    const auto& m=members[i];
    Page end{{kind,71,m.requests[k]},true,0};
    answers.push_back({{m.binding,m.window,end,rows.size(),true,rows},h});
  }
};

// Reuse the native order, system and trade numbers in a different account.
// An account-level sum must not include a sibling wallet's positions or cash.
void second_account(const Plan& p,const runtime::ReplaySealV1& seal,const Path& path,bool pending=false) {
  std::array<Cut::Member,2> members{};
  for (U i=0;i<2;++i) {
    auto& m=members[i];
    m.binding=p.routes[3].binding;
    const auto& c=i ? p.next : p.first;
    m.binding.scope=c.partitions[3].scope;
    m.window={p.first.group,c.group.generation,3,i+1,11,71,i ? 8U : (pending ? 21U : 22U),8001,pending ? unresolved_through : through};
  }
  auto& past=members[0];
  auto& now=members[1];
  past.requests={1,2};
  now.requests={3,4,5,6};
  const Id ref("000001"),system("1001");
  const std::array<Row,1> orders{Order{ref,system,0,Side::Buy,Offset::Open,State::Filled,100,4,4}};
  const std::array<Row,1> trades{Trade{ref,system,Id("000123"),0,Side::Buy,Offset::Open,99,4}};
  const std::array<Row,2> positions{Independent::position(Direction::Long,0,4),
                                    Independent::position(Direction::Short,0,0)};
  Funds f{};
  f.currency=Id("USD");
  f.balance=49996;
  f.commission=4;
  f.margin=200;
  f.frozen_margin=f.frozen_fee=0;
  f.available=49796;
  const std::array<Row,1> cash{f};
  const std::array<Cut::Answer,6> answers{{
    {{past.binding,past.window,{{Query::Order,71,1},true,0},1,true,orders}},
    {{past.binding,past.window,{{Query::Trade,71,2},true,0},1,true,trades}},
    {{now.binding,now.window,{{Query::Order,71,3},true,0},0,true,{}}},
    {{now.binding,now.window,{{Query::Trade,71,4},true,0},0,true,{}}},
    {{now.binding,now.window,{{Query::Position,71,5},true,0},2,true,positions},Cut::Holds{}},
    {{now.binding,now.window,{{Query::Funds,71,6},true,0},1,true,cash}}
  }};
  const auto result=Cut::compare({seal,512,day,members},path,answers);
  assert(result.status==Cut::Status::Matched && result.original==8 && result.independent_rows==5);
  assert(result.funds && result.funds->available==49796 && result.scope.account_id==20);
}

// Normalized CTP events without an SDK. A close buy locks one prior short
// and three current shorts. An identical total with the wrong split fails.
void close_holds(const Path& path) {
  using Action=CounterActionV1;
  const Binding b{Vendor::Ctp,{1,10,7,99,31,90,7,42,20241128,300,20,3,7},
    {{1,1,"CNY",2},{2,1,"Asia/Shanghai"},{1,10,300,1},{7,99,1,1,2,{1,0},{1,0},{10,0}}},
    Id("9999"),Id("user"),Id("invest"),Id("cash"),Id("DCE"),Id("m"),Id("m2501"),{}};
  const Cut::Window w{{1,99,7,11},7,0,1,11,71,4,8001,5,3,4};
  assert(std::filesystem::create_directory(path));
  CounterAuditFixtureV1 archive(w.owner,path);
  CounterEventV1 e{};
  e.action=Action::Bind;
  e.vendor=b.vendor;
  e.segment=7;
  e.day=b.scope.trading_day;
  e.scope=b.scope;
  e.initial={0,0,3,2,CounterPositionRiskV1::CloseRule::TodayFirst};
  e.producer=91;
  e.epoch=51;
  e.opening=5000;
  e.margin=100;
  e.fee=2;
  e.published=1;
  assert(archive.journal->append(e,{0,0,0,0,0,0,5000,0,{},{3,2}},1));
  const CounterViewV1 held{4,0,0,0,400,8,4592,0,{},{3,2,3,1}};
  e.action=Action::Reserve;
  e.producer=e.epoch=e.opening=e.margin=e.fee=0;
  e.initial={};
  e.connection=11;
  e.order=902;
  e.side=Side::Buy;
  e.offset=Offset::Close;
  e.lots=4;
  e.published=2;
  assert(archive.journal->append(e,held,2));
  e.action=Action::Submit;
  e.reference=Id("001");
  e.event=602;
  e.ticks=100;
  e.published=3;
  assert(archive.journal->append(e,held,3));
  e.origin=CounterOriginV1::Push;
  e.system=Id("0100");
  auto notice=e;
  notice.action=Action::OrderNotice;
  notice.state=U(State::Working);
  notice.front=3;
  notice.session=4;
  assert(archive.journal->append(notice,held,4));
  e.action=Action::Accepted;
  e.event=700;
  e.sequence=2;
  e.lots=e.ticks=0;
  e.published=4;
  assert(archive.journal->append(e,held,5));
  const auto seal=archive.journal->finish().seal;
  assert(seal);
  const std::array members{Cut::Member{b,w,{21,22,23,24}}};
  const std::array<Row,1> orders{Order{Id("001"),Id("0100"),0,Side::Buy,Offset::Close,
                                      State::Working,100,4,0,3,4}};
  const std::array<Row,2> positions{Independent::position(Direction::Long,0,0),
                                    Independent::position(Direction::Short,3,2)};
  Funds f{};
  f.currency=Id("CNY");
  f.balance=5000;
  f.commission=f.margin=0;
  f.frozen_margin=400;
  f.frozen_fee=8;
  f.available=4592;
  const std::array<Row,1> cash{f};
  std::array<Cut::Answer,4> answers{{
    {{b,w,{{Query::Order,71,21},true,0},1,true,orders}},
    {{b,w,{{Query::Trade,71,22},true,0},0,true,{}}},
    {{b,w,{{Query::Position,71,23},true,0},2,true,positions},Cut::Holds{{},{3,1,0}}},
    {{b,w,{{Query::Funds,71,24},true,0},1,true,cash}}
  }};
  const auto read=[&]{ return Cut::compare({*seal,32,20241128,members},archive.path,answers); };
  assert(read().status==Cut::Status::Matched);
  answers[2].holds->shorts={2,2,0};
  assert(read().first.field=="short.frozen_today");
}

void exercise(const Path& path) {
  const Plan plan;
  CounterAuditFixtureV1 archive(plan.first.group,path);
  const auto seal=record(plan,archive,path);
  second_account(plan,seal,archive.path);
  Independent data(plan);
  Cut::Anchor pin{seal,512,day,data.members};
  auto read=[&] { return Cut::compare(pin,archive.path,data.answers); };
  const auto ok=read();
  if (ok.status!=Cut::Status::Matched)
    std::fprintf(stderr,"difference %.*s at %llu rows=%llu\n",int(ok.first.field.size()),
                 ok.first.field.data(),(unsigned long long)ok.first.ordinal,(unsigned long long)seal.cut.attempted);
  assert(ok.status==Cut::Status::Matched && ok.original==35 && ok.independent_rows==14);
  assert(ok.funds && ok.funds->available==88368 && ok.notices==10 && ok.booked==9);

  assert(ok.bindings==6 && ok.orders==4 && ok.effective_trades==5 && ok.inventory.size()==2);
  assert(ok.inventory[0].instrument==99 && ok.inventory[0].longs.today==1 &&
         ok.inventory[0].longs.yesterday==9 && ok.inventory[0].longs.pending_open==5 &&
         ok.inventory[0].shorts.yesterday==7);
  assert(ok.inventory[1].instrument==100 && ok.inventory[1].longs.yesterday==1 &&
         ok.inventory[1].longs.pending_open==3);

  using Status=Cut::Status;
  auto& answers=data.answers;
  auto& members=data.members;
  auto changed=[&]<class T>(T& slot,std::type_identity_t<T> value,Text field,Status status=Status::Unknown) {
    auto original=std::exchange(slot,value);
    const auto result=read();
    slot=original;
    if (result.first.field!=field)
      std::fprintf(stderr,"expected %.*s, got %.*s\n",int(field.size()),field.data(),
                   int(result.first.field.size()),result.first.field.data());
    assert(result.status==status && result.first.field==field && result.inventory.empty() && !result.funds);
    return result;
  };

  // Complete member and answer sets can arrive in any order. Removing an
  // inactive route from BOTH sets must still fail against the recorded binds.
  std::ranges::reverse(answers);
  std::swap(members.front(),members.back());
  assert(read().status==Status::Matched);
  std::swap(members.front(),members.back());
  std::ranges::reverse(answers);
  auto reduced=answers;
  reduced.erase(reduced.begin()+8,reduced.begin()+10);
  std::swap(members[4],members[5]);
  auto part=pin;
  part.members=pin.members.first(5);
  assert(Cut::compare(part,archive.path,reduced).first.field=="owner.member");
  std::swap(members[4],members[5]);
  changed(members[4],members[3],"anchor.member");
  changed(members[1].binding.cash_account,Id("SIM-18"),"anchor.member");
  changed(members[1].binding.contract,Id("F.US.EPH25"),"anchor.contract");
  changed(members[1].requests[1],members[0].requests[1],"anchor.request");
  changed(members[1].window.snapshot,8002,"anchor.member");
  changed(members[1].window.term,3,"anchor.segment");
  for (U i=3;i<6;++i) members[i].window.term=1;
  assert(read().first.field=="anchor.term");
  for (U i=3;i<6;++i) members[i].window.term=2;
  changed(members[1].window.published,23,"anchor.segment");
  changed(members[1].window.connection,12,"owner.binding");
  changed(members[4].requests[2],901,"anchor.position");
  changed(members[4].requests[3],902,"anchor.funds");
  changed(members[3].requests[3],0,"query.coverage");
  changed(pin.day,20241128,"anchor.summary");
  changed(pin.max_records,through-1,"anchor");
  changed(answers[0],answers[2],"query.coverage");
  changed(answers[0].page.binding,plan.routes[3].binding,"query.identity");
  changed(answers[0].page.window.route,8,"query.identity");
  changed(answers[1].page.end.request.id,123,"query.identity");
  changed(answers[1].page.end.last,false,"query.incomplete");
  changed(answers[8].page.exhaustive,false,"query.incomplete");
  changed(answers[8].page.end.error,32,"query.incomplete");

  auto& order=std::get<Order>(data.orders[0]);
  changed(order.reference,Id("000001"),"order.reference",Status::Conflict);
  changed(order.native_system,{},"order.native_system",Status::Conflict);
  changed(std::get<Trade>(data.changed[0]).native_system,Id("2001"),"trade.native_system",Status::Conflict);
  changed(std::get<Trade>(data.changed[1]).native_system,{},"trade.native_system",Status::Conflict);
  changed(order.limit_ticks,100,"order.price",Status::Conflict);
  changed(order.lots,4,"order.lots",Status::Conflict);
  changed(order.state,State::Partial,"order.state",Status::Conflict);
  changed(std::get<Trade>(data.changed[0]).reference,Id("000004"),"trade.order",Status::Conflict);
  changed(std::get<Trade>(data.changed[0]).terms,Trade::Terms{3,2,99},"trade.terms",Status::Conflict);
  changed(std::get<Trade>(data.changed[1]).terms,Trade::Terms{4,3,100},"trade.terms",Status::Conflict);
  changed(std::get<Trade>(data.changed[1]).terms,Trade::Terms{3,2,99},"trade.terms",Status::Conflict);
  std::swap(data.changed[0],data.changed[1]);
  assert(read().status==Status::Matched);
  std::swap(data.changed[0],data.changed[1]);
  const auto correction=changed(std::get<Trade>(data.trades[1]).price_ticks,99,"trade.price",Status::Conflict);
  assert(correction.window.route==1 && correction.window.segment==7 && correction.first.ordinal &&
         correction.request==26 && correction.row==1 && std::get<Amount>(correction.expected)==98);
  auto empty=answers[2].page;
  empty.rows={};
  empty.count=0;
  changed(answers[2].page,empty,"order.absent");
  empty=answers[1].page;
  empty.rows=empty.rows.first(1);
  empty.count=1;
  changed(answers[1].page,empty,"trade.absent");
  changed(data.changed[1],data.changed[0],"trade.duplicate",Status::Conflict);
  const auto extra=changed(std::get<Trade>(data.trades[3]).execution,Id("999999"),"trade.execution");
  assert(extra.query_only && !extra.first.ordinal);

  // Same net across contracts, or same gross with a stale trading-day
  // split, cannot substitute for correct independent long/short inventories.
  auto& long_a=std::get<Position>(data.positions[0]);
  auto& long_b=std::get<Position>(data.positions[2]);
  ++long_a.lots;
  --long_b.lots;
  assert(read().first.field=="position.long");
  --long_a.lots;
  ++long_b.lots;
  changed(long_a.today,2,"position.today",Status::Conflict);
  changed(std::get<Position>(data.positions[1]).today,{},"position.basis");
  changed(answers[12].holds,{},"position.holds");
  changed(answers[12].holds->longs.pending_open,4,"long.pending_open",Status::Conflict);
  changed(answers[12].holds->shorts.frozen_yesterday,1,"short.frozen_yesterday",Status::Conflict);
  changed(answers[13].holds->longs.frozen_today,1,"long.frozen_today",Status::Conflict);
  auto split=answers[12].page;
  std::array<Row,3> details{Independent::position(Direction::Long,1,3),
                            Independent::position(Direction::Long,0,6),data.positions[1]};
  std::get<Position>(details[0]).detail=Id("detail-1");
  std::get<Position>(details[1]).detail=Id("detail-2");
  split.rows=details;
  split.count=3;
  std::swap(answers[12].page,split);
  assert(read().status==Status::Matched);
  changed(std::get<Position>(details[1]).detail,Id("detail-1"),"position.duplicate",Status::Conflict);
  std::swap(answers[12].page,split);
  auto& funds=std::get<Funds>(data.cash[0]);
  changed(funds.currency,Id("EUR"),"funds.currency",Status::Conflict);
  changed(funds.commission,14,"funds.commission",Status::Conflict);
  changed(funds.frozen_margin,700,"funds.frozen_margin",Status::Conflict);
  changed(funds.available,49796,"funds.available",Status::Conflict);
  changed(funds.available,{},"funds.available");
  changed(funds.frozen_fee,{},"funds.incomplete");
  assert(read().status==Status::Matched);

  assert(std::filesystem::create_directory(path/"pending"));
  CounterAuditFixtureV1 pending(plan.first.group,path/"pending");
  const auto waiting=record(plan,pending,path/"pending",true);
  second_account(plan,waiting,pending.path,true);
  Independent before(plan,true);
  const auto unresolved=Cut::compare({waiting,512,day,before.members},pending.path,before.answers);
  assert(unresolved.status==Status::Unknown && unresolved.first.field=="notice.pending");
}
}

int main() {
  char root[]="/tmp/counter-account-cut-XXXXXX";
  assert(mkdtemp(root));
  exercise(root);
  close_holds(Path(root)/"close");
  std::filesystem::remove_all(root);
}
