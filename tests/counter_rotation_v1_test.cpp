#ifdef NDEBUG
#undef NDEBUG
#endif
#include "in_memory_execution_fixture.hpp"
#include "cqg_protocol_fixture_v1.hpp"
#include "ibkr_protocol_fixture_v1.hpp"
#include "counter_audit_fixture_v1.hpp"
#include <cstdlib>
#include <semaphore>
#include <unistd.h>
using namespace gtrader::execution_projection;
using namespace gtrader::execution_projection::counter;
using Step=BusinessStepV1;
using F=CqgFixture;
using Owner=ContinuousTradingV1;
using Routes=CounterRoutesV1;
using Adapter=ContinuousCounterV1<CqgProtocol>;

static void ready(Adapter& a,const BusinessGroupConfigV1& c,std::size_t index,U first,bool amend=false) {
  auto login=F::login();
  const auto& scope=c.partitions[index].scope;
  login.day=scope.trading_day;
  assert(a.connect(11) && a.login(11,login));
  Request r{Query::Instrument,11,1};
  auto inst=F::instrument();
  assert(a.query(r) && a.page({r,true,0},&inst));
  Permit p{scope,c.group.generation,11,first,true};
  p.atomic_amend=amend;
  if (index) {
    auto clash=p;
    clash.first_event=705;
    assert(!a.activate(clash));
  }
  assert(a.activate(p) && a.subscribe());
}
static Step quote(Adapter& a,U seq,U now,Ticket& t) {
  return a.depth({11,seq,now-2,now-1},F::depth(),now,now,t);
}
struct Gate {
  std::binary_semaphore entered{0},resume{0};
  bool paused{},fail{};
  static int sync(void* context,int fd) noexcept {
    auto& g=*static_cast<Gate*>(context);
    assert(!gtrader::runtime::HotPathIoScopeV1::active());
    if (!g.paused) {
      g.paused=true;
      g.entered.release();
      assert(g.resume.try_acquire_for(std::chrono::seconds(30)));
    }
    if (g.fail) { errno=EIO; return -1; }
    return ::fsync(fd);
  }
};

