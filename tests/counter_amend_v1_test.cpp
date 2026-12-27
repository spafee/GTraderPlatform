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

// A protocol offering only immediate encoding cannot honor the owner's
// admission boundary. It remains usable without an amendment mandate.
void legacy_adapter() {
  struct Legacy:IbkrProtocol {
  private:
    using IbkrProtocol::amend_if;
  };
  struct Sink final:IReportSink {
    bool apply(const Report&) override {return false;}
  } sink;
  const auto binding=F::binding();
  OfflineGatewayV1<Legacy> g(binding,sink,1,4,4);
  assert(g.connect(11) && g.login(11,F::login()));
  assert(!g.activate({binding.scope,7,11,701,true,true}));
  assert(g.activate({binding.scope,7,11,701,true,false}));
}

struct Session {
  Route f;
  Binding binding=F::binding();
  BusinessGroupConfigV1 cfg{{1,99,7,11},{route_partition(binding,0,1)},{5,{}},{7,99,99,11,5},95,12,32};
  MemoryBusinessGroupV1::Replay::Funding funding{cfg.group,10,binding.reference.currency,90000,100,2};
  CounterRoutesV1::Route route{binding,4,4};
  CounterAuditFixtureV1 evidence;
  std::unique_ptr<CounterRoutesV1> group;
  CounterRoutesV1::Lease lease;
  Route::Bridge* g;
  Ticket t;
  Amend a{};
  U now{107};
  static Path prepare(const Path& path) {
    assert(std::filesystem::create_directories(path));
    return path;
  }
  Session(const Path& path,bool grant=true,std::size_t changes=0,
          std::shared_ptr<ICounterEvidenceV1> sink={},U slots=1):evidence(cfg.group,prepare(path)) {
    route.history.amendments=changes;
    cfg.active_slots=slots;
    cfg.partitions.front().limit=cfg.partitions.front().strategy.lots*slots;
    cfg.memory_budget_bytes=1ULL<<23;
    group=CounterRoutesV1::start(cfg,{cfg.group,20241128,1,90},{2,1ULL<<27,18,8},
        {&funding,1},path/"primary",{&route,1},2,sink ? sink : evidence.journal);
    assert(group);
    g=group->borrow<IbkrProtocol>(lease,0);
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

// The independent receiver tracks original business quantities. A native
// reduction changes neither its old ledger nor the immutable receipt. Cash
// is released only when BOTH that cut and the scoped final order agree.
enum class RetirementCase { Normal,Retry,Receipt,Retire,Writer };
void settled_reduction(const Path& path,RetirementCase fault=RetirementCase::Normal) {
  using Kind=MemoryRouteKindV1;
  using Replay=MemoryBusinessGroupV1::Replay;
  using D=MemorySettlementDeliveryV1;
  using Proof=Route::Bridge::TerminalProof;
  using Status=CounterRoutesV1::Retirement::Status;
  struct Evidence final:ICounterEvidenceV1 {
    RetirementCase fault{};
    U receipts{},retires{};
    bool room{},lost{};
    bool failed() const noexcept override { return lost; }
    bool can_checkpoint(U n) const noexcept override { return room && n==2; }
    bool append(const CounterEventV1& e,const CounterViewV1&,U) noexcept override {
      if (e.action==CounterActionV1::Receipt) {
        ++receipts;
        return fault!=RetirementCase::Receipt;
      }
      if (e.action==CounterActionV1::Retire) {
        ++retires;
        lost=fault==RetirementCase::Writer;
        return fault!=RetirementCase::Retire;
      }
      return !lost;
    }
  };
  const auto evidence=fault==RetirementCase::Normal ? nullptr : std::make_shared<Evidence>();
  Session s(path,true,3,evidence,evidence ? 2 : 1);
  auto& group=*s.group;
  const auto& owner=group.owner();
  assert(s.request()==R::Requested && s.g->amend_report(11,s.ack(0),++s.now)==R::Accepted);
  auto previous=s.ack(0);
  s.a={s.t,902,2,2,97,s.a.reference};
  assert(s.request()==R::Requested);
  assert(s.g->amend_report(11,{902,previous.order,105},++s.now)==R::Rejected);
  s.a={s.t,903,2,3,99,s.a.reference};
  assert(s.request()==R::Requested && s.g->amend_report(11,s.ack(0),++s.now)==R::Accepted);
  assert(!s.g->remaining_history().amendments);
  auto next=ContinuousTradingV1::successor(s.cfg,20241129).value();
  auto prepared=group.prepare(next,{next.group,20241129,2,120},path/"second");
  assert(prepared && group.stage<IbkrProtocol>(*prepared,0,true) && group.arm(*prepared));
  auto* fresh=group.attach<IbkrProtocol>(0,next.group.generation);
  auto b=s.binding;
  b.scope=next.partitions.front().scope;
  Route f;
  assert(fresh && f.start(*fresh,b,next.group.generation,12,801,true));
  assert(fresh->remaining_history().amendments==3 && group.advance(120));
  // Old-day execution arrives after the new session is already in force.
  assert(s.f.fill(*s.g,1,101,3,121)==Outcome::Applied);
  assert(fresh->positions().position(Direction::Long).yesterday==3);
  const Proof proof{s.binding.scope,7,902,11,Id("000001"),Id("1"),0,3,3,99,{702,3,3,true,true}};
  const auto invalid=[&](auto mutate) {
    auto altered=proof;
    mutate(altered);
    assert(!s.g->confirm_terminal(s.t,altered));
  };
  invalid([](Proof& p){++p.scope.trading_day;});
  invalid([](Proof& p){++p.scope.account_id;});
  invalid([](Proof& p){++p.segment;});
  invalid([](Proof& p){++p.order;});
  invalid([](Proof& p){++p.connection;});
  invalid([](Proof& p){p.system=Id("2");});
  invalid([](Proof& p){p.reference=Id("1");});
  invalid([](Proof& p){--p.revision;});
  invalid([](Proof& p){--p.lots;});
  invalid([](Proof& p){--p.limit_ticks;});
  invalid([](Proof& p){p.finality.late_window_closed=false;});
  invalid([](Proof& p){--p.finality.cut;});
  assert(fresh->positions().position(Direction::Long).pending_open==1);
  assert(s.g->confirm(s.t,proof.finality) && !group.capture_retirement(7));
  assert(!fresh->positions().position(Direction::Long).pending_open);
  assert(!fresh->confirm_terminal(s.t,proof));
  assert(s.g->confirm_terminal(s.t,proof));
  const U ordinal=s.evidence.journal->cut().attempted;
  assert(s.g->confirm_terminal(s.t,proof) && s.evidence.journal->cut().attempted==ordinal);
  assert(owner.exposure(10)->held==1 && owner.exposure(10)->available==90000-408);
  auto ticket=group.capture_retirement(7);
  assert(ticket && !group.publish_retirement(*ticket));
  const auto& p=s.cfg.partitions.front();
  auto delivery=std::async(std::launch::async,[&,source=owner.source(7).value()] {
    const auto tip=source.progress().published;
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(15);
    while (source.progress().local.confirmed<tip) {
      assert(std::chrono::steady_clock::now()<deadline);
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const auto copy=source.copy(path/"copy"),origin=source.copy(path/"origin");
    assert(origin && copy);
    Replay::BudgetPool pool(1ULL<<28);
    auto replay=source.verify(path/"copy",*copy,tip,pool,1ULL<<27);
    assert(replay && replay->complete());
    FencedCounterV1 receiver(p.scope,p.limit,1,8);
    auto connection=receiver.activate(receiver.cut().value(),1,0,1).value();
    const gtrader::ems::RoutePlanV1 plan{602,100,1,10,902,1,802,7,99,4,802,Side::Buy,100,31};
    assert(receiver.try_command(connection,1,p.scope,{0,Kind::Submit,plan,1,0,602,0,0,4},
                 {103,104,105,10},106)==CounterDispatchV1::Applied);
    assert(receiver.try_report(p.scope,{0,Kind::Accepted,plan,1,2,701})==CounterDispatchV1::Applied);
    assert(receiver.try_report(p.scope,{0,Kind::Fill,plan,1,3,702,702,0,3,99})==CounterDispatchV1::Applied);
    assert(receiver.revoke(connection));
    auto history=receiver.history().value();
    FencedCounterV1* peer=&receiver;
    const Replay::AccountCut account{s.funding,{tip,3,1,89994,89592,300,100,6,2},p.limit-1};
    const Replay::PositionCut position{10,7,99,3};
    const Replay::OrderCut order{10,7,99,902,802,100,{0,3,1,297,0,3,true,true}};
    const Replay::Reconciliation cut{*origin,7,20241128,{&account,1},{&position,1},
                                      {&order,1},{&history,1}};
    assert(replay->reconcile(cut).complete);
    return D::prepare_current(*replay,18,path/"copy",cut,{&peer,1},
                              [origin]{return origin;},pool,1ULL<<20);
  }).get();
  assert(delivery);
  struct Receiver final:D::Consumer {
    std::optional<D::Receipt> saved;
    D::Attempt submit(const D::Receipt& item,const D::Receipt* prior) override {
      assert(!saved && !prior);
      saved=item;
      return D::Attempt::Unknown;
    }
    std::optional<D::Receipt> lookup(const D::Key&) override {return saved;}
  } sink;
  const RollingAccountsV1::Mark mark{p.reference.instrument,99};
  assert(delivery->submit_once(sink,path)==D::Status::Unknown && !ticket->prepare(*delivery,{&mark,1}));
  assert(!group.publish_retirement(*ticket) && owner.exposure(10)->held==1);
  assert(delivery->resolve(sink)==D::Status::Confirmed);
  ticket=group.capture_retirement(7);
  assert(ticket && ticket->prepare(*delivery,{&mark,1}));
  assert(!group.publish_retirement(*ticket)); // adapter still leased
  assert(ticket->status()==Status::Pending);
  s.g=nullptr;
  s.lease={};
  if (evidence) {
    // A successor order remains live while the old reservation is settled.
    Ticket live{};
    assert(f.depth(*fresh,{12,1,122,123},124,124,live)==Step::Reserved);
    assert(f.submit(*fresh,live,2,125)==Step::Submitted && f.accept(*fresh,2,126)==Outcome::Applied);
    assert(!group.publish_retirement(*ticket) && !group.evidence_lost());
    assert(ticket->status()==Status::Deferred && !evidence->receipts && !evidence->retires);
    auto stale=group.capture_retirement(7);
    assert(stale && stale->prepare(*delivery,{&mark,1}));
    assert(!group.publish_retirement(*stale) && stale->status()==Status::Deferred);
    assert(group.retained()==2);
    assert(owner.exposure(10)->held==5 && owner.exposure(10)->filled==3);
    evidence->room=true;
    evidence->fault=fault;
    const bool retry=fault==RetirementCase::Retry;
    const auto expected=retry ? Status::Published : Status::EvidenceLost;
    assert(group.publish_retirement(*ticket)==retry && group.evidence_lost()!=retry);
    assert(ticket->status()==expected && group.retained()==1);
    assert(owner.exposure(10)->held==4 && !owner.exposure(10)->filled);
    assert(owner.exposure(10)->available==89694-408 && owner.position(10,7,99)==3);
    assert(!group.publish_retirement(*ticket) && !group.capture_retirement(7));
    assert(ticket->status()==expected);
    assert(!group.publish_retirement(*stale) && stale->status()==Status::Pending);
    assert(evidence->receipts==1 && evidence->retires==U(fault!=RetirementCase::Receipt));
    const auto changed=fresh->amend({live,901,1,3,99,Id("000002")},127);
    if (retry) {
      assert(changed==R::Requested);
      return;
    }
    assert(changed==R::Refused);
    assert(fresh->cancel(live,990,128)==Step::CancelRequested);
    assert(f.fill(*fresh,2,102,1,129)==Outcome::Applied);
    assert(owner.exposure(10)->held==3 && owner.position(10,7,99)==4);
    return;
  }
  assert(group.publish_retirement(*ticket) && !group.publish_retirement(*ticket));
  assert(ticket->status()==Status::Published);
  assert(group.retained()==1 && !owner.exposure(10)->held && !owner.exposure(10)->filled);
  assert(owner.exposure(10)->available==89694 && owner.position(10,7,99)==3);
  assert(delivery->projection()->cut->accounts.front().cash.working_lots==1);
  assert(!owner.status(0)->active && owner.status(0)->available_slots==1);
  Ticket t{};
  assert(f.depth(*fresh,{12,1,122,123},124,124,t)==Step::Reserved);
  assert(f.submit(*fresh,t,2,125)==Step::Submitted && f.accept(*fresh,2,126)==Outcome::Applied);
  assert(fresh->amend({t,901,1,3,99,Id("000002")},127)==R::Requested);
  assert(fresh->remaining_history().amendments==2);
  const auto saved=s.evidence.journal->finish();
  assert(saved.seal);
  auto input=runtime::ReplaySourceV1<CounterEventV1,CounterViewV1>::load(
      s.evidence.path,*saved.seal,CounterCodecV1{});
  assert(input);
  CounterReplaySessionV1 replay(s.evidence.manifest,{},*input);
  replay.advance(UINT64_MAX);
  const auto restored=replay.state();
  assert(replay.complete() && restored && restored->retired_through==7);
  assert(restored->view.held==4 && restored->view.available==89694-408);
}

// A reduction fills its three live lots, leaving the original fourth lot
// protected until both the position proof and its evidence are accepted.
void final_admission(const Path& path,bool strict,bool reject) {
  struct Sink final:ICounterEvidenceV1 {
    bool room{true},reject{};
    U attempts{};
    bool can_admit() const noexcept override { return room; }
    bool append(const CounterEventV1& e,const CounterViewV1& v,U) noexcept override {
      if (e.action!=CounterActionV1::Final) return true;
      assert(runtime::HotPathIoScopeV1::active());
      ++attempts;
      assert(!v.longs.pending_open && v.held==1);
      return !reject;
    }
  };
  auto sink=std::make_shared<Sink>();
  Session s(path,true,0,sink);
  auto& g=*s.g;
  runtime::HotPathIoScopeV1 hot;
  assert(s.request()==R::Requested && g.amend_report(11,s.ack(0),++s.now)==R::Accepted);
  auto fill=F::trade("000001","1","000101",3);
  fill.price=24.50;
  assert(g.trade(11,fill,++s.now)==Outcome::Applied);
  const Route::Bridge::TerminalProof proof{s.binding.scope,7,902,11,Id("000001"),Id("1"),
                                          0,2,3,98,{702,3,3,true,true}};
  const auto confirm=[&] {
    return strict ? g.confirm_terminal(s.t,proof) : g.confirm(s.t,proof.finality);
  };
  const auto held=g.positions().position(Direction::Long);
  assert(held.pending_open==1);
  sink->room=reject;
  sink->reject=reject;
  assert(!confirm());
  assert(g.positions().position(Direction::Long)==held);
  assert(g.owner().exposure(10)->held==1);
  assert(s.group->evidence_lost()==reject && sink->attempts==U(reject));
  sink->room=true;
  sink->reject=false;
  if (reject) {
    assert(!confirm() && !g.confirm_terminal(s.t,proof));
    assert(sink->attempts==1 && g.positions().position(Direction::Long)==held);
    return;
  }
  assert(confirm() && sink->attempts==1);
  assert(!g.positions().position(Direction::Long).pending_open);
  sink->room=false;
  assert(!g.confirm(s.t,proof.finality));
  assert(g.confirm_terminal(s.t,proof)==strict);
  auto mismatch=proof;
  ++mismatch.revision;
  assert(!g.confirm_terminal(s.t,mismatch));
  auto newer=proof;
  ++newer.finality.cut;
  assert(!g.confirm_terminal(s.t,newer));
  assert(sink->attempts==1 && !s.group->evidence_lost());
  sink->room=true;
  assert(g.confirm_terminal(s.t,proof));
  assert(sink->attempts==(strict ? 1U : 2U));
  assert(g.confirm(s.t,proof.finality));
  assert(sink->attempts==(strict ? 2U : 3U));
  assert(g.owner().exposure(10)->held==1);
}

// The correction stream has a different producer. Its event number can
// legitimately equal the fill's event number, even for a price-only change.
void corrected_terminal(const Path& path) {
  Session s(path);
  auto& g=*s.g;
  assert(s.request()==R::Requested && g.amend_report(11,s.ack(0),++s.now)==R::Accepted);
  auto fill=F::trade("000001","1","000101",3);
  fill.price=24.50;
  assert(g.trade(11,fill,++s.now)==Outcome::Applied);
  Route::Bridge::TerminalProof proof{s.binding.scope,7,902,11,Id("000001"),Id("1"),
                                     0,2,3,98,{702,3,3,true,true}};
  assert(g.confirm_terminal(s.t,proof));
  execution::ExecutionCorrectionV2 change{702,1,7,501,601,1,911,702,
      {1,7,31,702},0,1,execution::CorrectionKindV2::Replace,
      {1,501,7,601,702},{1,90,7,42,702},contracts::ReplacementTradeV2{10,99,Side::Buy,902,1,3,97}};
  assert(g.correct(s.t,"000101",change,++s.now)==Step::Corrected);
  assert(!g.confirm(s.t,proof.finality) && !g.confirm_terminal(s.t,proof));
  assert(g.owner().exposure(10)->held==1);
  ++proof.finality.cut;
  assert(g.confirm_terminal(s.t,proof));
  assert(g.correct(s.t,"000101",change,++s.now)==Step::Replay);
  assert(g.confirm_terminal(s.t,proof));
  const auto saved=s.evidence.verify(g.owner(),{&s.cfg,1},{&s.route,1},{&s.funding,1},1);
  auto input=runtime::ReplaySourceV1<CounterEventV1,CounterViewV1>::load(
      s.evidence.path,saved,CounterCodecV1{});
  assert(input);
  auto stale=input->records();
  assert(stale.back().input.action==CounterActionV1::Final);
  --stale.back().input.finality.cut;
  CounterReplaySessionV1 replay(s.evidence.manifest,{},input->cut(),stale);
  replay.advance(UINT64_MAX);
  assert(!replay.complete() && replay.difference().field=="transition" &&
         replay.difference().ordinal==stale.size());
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

void reverse_first(Session& s) {
  auto& g=*s.g;
  execution::ExecutionCorrectionV2 undo{911,1,7,501,601,1,911,702,
      {1,7,31,702},0,1,execution::CorrectionKindV2::Reverse,
      {1,501,7,601,911},{1,90,7,42,702},{}};
  assert(g.correct(s.t,"000101",undo,++s.now)==Step::Corrected);
  assert(g.correct(s.t,"000101",undo,++s.now)==Step::Replay);
}

// Remember a full fill across corrections. Only an already recorded
// approval can replay after completion.
void crossed_completion(const Path& path) {
  using Source=runtime::ReplaySourceV1<CounterEventV1,CounterViewV1>;
  struct Case { const char* name; U lots; R expected; };
  for (const auto& [name,lots,expected]:{Case{"conflict",4,R::Frozen},Case{"prior",3,R::Replay},
                                       Case{"rejected",4,R::Rejected},Case{"partial",2,R::Accepted}}) {
    Session s(path/name);
    auto& g=*s.g;
    assert(s.request()==R::Requested);
    auto reply=s.ack(0);
    const bool prior=expected==R::Replay;
    if (prior) assert(g.amend_report(11,reply,++s.now)==R::Accepted);
    auto fill=F::trade("000001","1","000101",lots);
    if (prior) fill.price=24.50;
    assert(g.trade(11,fill,++s.now)==Outcome::Applied);
    reverse_first(s);
    if (expected==R::Rejected) reply={901,F::order("000001","1",State::Working,0),105};
    const auto before=s.evidence.journal->cut().attempted;
    const auto published=g.owner().published(s.t.segment);
    {
      runtime::HotPathIoScopeV1 hot;
      assert(g.amend_report(11,reply,++s.now)==expected);
    }
    assert(g.owner().published(s.t.segment)==published);
    const auto risk=g.owner().exposure(10);
    assert(risk && risk->held==4 && !risk->filled && risk->frozen_margin==400 &&
           risk->frozen_fees==8 && !risk->commission && risk->available==89592);
    const auto& inventory=g.positions().position(Direction::Long);
    assert(!inventory.today && inventory.pending_open==4);
    if (expected!=R::Accepted) {
      assert(g.cancel(s.t,999,++s.now)==Step::Refused);
      assert(!g.protocol().action.order_id);
    }
    if (expected!=R::Frozen) {
      assert(g.amend_report(11,reply,++s.now)==R::Replay);
      assert(s.evidence.journal->cut().attempted==(prior ? before : before+1));
      assert(g.working(s.t)->revision==(expected==R::Rejected ? 1U : 2U));
      s.check(1);
      continue;
    }
    assert(g.stage()==Stage::Frozen && !s.group->evidence_lost());
    assert(g.amend({s.t,902,1,2,97,s.a.reference},++s.now)==R::Refused);
    auto seal=s.evidence.verify(g.owner(),{&s.cfg,1},{&s.route,1},{&s.funding,1},1,true);
    auto input=Source::load(s.evidence.path,seal,CounterCodecV1{});
    assert(input && input->records().size()==before+1);
    const auto& e=input->records().back().input;
    assert(e.action==CounterActionV1::Isolated && e.origin==CounterOriginV1::Push &&
           e.order==s.t.order && e.request==901 && e.revision==1 && e.reference==s.a.reference &&
           e.system==Id("1") && e.state==U(AmendState::Accepted) && e.lots==3 &&
           e.ticks==98 && !e.cumulative);
    CounterReplaySessionV1 replay(s.evidence.manifest,{},*input);
    replay.advance(UINT64_MAX);
    auto state=replay.state();
    assert(replay.complete() && state && state->unresolved_for(10));
    const auto& order=state->orders.at({s.t.segment,s.t.order});
    assert(order.was_full && !order.filled && order.amend_revision==1 &&
           order.live_lots==4 && order.live_limit==100 && order.pending_amend==901);
    // Reclassifying this input as an approval must still fail replay.
    auto changed=input->records();
    changed.back().input.action=CounterActionV1::AmendNotice;
    CounterReplaySessionV1 invalid(s.evidence.manifest,{},input->cut(),changed);
    invalid.advance(UINT64_MAX);
    assert(!invalid.complete() && invalid.difference().field=="transition" &&
           invalid.difference().ordinal==changed.size());
  }
}

void crossed_day_completion(const Path& path) {
  Session s(path);
  auto& old=*s.g;
  assert(s.request()==R::Requested && s.f.fill(old,1,101,4,++s.now)==Outcome::Applied);
  const auto next=ContinuousTradingV1::successor(s.cfg,20241129).value();
  assert(s.group->arm(next,{next.group,20241129,2,120},path/"second"));
  auto* fresh=s.group->attach<IbkrProtocol>(0,next.group.generation);
  auto b=s.binding;
  b.scope=next.partitions.front().scope;
  Route f;
  assert(fresh && f.start(*fresh,b,next.group.generation,12,801,true) && s.group->advance(120));
  Ticket newer{};
  s.now=124;
  assert(f.depth(*fresh,{12,1,122,123},s.now,s.now,newer)==Step::Reserved);
  const auto& gross=fresh->positions().position(Direction::Long);
  assert(newer.order!=s.t.order && gross.yesterday==4 && gross.pending_open==4);
  reverse_first(s);
  assert(!gross.yesterday && gross.pending_open==8);
  assert(old.amend_report(11,s.ack(0),++s.now)==R::Frozen);
  assert(old.cancel(s.t,999,++s.now)==Step::Refused);
  assert(f.submit(*fresh,newer,2,++s.now)==Step::Refused);
  assert(fresh->withdraw_unsent(newer,++s.now)==Step::Withdrawn);
  assert(gross.pending_open==4 && old.owner().exposure(10)->held==4);
  const std::array configs{s.cfg,next};
  s.evidence.verify(old.owner(),configs,{&s.route,1},{&s.funding,1},1,true);
}

void budget(const Path& path,std::size_t requested=0) {
  Session s(path,true,requested);
  auto& g=*s.g;
  const U count=requested?requested:4;
  assert(g.remaining_history().amendments==count);
  for (U i=1;i<=count;++i) {
    s.a.revision=i;
    s.a.id=900+i;
    s.a.limit_ticks=i%2 ? 98 : 99;
    assert(s.request()==R::Requested);
    assert(g.amend_report(11,s.ack(0),++s.now)==R::Accepted);
  }
  assert(s.request()==R::Replay);
  s.a={s.t,901+count,count+1,2,97,s.a.reference};
  assert(!g.remaining_history().amendments);
  assert(s.request()==R::Refused && g.working(s.t)->revision==count+1);
  assert(g.cancel(s.t,999,++s.now)==Step::CancelRequested);
}

void shared_ids() {
  assert(!(CounterHistoryBudgetV1{SIZE_MAX/8,0}.resolve(Vendor::Ibkr,1,4)));
  assert(!(CounterHistoryBudgetV1{1,SIZE_MAX/8}.resolve(Vendor::Fix,1,4)));
  CounterSessionIdsV1 ids(6,true);
  assert(ids.submitted(Id("001"),11) && !ids.available(Id("001")));
  assert(ids.available(Id("01")) && ids.submitted(Id("01"),12));
  assert(ids.available(Id("1")) && ids.submitted(Id("1"),13));
  assert(ids.available(Id("RENAMED"))); // a separate history namespace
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
  legacy_adapter();
  shared_ids();
  lifecycle(dir/"lifecycle");
  budget(dir/"budget");
  budget(dir/"small",1);
  budget(dir/"large",31);
  correction(dir/"correction");
  corrected_terminal(dir/"corrected-terminal");
  crossed_completion(dir/"crossed-completion");
  crossed_day_completion(dir/"crossed-day-completion");
  final_admission(dir/"terminal-full",true,false);
  final_admission(dir/"position-full",false,false);
  final_admission(dir/"terminal-rejected",true,true);
  final_admission(dir/"position-rejected",false,true);
  reduced(dir/"reduced");
  settled_reduction(dir/"settled");
  settled_reduction(dir/"rejected-retire",RetirementCase::Retire);
  settled_reduction(dir/"rejected-receipt",RetirementCase::Receipt);
  settled_reduction(dir/"failed-writer",RetirementCase::Writer);
  settled_reduction(dir/"retry-after-pressure",RetirementCase::Retry);
  uncertainty(dir/"lost",false);
  uncertainty(dir/"late",true);
  conflicts(dir/"conflicts");
  std::filesystem::remove_all(dir);
}
