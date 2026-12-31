#ifdef NDEBUG
#undef NDEBUG
#endif
#include "counter_routes_fixture_v1.hpp"
#include "counter_audit_fixture_v1.hpp"
#include <gtrader/execution_projection/counter_cut_v1.hpp>
#include <cassert>
#include <filesystem>
#include <string>

namespace {
using namespace gtrader::execution_projection;
using namespace gtrader::execution_projection::counter;
using Fixture=RouteFixtureV1<FixRouteFixture>;
using Path=std::filesystem::path;
using Step=BusinessStepV1;
using Result=AmendResult;

fix::Frame pending_frame(U seq,Text previous,Text next,Text exec,bool filled) {
  return FixRouteFixture::inbound("8",seq,{{1,"A"},{37,previous},{11,next},
      {41,previous},{17,exec},{150,"E"},{39,"E"},{55,"ESZ4"},{167,"FUT"},
      {207,"XCME"},{54,"1"},{77,"O"},{38,"4"},{40,"2"},{44,"25"},{59,"0"},
      {15,"USD"},{75,"20241128"},{14,filled ? "1" : "0"},{151,filled ? "3" : "4"},{6,filled ? "24.75" : "0"}});
}

struct Lane {
  Fixture fixture;
  BusinessGroupConfigV1 config{{1,99,7,11},{},{5,{}},{7,99,99,11,5},95,12,32};
  CounterRoutesV1::Route route{fixture.binding(),4,0};
  MemoryBusinessGroupV1::Replay::Funding funds{config.group,10,route.binding.reference.currency,90000,100,2};
  std::unique_ptr<CounterRoutesV1> routes;
  Fixture::Bridge* g{};
  Ticket a{},b{};
  U now{100};
  static constexpr U connection=11;

  Lane(const Path& dir,bool allow=true,std::shared_ptr<ICounterEvidenceV1> journal={},
       CounterHistoryBudgetV1 history={},U normalized=0) {
    route.history=history;
    config.amendment_capacity=normalized;
    config.active_slots=2;
    config.partitions.push_back(route_partition(route.binding,0,2));
    routes=CounterRoutesV1::start(config,{config.group,20241128,1,90},{3,1ULL<<30,18,100},
        {&funds,1},dir/"orders",{&route,1},1,std::move(journal));
    assert(routes);
    g=routes->attach<FixProtocol>(0);
    assert(g && fixture.start(*g,route.binding,config.group.generation,connection,10000,allow));
    for (U seq:{1u,2u}) {
      now+=3;
      auto& t=seq==1 ? a : b;
      assert(fixture.depth(*g,{connection,seq,now-2,now-1},now,now,t)==Step::Reserved);
      assert(fixture.submit(*g,t,seq,++now)==Step::Submitted);
      assert(fixture.accept(*g,seq,++now)==Outcome::Applied);
    }
    assert(fixture.fill(*g,1,123,1,++now)==Outcome::Applied);
    exposure(1);
  }

  void exposure(U filled) const {
    const auto x=g->owner().exposure(10);
    assert(x && x->filled==filled && x->held==8-filled &&
           g->owner().position(10,7,99)==std::int64_t(filled));
    const auto& longs=g->positions().position(Direction::Long);
    assert(longs.today==filled && longs.pending_open==8-filled);
  }
  U seq() const { return g->protocol().expected_inbound(); }
  Amend change() const { return {a,701,1,3,99,Id("R1")}; }
  Result request() { return g->amend(change(),++now); }

  void reject_second_change() {
    assert(g->amend({a,703,2,3,98,Id("R2")},++now)==Result::Requested);
    // A duplicate of the first acceptance must not consume the current
    // pending request, its reservation or a new status slot.
    const auto before=g->working(a);
    const auto room=g->remaining_history();
    assert(before && before->pending==703 && ack()==Result::Replay);
    assert(g->working(a)==before && g->remaining_history().fix_statuses==room.fix_statuses);
    auto rejected=FixRouteFixture::inbound("9",seq(),{{1,"A"},{37,"000001"},
        {11,"R2"},{41,"R1"},{39,"1"},{434,"2"},{102,"2"}});
    assert(g->amend_report(connection,{rejected.view()},++now)==Result::Rejected);
  }