// Both routes must fit before crossing the day. Admission cannot protect
// against a writer failure during publication, which is never retryable.
static void bind_batch(const std::filesystem::path& root,const BusinessGroupConfigV1& c,
                       std::span<const Routes::Route> routes,
                       const MemoryBusinessGroupV1::Replay::Funding& terms,bool reject) {
  struct Sink final:ICounterEvidenceV1 {
    U binds{};
    bool ready{};
    bool can_checkpoint(U n) const noexcept override { return ready && n==2; }
    bool append(const CounterEventV1& e,const CounterViewV1&,U) noexcept override {
      return e.action!=CounterActionV1::Bind || ++binds!=4;
    }
  };
  std::filesystem::create_directories(root);
  Gate gate;
  auto sink=std::make_shared<Sink>();
  std::shared_ptr<ICounterEvidenceV1> evidence=sink;
  std::shared_ptr<CounterJournalV1> log;
  if (!reject) {
    gtrader::runtime::ReplayManifestV1 m{c.group,CounterCodecV1::domain,1,1,1,1,1,0,false};
    log=std::make_shared<CounterJournalV1>(m,8,root/"blocked",
        gtrader::runtime::JournalCommitIoV1{&gate,nullptr,Gate::sync});
    evidence=log;
  }
  auto start=[&] {
    return Routes::start(c,{c.group,20241128,1,90},{2,1ULL<<30,18,100},{&terms,1},
                         root/"owner",routes,2,evidence);
  };
  if (reject) {
    assert(!start() && !sink->binds);
    sink->ready=true;
  }
  auto group=start();
  assert(group);
  if (log) assert(gate.entered.try_acquire_for(std::chrono::seconds(30)));
  auto* old=group->attach<CqgProtocol>(0);
  assert(old);
  ready(*old,c,0,701);
  Ticket t{},blocked{};
  assert(quote(*old,1,105,t)==Step::Reserved && old->submit(t,Id("000001"),106)==Step::Submitted);
  assert(old->order(11,F::order("000001","1001",State::Working,0),107)==Outcome::Applied);
  assert(old->trade(11,F::trade("000001","1001","000123",1),108)==Outcome::Applied);
  // The parked writer has taken one or both startup Binds. Leave one slot.
  if (log && log->can_checkpoint(2)) {
    Request funds{Query::Funds,11,2};
    auto row=F::funds();
    assert(old->query(funds) && old->page({funds,true,0},&row));
  }
  const auto next=Owner::successor(c,20241129).value();
  assert(group->arm(next,{next.group,20241129,2,120},root/"next"));
  auto* fresh=group->attach<CqgProtocol>(0,next.group.generation);
  assert(fresh);
  ready(*fresh,next,0,701);
  const auto& gross=old->positions().position(Direction::Long);
  const auto before=log ? log->cut().attempted : 0;
  {
    gtrader::runtime::HotPathIoScopeV1 hot;
    if (log) assert(log->can_admit() && !log->can_checkpoint(2));
    assert(!group->advance(120) && group->evidence_lost()==reject);
    const auto state=group->owner().status(0);
    assert(state && gross.pending_open==3);
    if (reject) {
      assert(!state->armed && state->day==20241129 && !gross.today && gross.yesterday==1);
    } else {
      assert(state->armed && state->day==20241128 && gross.today==1 && !gross.yesterday);
    }
    assert(!group->advance(120) && !fresh->query({Query::Funds,11,2}));
    assert(quote(*fresh,1,123,blocked)==Step::Refused && !blocked.order);
    assert(quote(*old,2,119,blocked)==Step::Refused && !blocked.order);
    if (log) assert(log->cut().attempted==before && !log->cut().first_loss);
    assert(old->cancel(t,900,124)==Step::CancelRequested);
    if (reject) {
      assert(sink->binds==4 && group->evidence_lost());
      assert(old->trade(11,F::trade("000001","1001","000124",1),125)==Outcome::Applied);
      assert(gross.yesterday==2 && !gross.today && gross.pending_open==2);
      return;
    }
    assert(log->cut().attempted==before+1 && !log->cut().first_loss);
  }
  gate.resume.release();
  const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(10);
  while (log->progress().confirmed<before+1 && std::chrono::steady_clock::now()<deadline)
    std::this_thread::yield();
  assert(log->progress().confirmed==before+1);
  {
    gtrader::runtime::HotPathIoScopeV1 hot;
    assert(group->advance(125) && !group->advance(125) && !group->evidence_lost());
    assert(!gross.today && gross.yesterday==1 && log->cut().attempted==before+3);
    assert(old->trade(11,F::trade("000001","1001","000124",1),126)==Outcome::Applied);
    assert(gross.yesterday==2 && gross.pending_open==2);
    assert(quote(*fresh,1,129,blocked)==Step::Reserved && blocked.segment==next.group.generation);
  }
  assert(log->finish().seal && !group->evidence_lost());
}
static void exercise(const std::filesystem::path& root) {
  auto b=F::binding();
  auto strategy=gtrader::test::MemoryFixture{}.strategy;
  BusinessGroupConfigV1 c{{1,99,7,11},{},{5,{}},{7,99,99,11,5},95,12,32};
  BusinessPartitionV1 p{b.scope,strategy,b.reference,902,1,802,602,8,91,43,1,{}};
  p.order_capacity=p.strategy.max_sequence=2;
  c.partitions.push_back(p);
  ++p.order; ++p.plan; ++p.reservation;
  ++p.scope.partition_key;
  p.scope.feed_partition=p.strategy.source.partition=4;
  p.strategy.intent_id_base=300;
  c.partitions.push_back(p); c.active_slots=4;
  const MemoryBusinessGroupV1::Replay::Funding terms{c.group,10,p.reference.currency,90000,100,2};
  std::array<Routes::Route,2> routes{{{b,4,8},{b,4,8}}};
  routes[1].binding.scope=p.scope;
  bind_batch(root/"bind-pressure",c,routes,terms,false);
  bind_batch(root/"bind-rejection",c,routes,terms,true);
  CounterAuditFixtureV1 proof_file(c.group,root);
  auto start=[&](const auto& r) {
    return Routes::start(c,{c.group,20241128,1,90},{3,1ULL<<30,18,100},{&terms,1},root/"1",r,2,proof_file.journal);
  };
  auto bad=routes;
  bad[1].initial.long_today=1;
  assert(!start(bad));
  bad=routes;
  bad[0].binding.scope=p.scope;
  assert(!start(bad));
  auto group=start(routes);
  assert(group && !group->attach<IbkrProtocol>(0) && !group->attach<CqgProtocol>(2));
  auto* a=group->attach<CqgProtocol>(0);
  auto* z=group->attach<CqgProtocol>(1);
  assert(a && z && !group->attach<CqgProtocol>(0) && &a->positions()==&z->positions());
  ready(*a,c,0,701); ready(*z,c,1,801);
  Ticket t{},u{},v{};
  assert(quote(*a,1,105,t)==Step::Reserved && a->submit(t,Id("000001"),106)==Step::Submitted);
  assert(quote(*z,1,107,u)==Step::Reserved && z->submit(t,Id("000002"),108)==Step::Refused);
  assert(a->submit({u.segment,u.order,t.issuer},Id("000002"),108)==Step::Refused);
  assert(z->submit(u,Id("000001"),108)==Step::Refused);
  assert(z->submit(u,Id("000002"),108)==Step::Submitted);
  assert(quote(*a,2,109,v)==Step::Observed && !v.order);
  assert(group->owner().exposure(10)->held==8 && a->positions().position(Direction::Long).pending_open==8);
  assert(a->order(11,F::order("000001","1001",State::Working,0),110)==Outcome::Applied);
  assert(a->trade(11,F::trade("000001","1001","000123",2),111)==Outcome::Applied);
  assert(z->order(11,F::order("000002","1002",State::Working,0),112)==Outcome::Applied);
  assert(z->cancel(t,800,113)==Step::Refused);
  auto next=Owner::successor(c,20241129).value();
  assert(group->arm(next,{next.group,20241129,2,120},root/"2"));
  auto* fresh=group->attach<CqgProtocol>(0,next.group.generation);
  assert(fresh);
  ready(*fresh,next,0,701);
  assert(!fresh->query({Query::Funds,11,2}));
  assert(quote(*fresh,1,118,v)==Step::Refused && !group->advance(119));
  assert(quote(*z,2,120,v)==Step::Refused && group->advance(120));
  const auto& gross=fresh->positions().position(Direction::Long);
  assert(gross.yesterday==2 && gross.today==0 && gross.pending_open==6);
  assert(fresh->cancel(t,900,121)==Step::Refused && a->cancel(t,900,121)==Step::CancelRequested);
  assert(a->trade(11,F::trade("000001","1001","000124",2),122)==Outcome::Applied);
  assert(gross.yesterday==4 && gross.pending_open==4);
  assert(z->trade(11,F::trade("000002","1002","000125",4),123)==Outcome::Applied);
  assert(gross.yesterday==8 && !gross.pending_open);
  assert(quote(*fresh,1,125,v)==Step::Reserved && v.segment==next.group.generation && v.order!=t.order);
  assert(fresh->submit(v,Id("000001"),126)==Step::Submitted);
  assert(fresh->order(11,F::order("000001","1001",State::Working,0),127)==Outcome::Applied);
  assert(fresh->trade(11,F::trade("000001","1001","000123",1),128)==Outcome::Applied);
  assert(gross.yesterday==8 && gross.today==1 && gross.pending_open==3);
  // The local withdrawal is represented exactly once in both streams.
  Ticket local{};
  assert(quote(*fresh,2,129,local)==Step::Reserved);
  assert(fresh->withdraw_unsent(local,129)==Step::Withdrawn);
  assert(fresh->withdraw_unsent(local,129)==Step::Replay);
  a->disconnect();
  assert(!a->activate({b.scope,7,11,701,true}) && a->cancel(t,901,130)==Step::Refused);
  const auto cash=group->owner().exposure(10);
  assert(cash && cash->filled==9 && cash->held==3 && cash->commission==18);
  assert(group->owner().position(10,7,99)==9);
  const std::array configs{c,next};
  proof_file.verify(group->owner(),configs,routes,{&terms,1},4);
}
// The recorder thread is parked in sync. Bind has left the two-row queue.
// Reserve and Submit fit exactly. Working overflows, yet the owner must
// still receive the original report, process an authorized cancel and fill.
enum class Pressure { Incoming, WriterFailed, Reserve, Submit, Amend, Protected, ReportGap };
static void pressure(const std::filesystem::path& root,Pressure mode) {
  const bool fail_sync=mode==Pressure::WriterFailed;
  std::filesystem::create_directories(root);
  Gate gate;
  gate.fail=fail_sync;
  auto b=F::binding();
  BusinessGroupConfigV1 c{{1,99,7,11},{},{5,{}},{7,99,99,11,5},95,12,32};
  BusinessPartitionV1 p{b.scope,gtrader::test::MemoryFixture{}.strategy,b.reference,
                         902,1,802,602,8,91,43,1,{}};
  p.order_capacity=p.strategy.max_sequence=c.active_slots=2;
  c.partitions.push_back(p);
  MemoryBusinessGroupV1::Replay::Funding terms{c.group,10,b.reference.currency,90000,100,2};
  gtrader::runtime::ReplayManifestV1 m{c.group,CounterCodecV1::domain,1,1,1,1,1,0,false};
  const bool report_gap=mode==Pressure::ReportGap;
  const bool amend=mode==Pressure::Amend || report_gap;
  U capacity=2;
  if (report_gap) capacity=3;
  else if (amend) capacity=4;
  else if (mode==Pressure::Protected) capacity=7;
  else if (fail_sync) capacity=64;
  const U reserve=mode==Pressure::Protected ? 5 : 0;
  if (reserve) {
    for (U invalid:{capacity,UINT64_MAX}) {
      CounterJournalV1 bad(m,capacity,root/"invalid",{},invalid);
      assert(bad.failed() && !bad.writable() && !bad.can_admit() && !bad.can_checkpoint(1));
    }
    assert(!std::filesystem::exists(root/"invalid"));
  }
  auto log=std::make_shared<CounterJournalV1>(m,capacity,root/"blocked",
      gtrader::runtime::JournalCommitIoV1{&gate,nullptr,Gate::sync},reserve);
  Routes::Route route{b,4,8};
  auto group=Routes::start(c,{c.group,20241128,1,90},{2,1ULL<<30,18,100},{&terms,1},
                           root/"owner",{&route,1},1,log);
  assert(group && gate.entered.try_acquire_for(std::chrono::seconds(30)));
  auto* a=group->attach<CqgProtocol>(0);
  assert(a);
  ready(*a,c,0,701,amend);
  auto drain=[&](U expected) {
    assert(!gtrader::runtime::HotPathIoScopeV1::active());
    gate.resume.release();
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(10);
    while (log->progress().confirmed<expected && std::chrono::steady_clock::now()<deadline)
      std::this_thread::yield();
    assert(log->progress().confirmed==expected);
  };
  if (amend) {
    Ticket t{};
    {
      gtrader::runtime::HotPathIoScopeV1 hot;
      assert(quote(*a,1,105,t)==Step::Reserved);
      assert(a->submit(t,Id("000001"),106)==Step::Submitted);
      assert(a->order(11,F::order("000001","1001",State::Working,0),107)==Outcome::Applied);
      // With just one slot after Submit, the raw Working notice fits but
      // its applied event does not. A refused amendment is only the symptom.
      assert(log->cut().attempted==5 && log->cut().first_loss==(report_gap ? 5U : 0U));
      assert(a->amend({t,901,1,3,98,Id("000002")},108)==AmendResult::Refused);
      assert(group->evidence_lost()==report_gap && log->cut().attempted==5);
    }
    if (report_gap) {
      gate.resume.release();
      assert(!log->finish().seal && log->diagnostic().missing &&
             log->diagnostic().missing->first==5);
      return;
    }
    drain(5);
    // A fresh request with the same reference is admissible once there is space.
    assert(a->amend({t,902,1,3,98,Id("000002")},109)==AmendResult::Requested);
    assert(log->finish().seal && !group->evidence_lost());
    return;
  }
  if (mode==Pressure::Reserve || mode==Pressure::Submit) {
    Ticket t{},blocked{};
    {
      gtrader::runtime::HotPathIoScopeV1 hot;
      assert(quote(*a,1,105,t)==Step::Reserved);
      // A real query response takes the last slot between reserve and send.
      Request funds{Query::Funds,11,2};
      auto row=F::funds();
      assert(a->query(funds) && a->page({funds,true,0},&row));
      assert(log->cut().attempted==3 && !log->cut().first_loss && log->writable());
      const auto before=group->owner().published(t.segment);
      if (mode==Pressure::Reserve)
        assert(quote(*a,2,107,blocked)==Step::Observed && !blocked.order);
      else
        assert(a->submit(t,Id("000001"),107)==Step::Refused);
      // A failed submit must not turn into an unrecorded local release.
      assert(a->withdraw_unsent(t,107)==Step::Refused);
      const auto cash=group->owner().exposure(10);
      assert(cash && cash->held==4 && !cash->filled && cash->available==90000-4*102);
      assert(a->positions().position(Direction::Long).pending_open==4);
      // Observed publishes one market observation on the business stream.
      // A refused submit has no publication on either stream.
      assert(group->owner().published(t.segment)==before+(mode==Pressure::Reserve ? 1 : 0));
      assert(!group->evidence_lost() && log->cut().attempted==3 && !log->cut().first_loss);
    }
    drain(3);
    {
      gtrader::runtime::HotPathIoScopeV1 hot;
      // Draining is not an instruction to send a stale order.
      assert(a->withdraw_unsent(t,108)==Step::Withdrawn);
      assert(group->owner().exposure(10)->held==0);
    }
    const auto result=log->finish();
    assert(result.seal && result.seal->cut.attempted==4 && !group->evidence_lost());
    return;
  }
  Ticket t{},blocked{};
  {
    gtrader::runtime::HotPathIoScopeV1 hot;
    assert(quote(*a,1,105,t)==Step::Reserved);
    assert(a->submit(t,Id("000001"),106)==Step::Submitted && !group->evidence_lost());
    // A duplicate has no new row, even while the queue is full.
    assert(a->submit(t,Id("000002"),106)==Step::Replay);
    assert(log->cut().attempted==3 && !log->cut().first_loss);
  }
  if (mode==Pressure::Protected) {
    // Seven slots with the writer still in the first sync. The two
    // commands already queued must leave room for actual inbound work.
    {
      gtrader::runtime::HotPathIoScopeV1 hot;
      assert(quote(*a,2,107,blocked)==Step::Observed && !blocked.order);
      assert(!log->can_admit() && !log->can_checkpoint(2) && log->writable());
      assert(log->cut().attempted==3 && !group->evidence_lost());
      assert(a->order(11,F::order("000001","1001",State::Working,0),108)==Outcome::Applied);
      assert(a->cancel(t,802,109)==Step::CancelRequested);
      assert(a->trade(11,F::trade("000001","1001","000001",1),110)==Outcome::Applied);
      assert(group->owner().exposure(10)->held==3 && group->owner().position(10,7,99)==1);
      assert(log->cut().attempted==8 && !log->cut().first_loss && !group->evidence_lost());
    }
    drain(8);
    assert(log->can_checkpoint(2) && !log->can_checkpoint(3) && log->can_admit());
    const auto result=log->finish();
    assert(result.seal && result.seal->cut.attempted==8 && !group->evidence_lost());
    return;
  }
  if (fail_sync) {
    // The spare 62 slots must not mask a failed asynchronous writer.
    gate.resume.release();
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(10);
    while (!log->failed() && std::chrono::steady_clock::now()<deadline) std::this_thread::yield();
    assert(log->failed() && !log->cut().first_loss && group->evidence_lost());
  }
  {
    gtrader::runtime::HotPathIoScopeV1 hot;
    assert(a->order(11,F::order("000001","1001",State::Working,0),107)==Outcome::Applied);
    assert(group->evidence_lost() && log->cut().first_loss==(fail_sync ? 0U : 4U));
    assert(quote(*a,2,109,blocked)==Step::Observed && !blocked.order);
    assert(a->cancel(t,802,110)==Step::CancelRequested);
    assert(a->trade(11,F::trade("000001","1001","000001",1),111)==Outcome::Applied);
    assert(group->owner().exposure(10)->held==3 && group->owner().position(10,7,99)==1);
  }
  // A raw notice has no local order yet. The later cancel and fill
  // cannot replace its identity, even after the queue has drained.
  const auto gap=log->first_miss();
  if (fail_sync) {
    assert(!gap);
    assert(!log->finish().seal && log->diagnostic().uncertain &&
           log->diagnostic().uncertain->first==1 && !log->diagnostic().confirmed_through);
    return;
  }
  gate.resume.release();
  assert(!log->finish().seal && log->diagnostic().missing && log->diagnostic().missing->first==4);
  assert(gap && gap->ordinal==4 && gap->action==CounterActionV1::OrderNotice &&
         gap->origin==CounterOriginV1::Push && gap->segment==7 && !gap->route && !gap->order);
  assert(log->first_miss() && log->first_miss()->ordinal==4);
}

