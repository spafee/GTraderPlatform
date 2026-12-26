#ifdef NDEBUG
#undef NDEBUG
#endif
#include "counter_routes_fixture_v1.hpp"
#include "counter_audit_fixture_v1.hpp"
#include <cassert>
#include <cstdlib>

namespace {
using namespace gtrader;
using namespace execution_projection;
using namespace execution_projection::counter;
using Step=BusinessStepV1;
using R=AmendResult;
using F=IbkrFixture;
using Route=RouteFixtureV1<F>;
using Path=std::filesystem::path;

struct Session {
  Route f;
  Binding binding=F::binding();
  BusinessGroupConfigV1 cfg{{1,99,7,11},{route_partition(binding,0,1)},{5,{}},{7,99,99,11,5},95,12,32};
  MemoryBusinessGroupV1::Replay::Funding funding{cfg.group,10,binding.reference.currency,90000,100,2};
  CounterRoutesV1::Route route{binding,4,4};
  CounterAuditFixtureV1 evidence;
  std::unique_ptr<CounterRoutesV1> group;
  Route::Bridge* g;
  Ticket t;
  Amend a{};
  U now{107};
  static Path prepare(const Path& path) {
    assert(std::filesystem::create_directories(path));
    return path;
  }
  Session(const Path& path,bool grant=true):evidence(cfg.group,prepare(path)) {
    cfg.active_slots=1;
    cfg.memory_budget_bytes=1ULL<<23;
    group=CounterRoutesV1::start(cfg,{cfg.group,20241128,1,90},{2,1ULL<<27,18,8},
        {&funding,1},path/"primary",{&route,1},1,evidence.journal);
    assert(group);
    g=group->attach<IbkrProtocol>(0);
    assert(g && f.start(*g,binding,7,11,701,grant));
    assert(f.depth(*g,{11,1,103,104},105,105,t)==Step::Reserved);
    assert(f.submit(*g,t,1,106)==Step::Submitted && f.received(*g,1));
    a={t,901,1,3,98,Id("000001")};
    assert(!g->working(t) && g->amend(a,106)==R::Refused);
    assert(f.accept(*g,1,107)==Outcome::Applied);
  }
  R request() { return g->amend(a,++now); }
  IbkrProtocol::NativeAmend ack(U filled) const {
    const auto& p=g->protocol().amendment;
    return {a.id,{p,Id("Submitted"),filled,p.total-filled,1,0}};
  }
  void check(U fills,bool unresolved=false) {
    assert(!group->evidence_lost());
    evidence.verify(g->owner(),{&cfg,1},{&route,1},{&funding,1},fills,unresolved);
  }
};

void lifecycle(const Path& path) {
  Session s(path);
  auto& g=*s.g;
  IAmendGateway& api=g;
  auto& a=s.a;
  auto& now=s.now;
  const auto ref=a.reference;
  const auto t=s.t;
  for (auto bad:{Amend{t,0,1,3,99,ref},Amend{t,901,2,3,99,ref},Amend{t,901,1,5,99,ref},
                 Amend{t,901,1,3,101,ref},Amend{t,901,1,4,100,ref},Amend{t,901,1,3,99,Id("2")},
                 Amend{{t.segment,t.order,t.issuer+1},901,1,3,99,ref}})
    assert(api.amend(bad,++now)==R::Refused);
  assert(!g.protocol().amendment.order_id && g.owner().exposure(10)->held==4);
  assert(api.amend(a,++now)==R::Requested);
  assert(g.protocol().amendment.order_id==1 && !g.protocol().action.order_id);
  assert((api.working(t)==WorkingTerms{ref,1,4,0,901,100,false}));
  assert(api.amend(a,++now)==R::Replay);
  auto other=a;
  other.lots=2;
  assert(api.amend(other,++now)==R::Refused);
  ++other.id;
  assert(api.amend(other,++now)==R::Refused);
  assert(g.cancel(t,990,++now)==Step::Refused);
  auto pending=F::order("000001","1",State::Pending,0);
  assert(g.amend_report(11,{901,pending},++now)==R::Pending);
  assert(g.amend_report(11,{901,pending},++now)==R::Replay);
  // A genuine old-price execution crosses the modification. It cannot
  // inherit the lower price of the subsequent version.
  assert(s.f.fill(g,1,101,1,++now)==Outcome::Applied);
  auto accepted=s.ack(1);
  assert(g.amend_report(11,accepted,++now)==R::Accepted);
  assert((api.working(t)==WorkingTerms{ref,2,3,1,0,98,false}));
  assert(g.amend_report(11,accepted,++now)==R::Replay);
  assert(s.f.fill(g,1,101,1,++now)==Outcome::Duplicate);
  assert(g.owner().exposure(10)->held==3 && g.owner().exposure(10)->filled==1);
  assert(api.amend(other,++now)==R::Refused); // stale revision
  a={t,902,2,1,98,ref};
  assert(s.request()==R::Refused); // cannot reduce to the matched quantity
  a.lots=4;
  assert(s.request()==R::Requested);
  assert(g.amend_report(11,{902,accepted.order,105},++now)==R::Rejected);
  assert(g.amend_report(11,{902,accepted.order,105},++now)==R::Replay);
  assert((api.working(t)==WorkingTerms{ref,2,3,1,0,98,false}));
  assert(s.request()==R::Replay);
  a={t,903,2,4,99,ref};
  assert(s.request()==R::Requested);
  auto final=s.ack(1);
  assert(g.amend_report(11,final,++now)==R::Accepted);
  assert(g.amend_report(11,accepted,++now)==R::Replay);
  assert((api.working(t)==WorkingTerms{ref,3,4,1,0,99,false}));
  assert(g.cancel(t,903,++now)==Step::Refused);
  assert(g.cancel(t,990,++now)==Step::CancelRequested);
  assert(g.protocol().action.order_id==1);
  final.order.status=Id("Cancelled");
  assert(g.order(11,final.order,++now)==Outcome::Applied);
  assert(g.amend({t,904,3,3,99,ref},++now)==R::Refused);
  s.check(1);
}

void reduced(const Path& path) {
  Session s(path);
  auto& g=*s.g;
  assert(s.request()==R::Requested && g.amend_report(11,s.ack(0),++s.now)==R::Accepted);
  auto fill=F::trade("000001","1","000101",3);
  fill.price=24.50;
  assert(g.trade(11,fill,++s.now)==Outcome::Applied);
  assert(g.positions().position(Direction::Long).pending_open==1);
  assert(g.cancel(s.t,999,++s.now)==Step::Refused);
  assert(g.amend({s.t,902,2,4,100,s.a.reference},++s.now)==R::Refused);
  assert(!g.confirm(s.t,{702,3,2,true,true}));
  assert(g.confirm(s.t,{702,3,3,true,true}));
  assert(g.positions().position(Direction::Long).pending_open==0);
  assert(g.owner().exposure(10)->held==1);
  s.check(1);
}

void correction(const Path& path) {
  Session s(path);
  auto& g=*s.g;
  assert(s.request()==R::Requested && g.amend_report(11,s.ack(0),++s.now)==R::Accepted);
  auto fill=F::trade("000001","1","000101",2);
  fill.price=24.50;
  assert(g.trade(11,fill,++s.now)==Outcome::Applied);
  execution::ExecutionCorrectionV2 change{911,1,7,501,601,1,911,702,
      {1,7,31,702},0,1,execution::CorrectionKindV2::Replace,
      {1,501,7,601,911},{1,90,7,42,702},contracts::ReplacementTradeV2{10,99,Side::Buy,902,1,3,99}};
  assert(g.correct(s.t,"000101",change,++s.now)==Step::Refused);
  change.replacement->price_ticks=98;
  assert(g.correct(s.t,"000101",change,++s.now)==Step::Corrected);
  assert(g.correct(s.t,"000101",change,++s.now)==Step::Replay);
  assert(g.confirm(s.t,{911,3,3,true,true}));
  assert(g.owner().exposure(10)->held==1 && g.positions().position(Direction::Long).pending_open==0);
  s.check(1);
}

void budget(const Path& path) {
  Session s(path);
  auto& g=*s.g;
  for (U i=1;i<=4;++i) {
    s.a.revision=i;
    s.a.id=900+i;
    s.a.limit_ticks=i%2 ? 98 : 99;
    assert(s.request()==R::Requested);
    assert(g.amend_report(11,s.ack(0),++s.now)==R::Accepted);
  }
  assert(s.request()==R::Replay);
  s.a={s.t,905,5,2,97,s.a.reference};
  assert(s.request()==R::Refused && g.working(s.t)->revision==5);
  assert(g.cancel(s.t,999,++s.now)==Step::CancelRequested);
}

void shared_ids() {
  CounterSessionIdsV1 ids(6,true);
  assert(ids.cancelling(8,17) && ids.enable_changes() && ids.cancelled(8));
  assert(ids.changed({{7,18,3},9,1,3,98,Id("NEW")},true));
  assert(!ids.available(Id("NEW")) && !ids.cancelling(9,17));
  assert(ids.status(Id("E1"),18) && !ids.status(Id("E1"),17));
  Report r{};
  r.ticket.order=17; r.execution=Id("E1");
  assert(!ids.report(r));
  r.execution=Id("E2");
  assert(ids.report(r) && !ids.status(Id("E2"),18));
  assert(ids.new_system(Id("2001"),18) && !ids.new_system(Id("2001"),17));
  r.system=Id("2001");
  assert(!ids.report(r));
}

void uncertainty(const Path& path,bool resolve) {
  Session s(path);
  auto& g=*s.g;
  assert(s.request()==R::Requested);
  assert(g.amend_unknown(s.t,902,++s.now)==R::Refused);
  assert(g.amend_unknown(s.t,901,++s.now)==R::Unknown);
  assert(g.amend_unknown(s.t,901,++s.now)==R::Replay);
  assert(g.stage()==Stage::Restricted && g.working(s.t)->unknown && s.request()==R::Replay);
  assert(g.cancel(s.t,999,++s.now)==Step::Refused);
  assert(s.f.fill(g,1,101,1,++s.now)==Outcome::Applied);
  if (resolve) {
    assert(g.amend_report(11,s.ack(1),++s.now)==R::Accepted);
    assert(!g.working(s.t)->unknown && !g.working(s.t)->pending && g.stage()==Stage::Restricted);
  }
  s.check(1,!resolve);
}

void conflicts(const Path& path) {
  for (int choice=0;choice!=8;++choice) {
    Session s(path/std::to_string(choice));
    auto& g=*s.g;
    assert(s.request()==R::Requested);
    auto ack=s.ack(0);
    if (choice==0) ++ack.id;
    if (choice==1) ++ack.order.perm_id;
    if (choice==2) ack.order.terms.limit=25;
    if (choice==3) ack=s.ack(1);
    if (choice==4) ack.order.terms.account=Id("DU2");
    if (choice==5) {
      assert(g.amend_report(11,ack,++s.now)==R::Accepted);
      ack={901,F::order("000001","1",State::Working,0),105};
    }
    if (choice==6) {
      assert(g.amend_report(11,ack,++s.now)==R::Accepted);
      assert(s.f.fill(g,1,101,1,++s.now)==Outcome::Frozen);
    } else assert(g.amend_report(choice==7 ? 12 : 11,ack,++s.now)==R::Frozen);
    assert(g.stage()==Stage::Frozen && g.owner().exposure(10)->held==4);
    s.check(0,true);
  }
}
}
int main() {
  char tmp[]="/tmp/amend-test-XXXXXX";
  assert(mkdtemp(tmp));
  Path dir(tmp);
  { Session s(dir/"disabled",false); assert(s.request()==R::Refused); }
  shared_ids();
  lifecycle(dir/"lifecycle");
  budget(dir/"budget");
  correction(dir/"correction");
  reduced(dir/"reduced");
  uncertainty(dir/"lost",false);
  uncertainty(dir/"late",true);
  conflicts(dir/"conflicts");
  std::filesystem::remove_all(dir);
}