  Result pending(Text exec) {
    auto pending=pending_frame(seq(),"000001","R1",exec,true);
    return g->amend_report(connection,{pending.view()},++now);
  }

  Result ack(Text previous="000001",Text system="000001",Text exec="Replacement",
             Text side="1",Text px="24.75") {
    auto f=FixRouteFixture::inbound("8",seq(),{{1,"A"},{37,system},{11,"R1"},{41,previous},
        {17,exec},{150,"5"},{39,"1"},{55,"ESZ4"},{167,"FUT"},{207,"XCME"},{54,side},
        {77,"O"},{38,"3"},{40,"2"},{44,px},{59,"0"},{15,"USD"},{75,"20241128"},
        {14,"1"},{151,"2"},{6,"24.75"}});
    return g->amend_report(connection,{f.view()},++now);
  }
  Outcome trade(Text ref,Text exec,Text price="24.75") {
    auto f=FixRouteFixture::inbound("8",seq(),{{1,"A"},{37,"000001"},{11,ref},{17,exec},
        {150,"F"},{39,"1"},{55,"ESZ4"},{167,"FUT"},{207,"XCME"},{54,"1"},{77,"O"},
        {38,"3"},{40,"2"},{44,"24.75"},{59,"0"},{15,"USD"},{75,"20241128"},
        {32,"1"},{31,price},{14,"2"},{151,"1"},{6,"24.75"}});
    return g->trade(connection,{f.view()},++now);
  }
};

// The session and the receiving route index the same ClOrdID. A replay
// must not claim a fresh ID, and a pending rename already owns its alias.
void submission_ids(const Path& root,bool shared,Id first,Id next) {
  BusinessGroupConfigV1 c{{1,99,7,11},{},{5,{}},{7,99,99,11,5},95,12,32};
  c.active_slots=2;
  Fixture f;
  std::array<CounterRoutesV1::Route,2> routes;
  for (U i=0;i<=U(shared);++i) {
    auto b=Fixture::binding();
    b.scope.feed_partition+=i;
    b.scope.partition_key+=i;
    routes[i]={b,4,0};
    auto p=route_partition(b,i,shared ? 1 : 2);
    p.limit=8;
    c.partitions.push_back(p);
  }
  const MemoryBusinessGroupV1::Replay::Funding funds{c.group,10,routes[0].binding.reference.currency,90000,100,2};
  auto group=CounterRoutesV1::start(c,{c.group,20241128,1,90},{2,1ULL<<27,18,100},
      {&funds,1},root,{routes.data(),c.partitions.size()},1);
  assert(group);
  auto* a=group->attach<FixProtocol>(0);
  auto* b=shared ? group->attach<FixProtocol>(1) : a;
  assert(a && b && f.start(*a,routes[0].binding,7,11,10000,true));
  if (shared) assert(f.start(*b,routes[1].binding,7,11,11000,true));
  Ticket one{},two{};
  gtrader::runtime::HotPathIoScopeV1 hot;
  assert(f.depth(*a,{11,1,103,104},105,105,one)==Step::Reserved);
  assert(a->submit(one,first,106)==Step::Submitted);
  const auto ack=FixRouteFixture::report(a->protocol(),first.view(),1,0,0);
  assert(a->order(11,{ack.view()},107)==Outcome::Applied);
  const Id alias("Replacement");
  assert(a->amend({one,701,1,3,99,alias},108)==Result::Requested);
  assert(f.depth(*b,{11,shared ? 1U : 2U,109,110},111,111,two)==Step::Reserved);
  const auto tip=group->owner().published(7);
  const auto before=std::string(b->protocol().outbound());
  assert(a->submit(one,next,112)==Step::Replay);
  assert(b->submit(two,first,113)==Step::Refused);
  assert(b->submit(two,alias,114)==Step::Refused);
  assert(group->owner().published(7)==tip && b->protocol().outbound()==before);
  assert(b->submit(two,next,115)==Step::Submitted);
  const fix::View wire(b->protocol().outbound());
  assert(wire.valid() && wire.get(11)==next.view() && wire.get(34)==(shared ? "4" : "6"));
  const auto reply=FixRouteFixture::report(b->protocol(),next.view(),2,0,0);
  assert(b->order(11,{reply.view()},116)==Outcome::Applied);
  const auto live=b->working(two);
  assert(live && live->reference==next);
  if (!shared) return;
  // A conflicting status must still bar that ExecID from a sibling fill.
  const auto pending=[&](Text exec,U now) {
    auto p=pending_frame(a->protocol().expected_inbound(),first.view(),alias.view(),exec,false);
    return a->amend_report(11,{p.view()},now);
  };
  assert(pending("P1",117)==Result::Pending);
  assert(pending("P2",118)==Result::Frozen);
  const auto fill=FixRouteFixture::report(b->protocol(),next.view(),2,1,0,1,"T1");
  assert(b->trade(11,{fill.view()},119)==Outcome::Applied);
  const auto through=group->owner().published(7);
  const auto conflict=FixRouteFixture::report(b->protocol(),next.view(),2,2,0,1,"P2");
  assert(b->trade(11,{conflict.view()},120)==Outcome::Frozen);
  assert(group->owner().published(7)==through && group->owner().exposure(10)->filled==1);
}

// The writer can fail after a successful admission check. The old order
// remains in the market. A failed change must not claim a FIX sequence.
void lost_change(const Path& root,U normalized) {
  struct Sink final:ICounterEvidenceV1 {
    U changes{};
    bool append(const CounterEventV1& e,const CounterViewV1&,U) noexcept override {
      if (e.action!=CounterActionV1::Amend) return true;
      ++changes;
      return false;
    }
  };
  auto sink=std::make_shared<Sink>();
  Lane lane(root,true,sink,{},normalized);
  auto& g=*lane.g;
  const auto previous=std::string(g.protocol().outbound());
  const auto before=g.working(lane.a);
  const auto tip=g.owner().published(lane.a.segment);
  const auto room=g.remaining_history().amendments;
  gtrader::runtime::HotPathIoScopeV1 hot;
  auto bad=lane.change();
  bad.reference=Id("bad\x01ref");
  assert(g.amend(bad,++lane.now)==Result::Refused && !sink->changes);
  assert(lane.request()==Result::Frozen);
  assert(sink->changes==1 && lane.routes->evidence_lost());
  assert(g.stage()==Stage::Ready && g.protocol().outbound()==previous);
  assert(g.owner().published(lane.a.segment)==tip);
  assert(g.working(lane.a)==before && g.remaining_history().amendments==room);
  assert(lane.request()==Result::Refused && sink->changes==1);
  lane.exposure(1);
  assert(lane.fixture.fill(g,2,124,1,++lane.now)==Outcome::Applied);
  lane.exposure(2);
  assert(g.cancel(lane.a,801,++lane.now)==Step::CancelRequested);
  const fix::View cancel(g.protocol().outbound());
  assert(cancel.valid() && cancel.get(35)=="F" && cancel.get(34)=="6" &&
         cancel.get(41)=="000001" && cancel.get(37)=="000001");
}

// Independent answers retain the versions that were active at each fill,
// even though the final order snapshot uses only the last accepted version.
void reconcile(const CounterAuditFixtureV1& archive,const gtrader::runtime::ReplaySealV1& seal,
               const Binding& b,U published) {
  using Cut=CounterCutV1;
  const Cut::Window window{archive.manifest.scope,7,0,1,11,71,published,8001,22};
  const Cut::Anchor pin{b,window,seal,512,{21,22,23,24}};
  const Id a("000001"),next("R1"),other("000002");
  std::array<Row,2> orders{
    Order{next,a,0,Side::Buy,Offset::Open,State::Cancelled,99,3,2},
    Order{other,other,0,Side::Buy,Offset::Open,State::Working,100,4,0}};
  std::array<Row,2> trades{
    Trade{a,a,Id("000123"),0,Side::Buy,Offset::Open,99,1,Trade::Terms{4,1,100}},
    Trade{next,a,Id("T2"),0,Side::Buy,Offset::Open,99,1,Trade::Terms{3,2,99}}};
  Position long_position{};
  long_position.lots=2;
  Funds available{};
  available.currency=Id("USD");
  available.available=90000-8*(100+2);
  const std::array<Row,1> positions{long_position},cash{available};
  std::array<Cut::Answer,4> answers{{
    {b,window,{{Query::Order,71,21},true,0},2,true,orders},
    {b,window,{{Query::Trade,71,22},true,0},2,true,trades},
    {b,window,{{Query::Position,71,23},true,0},1,true,positions},
    {b,window,{{Query::Funds,71,24},true,0},1,true,cash}}};
  const auto read=[&]{return Cut::compare(pin,archive.path,answers);};
  auto result=read();
  if (result.status!=Cut::Status::Matched)
    std::fprintf(stderr,"amended order cut mismatch %.*s at %llu\n",
                 int(result.first.field.size()),result.first.field.data(),
                 (unsigned long long)result.first.ordinal);
  assert(result.status==Cut::Status::Matched);
  std::get<Trade>(trades[0]).terms->limit=99;
  assert(read().first.field=="trade.terms");
  std::get<Trade>(trades[0]).terms->limit=100;
  std::get<Order>(orders[0]).reference=a;
  assert(read().first.field=="order.reference");
}

void decimal_alias_ownership(const Path& root) {
  Lane lane(root,true,{}, {8,40});
  auto& gateway=*lane.g;
  const Amend first{lane.a,701,1,3,99,Id("000003")};
  assert(gateway.amend(first,++lane.now)==Result::Requested);
  const auto sent=std::string(gateway.protocol().outbound());
  const auto room=gateway.remaining_history().amendments;
  assert(gateway.amend(first,++lane.now)==Result::Replay);
  assert(gateway.amend({lane.b,702,1,3,99,Id("000003")},++lane.now)==Result::Refused);
  assert(gateway.remaining_history().amendments==room && gateway.protocol().outbound()==sent);
  // The same numeric suffix with a different width is a distinct native ID.
  assert(gateway.amend({lane.b,702,1,3,99,Id("3")},++lane.now)==Result::Requested);
  const fix::View next(gateway.protocol().outbound());
  assert(next.valid() && next.get(11)=="3" && next.get(41)=="000002" &&
         gateway.remaining_history().amendments+1==room);
  lane.exposure(1);
}

void alias_ownership(const Path& root) {
  Lane lane(root,true,{}, {8,40});
  auto& g=*lane.g;
  const auto idle=[&] {
    const auto terms=g.working(lane.a);
    const auto budget=g.remaining_history();
    const auto output=std::string(g.protocol().outbound());
    const auto next=g.protocol().expected_inbound();
    g.warm_amend_writer();
    g.warm_amend_writer();
    assert(g.working(lane.a)==terms && g.remaining_history().amendments==budget.amendments &&
           g.remaining_history().fix_statuses==budget.fix_statuses &&
           g.protocol().outbound()==output && g.protocol().expected_inbound()==next);
  };
  const auto change_other=[&](Text ref) {
    return g.amend({lane.b,702,1,3,99,Id(ref)},++lane.now);
  };
  const auto blocked=[&](Text ref) {
    const auto before=std::string(g.protocol().outbound());
    const auto room=g.remaining_history().amendments;
    return change_other(ref)==Result::Refused && g.protocol().outbound()==before &&
           g.remaining_history().amendments==room && g.stage()==Stage::Ready;
  };
  assert(blocked("000001"));
  idle();
  assert(lane.request()==Result::Requested);
  idle();
  assert(blocked("R1"));
  assert(lane.ack()==Result::Accepted);
  idle();
  assert(blocked("000001") && blocked("R1"));
  lane.reject_second_change();
  assert(blocked("R2"));
  assert(change_other("R3")==Result::Requested);
  const fix::View sent(g.protocol().outbound());
  // Logon, instrument query, subscription, two original orders and three changes.
  assert(sent.valid() && sent.get(35)=="G" && sent.get(34)=="8" &&
         sent.get(11)=="R3" && sent.get(41)=="000002" && sent.get(37)=="000002");
  lane.exposure(1);
}

void lifecycle(const Path& root,U normalized) {
  CounterAuditFixtureV1 archive({1,99,7,11},root);
  Lane lane(root,true,archive.journal,{},normalized);
  auto& g=*lane.g;
  {
    gtrader::runtime::HotPathIoScopeV1 hot;
    // A new reference cannot steal a working order's identity.
    auto conflict=lane.change();
    conflict.reference=Id("000002");
    assert(g.amend(conflict,++lane.now)==Result::Refused);
    assert(lane.request()==Result::Requested);
    const auto sent=std::string(g.protocol().outbound());
    fix::View v(sent);
    assert(v.valid() && v.get(35)=="G" && v.get(11)=="R1" && v.get(41)=="000001" &&
           v.get(37)=="000001" && v.get(44)=="24.75" && v.get(38)=="3");
    assert(lane.request()==Result::Replay);
    assert(g.cancel(lane.a,801,++lane.now)==Step::Refused);
    assert(g.amend({lane.b,702,1,3,99,Id("R1")},++lane.now)==Result::Refused);
    assert(g.protocol().outbound()==sent);
    assert(lane.pending("Pending")==Result::Pending);
    auto original=g.working(lane.a);
    assert(original && original->reference==Id("000001") && original->revision==1 &&
           original->pending==701 && original->lots==4 && original->limit_ticks==100);
    assert(lane.ack()==Result::Accepted);
    auto live=g.working(lane.a);
    assert(live && live->reference==Id("R1") && live->revision==2 && !live->pending &&
           live->lots==3 && live->filled==1 && live->limit_ticks==99);
    assert(lane.fixture.fill(g,1,123,1,++lane.now)==Outcome::Duplicate);
    lane.exposure(1);
    assert(lane.trade("R1","T2")==Outcome::Applied);
    lane.exposure(2);
    assert(g.amend({lane.a,703,2,3,98,Id("R2")},++lane.now)==Result::Requested);
    auto rejected=FixRouteFixture::inbound("9",lane.seq(),{{1,"A"},{37,"000001"},
        {11,"R2"},{41,"R1"},{39,"1"},{434,"2"},{102,"2"}});
    assert(g.amend_report(lane.connection,{rejected.view()},++lane.now)==Result::Rejected);
    live->filled=2;
    assert(g.working(lane.a)==live);
    if (normalized) {
      // A full business request index cannot leave an extra counter record.
      const auto tip=g.owner().published(lane.a.segment);
      const auto previous=std::string(g.protocol().outbound());
      assert(g.amend({lane.a,704,2,3,98,Id("R3")},++lane.now)==Result::Refused);
      assert(g.owner().published(lane.a.segment)==tip && g.protocol().outbound()==previous);
    }
    assert(g.cancel(lane.a,801,++lane.now)==Step::CancelRequested);
    fix::View cancel(g.protocol().outbound());
    assert(cancel.get(35)=="F" && cancel.get(11)=="C801" && cancel.get(41)=="R1" &&
           cancel.get(37)=="000001" && cancel.get(38)=="3");
    auto done=FixRouteFixture::inbound("8",lane.seq(),{{1,"A"},{37,"000001"},{11,"C801"},
        {41,"R1"},{17,"Cancelled"},{150,"4"},{39,"4"},{55,"ESZ4"},{167,"FUT"},
        {207,"XCME"},{54,"1"},{77,"O"},{38,"3"},{40,"2"},{44,"24.75"},{59,"0"},
        {15,"USD"},{75,"20241128"},{14,"2"},{151,"0"},{6,"24.75"}});
    assert(g.order(lane.connection,{done.view()},++lane.now)==Outcome::Applied);
    assert(g.stage()==Stage::Ready);
    lane.exposure(2);
  }
  const auto seal=archive.verify(g.owner(),{&lane.config,1},{&lane.route,1},{&lane.funds,1},2);
  // Two requests and two definitive replies add four business records.
  reconcile(archive,seal,lane.route.binding,normalized ? 16 : 12);
  lane.exposure(2);
}

// Preserve headroom for ordinary reports and protective cancels even when
// the shared FIX status budget (distinct from amendment history) runs low.
void shared_statuses(const Path& root) {
  BusinessGroupConfigV1 c{{1,99,7,11},{},{5,{}},{7,99,99,11,5},95,12,32};
  c.active_slots=2;
  std::array<CounterRoutesV1::Route,2> routes;
  std::array<Fixture,2> fixtures;
  std::array<Fixture::Bridge*,2> adapters{};
  std::array<Ticket,2> tickets{};
  for (U i=0;i<2;++i) {
    auto b=Fixture::binding();
    b.scope.feed_partition+=i;
    b.scope.partition_key+=i;
    routes[i]={b,4,0};
    routes[i].history={3,4};
    auto p=route_partition(b,i,1);
    p.limit=8;
    c.partitions.push_back(p);
  }
  const MemoryBusinessGroupV1::Replay::Funding funds{c.group,10,routes[0].binding.reference.currency,90000,100,2};
  const auto start=[&] {
    return CounterRoutesV1::start(c,{c.group,20241128,1,90},{2,1ULL<<27,18,100},
        {&funds,1},root/"shared",routes,1);
  };
  routes[0].history.fix_statuses=SIZE_MAX/8;
  assert(!start());
  routes[0].history.fix_statuses=3;
  assert(!start()); // must fit A, 0, 6 and 4 for every order
  routes[0].history.fix_statuses=4;
  auto group=start();
  assert(group);
  U now=100;
  for (U i=0;i<2;++i) {
    auto& f=fixtures[i];
    adapters[i]=group->attach<FixProtocol>(i);
    assert(adapters[i] && f.start(*adapters[i],routes[i].binding,7,11,10000+1000*i,true));
    auto& g=*adapters[i];
    now+=3;
    assert(f.depth(g,{11,1,now-2,now-1},now,now,tickets[i])==Step::Reserved);
    assert(f.submit(g,tickets[i],i+1,++now)==Step::Submitted);
    const auto ref=f.reference(i+1);
    auto pending=FixRouteFixture::inbound("8",g.protocol().expected_inbound(),{{1,"A"},
        {37,"NONE"},{11,ref.view()},{17,i?"P2":"P1"},{150,"A"},{39,"A"},{55,"ESZ4"},
        {167,"FUT"},{207,"XCME"},{54,"1"},{77,"O"},{38,"4"},{40,"2"},{44,"25"},
        {59,"0"},{15,"USD"},{75,"20241128"},{14,"0"},{151,"4"},{6,"0"}});
    assert(g.order(11,{pending.view()},++now)==Outcome::Pending);
    assert(f.accept(g,i+1,++now)==Outcome::Applied);
    assert(g.remaining_history().fix_statuses==2);
    assert(g.amend({tickets[i],701+i,1,3,99,Id("R")},++now)==Result::Refused);
    assert(g.cancel(tickets[i],801+i,++now)==Step::CancelRequested);
  }
  for (U i=2;i-->0;) {
    auto& f=fixtures[i];
    auto& g=*adapters[i];
    const auto ref=f.reference(i+1);
    auto pending=FixRouteFixture::inbound("8",g.protocol().expected_inbound(),{{1,"A"},
        {37,ref.view()},{11,i?"C802":"C801"},{41,ref.view()},{17,i?"Q2":"Q1"},{150,"6"},
        {39,"6"},{55,"ESZ4"},{167,"FUT"},{207,"XCME"},{54,"1"},{77,"O"},{38,"4"},
        {40,"2"},{44,"25"},{59,"0"},{15,"USD"},{75,"20241128"},{14,"0"},{151,"4"},{6,"0"}});
    assert(g.order(11,{pending.view()},++now)==Outcome::Pending);
    assert(f.cancelled(g,i+1,801+i,0,++now)==Outcome::Applied);
    assert(!g.remaining_history().fix_statuses);
    assert(f.cancelled(g,i+1,801+i,0,++now)==Outcome::Duplicate);
    assert(g.stage()==Stage::Ready);
  }
  assert(group->owner().exposure(10)->held==8);
}

// A conflicting pending report must not spend the slot reserved for the
// final result. Preserve the isolation evidence and the original fill.
void pending_conflict(const Path& root) {
  assert(std::filesystem::create_directory(root));
  CounterAuditFixtureV1 archive({1,99,7,11},root);
  Lane lane(root,true,archive.journal,{20,10});
  auto& g=*lane.g;
  assert(lane.request()==Result::Requested);
  assert(lane.pending("P1")==Result::Pending);
  const auto left=g.remaining_history().fix_statuses;
  assert(left==7);
  const auto rows=archive.journal->cut().attempted;
  assert(lane.pending("P1")==Result::Replay);
  assert(g.remaining_history().fix_statuses==left && archive.journal->cut().attempted==rows);
  assert(lane.pending("P2")==Result::Frozen);
  assert(g.stage()==Stage::Frozen && archive.journal->cut().attempted==rows+1);
  lane.exposure(1);
  const auto seal=archive.verify(g.owner(),{&lane.config,1},{&lane.route,1},{&lane.funds,1},1,true);
  using Source=gtrader::runtime::ReplaySourceV1<CounterEventV1,CounterViewV1>;
  const auto input=Source::load(archive.path,seal,CounterCodecV1{});
  assert(input && input->records().size()==rows+1);
  const auto& last=input->records().back().input;
  assert(last.action==CounterActionV1::Isolated && last.origin==CounterOriginV1::Push &&
         last.request==701 && last.execution==Id("P2"));
  assert(g.remaining_history().fix_statuses==left);
}

void status_budget(const Path& root) {
  {
    Lane lane(root/"budget",true,{}, {20,8});
    assert(lane.g->remaining_history().amendments==20);
    assert(lane.g->remaining_history().fix_statuses==6);
    const auto before=std::string(lane.g->protocol().outbound());
    assert(lane.request()==Result::Refused && lane.g->protocol().outbound()==before);
    assert(lane.g->cancel(lane.a,801,++lane.now)==Step::CancelRequested);
    assert(lane.fixture.cancelled(*lane.g,1,801,1,++lane.now)==Outcome::Applied);
    assert(lane.g->remaining_history().fix_statuses==5);
    assert(lane.fixture.fill(*lane.g,2,901,4,++lane.now)==Outcome::Applied);
    lane.exposure(5);
  }
  {
    Lane lane(root/"inflight",true,{}, {20,10});
    assert(lane.request()==Result::Requested);
    const Amend second{lane.b,702,1,3,99,Id("R2")};
    const auto before=std::string(lane.g->protocol().outbound());
    assert(lane.g->amend(second,++lane.now)==Result::Refused && lane.g->protocol().outbound()==before);
    assert(lane.ack()==Result::Accepted);
    assert(lane.g->amend(second,++lane.now)==Result::Refused);
    assert(lane.g->cancel(lane.b,802,++lane.now)==Step::CancelRequested);
    assert(lane.fixture.cancelled(*lane.g,2,802,0,++lane.now)==Outcome::Applied);
  }
  {
    Lane lane(root/"expanded",true,{}, {1,40});
    assert(lane.request()==Result::Requested && lane.ack()==Result::Accepted);
    const auto left=lane.g->remaining_history();
    assert(!left.amendments && left.fix_statuses==37);
    assert(lane.g->amend({lane.b,702,1,3,99,Id("R2")},++lane.now)==Result::Refused);
  }
}

void original_fill(const Path& root) {
  Lane lane(root);
  auto& g=*lane.g;
  assert(lane.request()==Result::Requested && lane.ack()==Result::Accepted);
  const auto live=g.working(lane.a);
  assert(live && live->reference==Id("R1") && live->limit_ticks==99 && live->lots==3);
  constexpr U fill=10002; // Two initial acknowledgements precede this fill.
  const auto& p=lane.config.partitions.front();
  const auto& s=p.scope;
  gtrader::execution::ExecutionCorrectionV2 change{911,s.tenant_id,s.venue_id,
      p.correction_producer,p.correction_epoch,1,911,fill,
      {s.tenant_id,s.venue_id,s.venue_session_id,fill},0,1,gtrader::execution::CorrectionKindV2::Replace,
      {s.tenant_id,p.correction_producer,s.partition_key,p.correction_epoch,911},
      {s.tenant_id,s.producer_id,s.partition_key,s.epoch,fill},
      gtrader::contracts::ReplacementTradeV2{s.account_id,s.instrument_id,Side::Buy,lane.a.order,1,1,101}};
  assert(g.correct(lane.a,"000123",change,++lane.now)==Step::Refused);
  change.replacement->price_ticks=100;
  assert(g.correct(lane.a,"000123",change,++lane.now)==Step::Corrected);
  assert(g.correct(lane.a,"000123",change,++lane.now)==Step::Replay);
  assert(lane.fixture.fill(g,1,123,1,++lane.now)==Outcome::Duplicate);
  assert(g.working(lane.a)==live && g.stage()==Stage::Ready);
  lane.exposure(1);
}

void isolation(const Path& root) {
  {
    Lane disabled(root/"disabled",false);
    auto before=std::string(disabled.g->protocol().outbound());
    assert(disabled.request()==Result::Refused && disabled.g->protocol().outbound()==before);
  }
  const auto invalid=[&](Text dir,auto attempt) {
    Lane lane(root/dir);
    assert(lane.request()==Result::Requested);
    attempt(lane);
    assert(lane.g->stage()==Stage::Frozen && lane.g->cancel(lane.b,802,++lane.now)==Step::Refused);
    lane.exposure(1);
  };
  invalid("previous",[](Lane& l){assert(l.ack("000002")==Result::Frozen);});
  invalid("system",[](Lane& l){assert(l.ack("000001","000002")==Result::Frozen);});
  invalid("exec",[](Lane& l){assert(l.ack("000001","000001","000123")==Result::Frozen);});
  invalid("side",[](Lane& l){assert(l.ack("000001","000001","R","2")==Result::Frozen);});
  invalid("price",[](Lane& l){assert(l.ack("000001","000001","R","1","25")==Result::Frozen);});
  invalid("lost-fill",[](Lane& l){
    auto rejected=FixRouteFixture::inbound("9",l.seq(),{{1,"A"},{37,"000001"},
        {11,"R1"},{41,"000001"},{39,"0"},{434,"2"},{102,"2"}});
    assert(l.g->amend_report(l.connection,{rejected.view()},++l.now)==Result::Frozen);
  });
  invalid("stale",[](Lane& l){
    assert(l.ack()==Result::Accepted && l.trade("000001","T2")==Outcome::Frozen);
  });
  invalid("limit",[](Lane& l){
    assert(l.ack()==Result::Accepted && l.trade("R1","T2","25")==Outcome::Frozen);
  });
}
}

int main() {
  char root[]="/tmp/fix-amend-route-XXXXXX";
  assert(mkdtemp(root));
  submission_ids(Path(root)/"single",false,Id("000001"),Id("1"));
  const std::string prefix(49,'x');
  submission_ids(Path(root)/"siblings",true,Id(prefix+"A"),Id(prefix+"B"));
  decimal_alias_ownership(Path(root)/"decimal-aliases");
  alias_ownership(Path(root)/"aliases");
  lost_change(Path(root)/"lost-change",0);
  lost_change(Path(root)/"lost-change-normalized",3);
  original_fill(Path(root)/"original-fill");
  lifecycle(root,0);
  const auto normalized=Path(root)/"normalized";
  assert(std::filesystem::create_directory(normalized));
  lifecycle(normalized,2);
  shared_statuses(root);
  pending_conflict(Path(root)/"pending-conflict");
  status_budget(root);
  isolation(root);
  std::filesystem::remove_all(root);
}