// An early, successful seal between reservation and submission is a
// read-only cut. Never send the reserved order or release its protection.
static void sealed_before_submit(const std::filesystem::path& root) {
  const auto b=F::binding();
  BusinessGroupConfigV1 c{{1,99,7,11},{},{5,{}},{7,99,99,11,5},95,12,32};
  BusinessPartitionV1 p{b.scope,gtrader::test::MemoryFixture{}.strategy,b.reference,
                         902,1,802,602,8,91,43,1,{}};
  p.order_capacity=p.strategy.max_sequence=c.active_slots=2;
  c.partitions.push_back(p);
  MemoryBusinessGroupV1::Replay::Funding terms{c.group,10,b.reference.currency,90000,100,2};
  CounterAuditFixtureV1 evidence(c.group,root);
  Routes::Route route{b,4,8};
  auto group=Routes::start(c,{c.group,20241128,1,90},{2,1ULL<<30,18,100},{&terms,1},
                           root/"owner",{&route,1},1,evidence.journal);
  assert(group);
  auto* a=group->attach<CqgProtocol>(0);
  assert(a);
  ready(*a,c,0,701);
  Ticket unsent{},blocked{};
  assert(evidence.journal->writable() && quote(*a,1,105,unsent)==Step::Reserved);
  const auto before=group->owner().published(unsent.segment);
  const auto sealed=evidence.journal->finish();
  assert(sealed.seal && !evidence.journal->failed() && !evidence.journal->writable());
  assert(!group->evidence_lost() && sealed.seal->cut.attempted==2);
  {
    gtrader::runtime::HotPathIoScopeV1 hot;
    assert(a->submit(unsent,Id("000001"),106)==Step::Refused);
    assert(a->withdraw_unsent(unsent,107)==Step::Refused);
    assert(group->owner().published(unsent.segment)==before);
    assert(quote(*a,2,109,blocked)==Step::Observed && !blocked.order);
  }
  const auto cash=group->owner().exposure(10);
  assert(cash && cash->held==4 && !cash->filled && cash->available==90000-4*102);
  assert(a->positions().position(Direction::Long).pending_open==4);
  assert(!group->evidence_lost() && evidence.journal->cut().attempted==sealed.seal->cut.attempted);
}

static void contracts(const std::filesystem::path& root) {
  auto b=F::binding();
  BusinessGroupConfigV1 c{{1,99,7,11},{},{5,{}},{7,99,99,11,5},95,12,32};
  BusinessPartitionV1 p{b.scope,gtrader::test::MemoryFixture{}.strategy,b.reference,
                         902,1,802,602,8,91,43,1,{}};
  p.order_capacity=p.strategy.max_sequence=2;
  c.active_slots=4;
  c.partitions.push_back(p);
  ++p.order; ++p.plan; ++p.reservation; ++p.scope.partition_key;
  p.scope.feed_partition=p.strategy.source.partition=4;
  p.strategy.intent_id_base=300;
  p.scope.instrument_id=p.reference.instrument.instrument_id=p.strategy.instrument=100;
  c.partitions.push_back(p);
  auto other=b;
  other.scope=p.scope;
  other.reference=p.reference;
  other.contract=Id("F.US.EPH25");
  MemoryBusinessGroupV1::Replay::Funding terms{c.group,10,b.reference.currency,90000,100,2};
  std::array<Routes::Route,2> routes{{{b,4,8},{other,4,8}}};
  auto group=Routes::start(c,{c.group,20241128,1,90},{2,1ULL<<30,18,100},{&terms,1},
                           root/"contracts",routes,1);
  assert(group);
  auto* a=group->attach<CqgProtocol>(0);
  auto* z=group->attach<CqgProtocol>(1);
  assert(a && z && &a->positions()!=&z->positions());
  ready(*a,c,0,701);
  auto login=F::login();
  login.symbol=other.contract;
  login.contract_id=43;
  auto meta=F::instrument();
  meta.contract_symbol=other.contract;
  meta.contract_id=43;
  Request r{Query::Instrument,11,1};
  assert(z->connect(11) && z->login(11,login) && z->query(r) && z->page({r,true,0},&meta));
  assert(z->activate({p.scope,7,11,801,true}) && z->subscribe());
  Ticket t{},u{};
  auto q=F::depth();
  q.contract_id=43;
  assert(quote(*a,1,105,t)==Step::Reserved && a->submit(t,Id("000001"),106)==Step::Submitted);
  assert(z->depth({11,1,105,106},q,107,107,u)==Step::Reserved);
  assert(z->submit(u,Id("000002"),108)==Step::Submitted);
  assert(group->owner().exposure(10)->held==8);
  auto o=F::order("000002","1002",State::Working,0);
  o.contract_id=43;
  assert(z->order(11,o,109)==Outcome::Applied);
  auto fill=F::trade("000002","1002","000001",4);
  fill.contract_id=43;
  assert(z->trade(11,fill,110)==Outcome::Applied);
  assert(group->owner().position(10,7,99)==0 && group->owner().position(10,7,100)==4);
  assert(group->owner().exposure(10)->held==4);
  Request funds{Query::Funds,11,2};
  assert(a->query(funds) && !a->end({funds,true,31}));
  Ticket denied{};
  assert(z->depth({11,2,111,112},q,113,113,denied)==Step::Observed && !denied.order);
}

// The asynchronous writer can fail after a successful space check. Reject
// one row even though the sink remains writable for subsequent reports.
static void refused_publication(const std::filesystem::path& root,CounterActionV1 action) {
  using I=IbkrFixture;
  using Action=CounterActionV1;
  struct Sink final:ICounterEvidenceV1 {
    Action reject{};
    mutable bool admitted{};
    U misses{};
    bool can_admit() const noexcept override { admitted=true; return true; }
    bool append(const CounterEventV1& e,const CounterViewV1&,U) noexcept override {
      const bool checked=admitted;
      admitted=false;
      if (e.action!=reject) return true;
      assert(checked && gtrader::runtime::HotPathIoScopeV1::active());
      ++misses;
      reject={};
      return false;
    }
  };
  auto sink=std::make_shared<Sink>();
  const auto b=I::binding();
  BusinessGroupConfigV1 c{{1,99,7,11},{},{5,{}},{7,99,99,11,5},95,12,32};
  BusinessPartitionV1 p{b.scope,gtrader::test::MemoryFixture{}.strategy,b.reference,
                         902,1,802,602,8,91,43,1,{}};
  p.order_capacity=p.strategy.max_sequence=c.active_slots=2;
  c.partitions.push_back(p);
  MemoryBusinessGroupV1::Replay::Funding terms{c.group,10,b.reference.currency,90000,100,2};
  Routes::Route route{b,4,8};
  auto group=Routes::start(c,{c.group,20241128,1,90},{2,1ULL<<30,18,100},{&terms,1},
                           root/"owner",{&route,1},1,sink);
  assert(group);
  auto* g=group->attach<IbkrProtocol>(0);
  const auto instrument=I::instrument();
  Request request{Query::Instrument,11,1};
  assert(g && g->connect(11) && g->login(11,I::login()) && g->query(request));
  assert(g->page({request,true,0},&instrument));
  assert(g->activate({b.scope,7,11,701,true}) && g->subscribe());
  gtrader::runtime::HotPathIoScopeV1 hot;
  Ticket live{},next{};
  assert(g->depth({11,1,103,104},I::depth(),105,105,live)==Step::Reserved);
  assert(g->submit(live,Id("000001"),106)==Step::Submitted);
  sink->reject=action;
  const auto step=g->depth({11,2,105,106},I::depth(),107,107,next);
  if (action==Action::Reserve) {
    assert(step==Step::Isolated && !next.order);
  } else {
    assert(step==Step::Reserved && next.order);
    assert(g->submit(next,Id("000002"),108)==Step::Isolated);
    const auto tip=group->owner().published(7);
    assert(g->submit(next,Id("000002"),109)==Step::Refused);
    assert(g->submit(next,Id("000003"),109)==Step::Refused);
    assert(g->withdraw_unsent(next,109)==Step::Refused && group->owner().published(7)==tip);
  }
  assert(sink->misses==1 && group->evidence_lost());
  assert(g->protocol().last_number()==1 && g->protocol().input.order_id==1);
  assert(group->owner().exposure(10)->held==8 && g->positions().position(Direction::Long).pending_open==8);
  // Losing the second command must not disconnect the first order.
  assert(g->order(11,I::order("000001","1001",State::Working,0),110)==Outcome::Applied);
  assert(g->cancel(live,801,111)==Step::CancelRequested && g->protocol().action.order_id==1);
  assert(g->trade(11,I::trade("000001","1001","41",1),112)==Outcome::Applied);
  const auto cash=group->owner().exposure(10);
  assert(cash && cash->held==7 && cash->filled==1 && group->owner().position(10,7,99)==1);
  assert(g->positions().position(Direction::Long).pending_open==7 && group->evidence_lost());
}

static void shared_ibkr(const std::filesystem::path& root) {
  using I=IbkrFixture;
  auto b=I::binding();
  BusinessGroupConfigV1 c{{1,99,7,11},{},{5,{}},{7,99,99,11,5},95,12,32};
  BusinessPartitionV1 p{b.scope,gtrader::test::MemoryFixture{}.strategy,b.reference,
                         902,1,802,602,8,91,43,1,{}};
  p.order_capacity=p.strategy.max_sequence=1;
  c.active_slots=2;
  c.partitions.push_back(p);
  ++p.order; ++p.plan; ++p.reservation; ++p.scope.partition_key;
  p.scope.feed_partition=p.strategy.source.partition=4;
  p.strategy.intent_id_base=300;
  c.partitions.push_back(p);
  const MemoryBusinessGroupV1::Replay::Funding terms{c.group,10,b.reference.currency,90000,100,2};
  std::array<Routes::Route,2> routes{{{b,4,4},{b,4,4}}};
  routes[1].binding.scope=p.scope;
  auto group=Routes::start(c,{c.group,20241128,1,90},{2,1ULL<<30,18,100},{&terms,1},
                           root/"1",routes,2);
  assert(group);
  auto attach=[&](const BusinessGroupConfigV1& config,U index) {
    auto* g=group->attach<IbkrProtocol>(index,config.group.generation);
    const auto& scope=config.partitions[index].scope;
    auto login=I::login();
    login.trading_day=scope.trading_day;
    const auto instrument=I::instrument();
    Request r{Query::Instrument,11,1};
    assert(g && g->connect(11) && g->login(11,login) && g->query(r));
    assert(g->page({r,true,0},&instrument));
    assert(g->activate({scope,config.group.generation,11,701+100*index,true}) && g->subscribe());
    return g;
  };
  auto* a=attach(c,0);
  auto* z=attach(c,1);
  Ticket t{},u{};
  assert(a->depth({11,1,103,104},I::depth(),105,105,t)==Step::Reserved);
  assert(a->submit(t,Id("000001"),106)==Step::Submitted);
  assert(z->depth({11,1,105,106},I::depth(),107,107,u)==Step::Reserved);
  // Both adapters log in as client 17. The native order id is numeric,
  // even though the original reference must be echoed with its padding.
  const auto& first=a->protocol().input;
  assert(first.client_id==17 && first.order_id==1 && first.order_ref.view()=="000001");
  assert(z->submit(u,Id("1"),108)==Step::Refused && !z->protocol().input.order_id);

  // More fresh references than the shared session's 14 entries. A replay
  // must neither encode another request nor claim a sibling's future id.
  const auto tip=group->owner().published(c.group.generation);
  assert(a->submit(t,Id("000002"),108)==Step::Replay);
  for (U id=3;id<=32;++id)
    assert(a->submit(t,Id(std::to_string(id)),108)==Step::Replay);
  assert(group->owner().published(c.group.generation)==tip);
  assert(first.order_id==1 && first.order_ref.view()=="000001");
  assert(z->submit(u,Id("000002"),109)==Step::Submitted);
  assert(z->protocol().input.client_id==17 && z->protocol().input.order_id==2);
  assert(a->order(11,I::order("000001","1001",State::Working,0),110)==Outcome::Applied);
  assert(z->order(11,I::order("000002","1002",State::Working,0),111)==Outcome::Applied);
  assert(a->trade(11,I::trade("000001","1001","41",1),112)==Outcome::Applied);
  assert(z->cancel(t,801,113)==Step::Refused);
  assert(a->cancel(t,801,113)==Step::CancelRequested);
  assert(a->protocol().action.order_id==1 && !z->protocol().action.order_id);
  assert(a->order(11,I::order("000001","1001",State::Cancelled,1),114)==Outcome::Applied);
  assert(z->trade(11,I::trade("000002","1002","42",4),115)==Outcome::Applied);
  assert(a->trade(11,I::trade("000001","1001","43",1),116)==Outcome::Applied);
  const auto cash=group->owner().exposure(10);
  assert(cash && cash->filled==6 && cash->held==2 && group->owner().position(10,7,99)==6);
  assert(a->positions().position(Direction::Long).pending_open==2);

  // A fresh segment renews the internal venue session. Client 17 still
  // owns both previous numbers, even if login repeats nextValidId=1.
  const auto next=Owner::successor(c,20241129).value();
  assert(group->arm(next,{next.group,20241129,2,120},root/"2"));
  auto* fresh=attach(next,0);
  assert(group->advance(120));
  Ticket v{};
  assert(fresh->depth({11,1,121,122},I::depth(),123,123,v)==Step::Reserved);
  assert(v.segment==next.group.generation && v.order!=t.order && v.order!=u.order);
  const auto before=group->owner().published(v.segment);
  assert(fresh->submit(v,Id("000001"),124)==Step::Refused);
  assert(fresh->submit(v,Id("000002"),125)==Step::Refused);
  assert(!fresh->protocol().input.order_id && group->owner().published(v.segment)==before);
  assert(fresh->submit(v,Id("000003"),126)==Step::Submitted);
  assert(fresh->protocol().input.client_id==17 && fresh->protocol().input.order_id==3);
  assert(fresh->order(11,I::order("000003","1003",State::Working,0),127)==Outcome::Applied);
}

int main() {
  char tmp[]="/tmp/counter-rotation-XXXXXX";
  assert(mkdtemp(tmp));
  shared_ibkr(std::filesystem::path(tmp)/"ibkr");
  refused_publication(std::filesystem::path(tmp)/"reject-submit",CounterActionV1::Submit);
  refused_publication(std::filesystem::path(tmp)/"reject-reserve",CounterActionV1::Reserve);
  exercise(tmp);
  contracts(tmp);
  pressure(tmp,Pressure::Incoming);
  pressure(std::filesystem::path(tmp)/"working-gap",Pressure::ReportGap);
  pressure(std::filesystem::path(tmp)/"protected",Pressure::Protected);
  pressure(std::filesystem::path(tmp)/"full-amend",Pressure::Amend);
  pressure(std::filesystem::path(tmp)/"full-reserve",Pressure::Reserve);
  pressure(std::filesystem::path(tmp)/"full-submit",Pressure::Submit);
  auto full=std::filesystem::path(tmp)/"sync-failed";
  assert(std::filesystem::create_directory(full));
  pressure(full,Pressure::WriterFailed);
  const auto sealed=std::filesystem::path(tmp)/"sealed";
  assert(std::filesystem::create_directory(sealed));
  sealed_before_submit(sealed);
  std::filesystem::remove_all(tmp);
}
