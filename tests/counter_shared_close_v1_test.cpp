#ifdef NDEBUG
#undef NDEBUG
#endif
#include "in_memory_execution_fixture.hpp"
#include "ctp_protocol_fixture_v1.hpp"
#include "counter_audit_fixture_v1.hpp"
#include <cstdlib>

namespace {
using namespace gtrader::execution_projection;
using namespace gtrader::execution_projection::counter;
using Step=BusinessStepV1;
using Bridge=ContinuousCounterV1<CtpProtocol>;
using Risk=CounterPositionRiskV1;
using F=CtpFixture;

void ready(Bridge& bridge,const Scope& scope,U first_event) {
  assert(bridge.connect(11) && bridge.login(11,F::login()));
  Request request{Query::Instrument,11,1};
  auto instrument=F::instrument();
  assert(bridge.query(request) && bridge.page({request,true,0},&instrument));
  assert(bridge.activate({scope,7,11,first_event,true}) && bridge.subscribe());
}

void exercise(const std::filesystem::path& archive,Offset offset,bool conflict=false) {
  const bool today=offset==Offset::CloseToday;
  const auto flag=today ? THOST_FTDC_OF_CloseToday : THOST_FTDC_OF_CloseYesterday;
  const auto b=F::binding();
  BusinessGroupConfigV1 c{{1,99,7,11},{},{5,{}},{7,99,99,11,5},95,12,32};
  BusinessPartitionV1 p{b.scope,gtrader::test::MemoryFixture{}.strategy,b.reference,
                        902,1,802,602,8,91,43,1,{}};
  p.order_capacity=p.strategy.max_sequence=2;
  c.active_slots=4;
  c.partitions.push_back(p);
  ++p.order;
  ++p.plan;
  ++p.reservation;
  ++p.scope.partition_key;
  p.scope.feed_partition=p.strategy.source.partition=4;
  p.strategy.intent_id_base=300;
  c.partitions.push_back(p);
  const MemoryBusinessGroupV1::Replay::Funding terms{c.group,10,b.reference.currency,90000,100,2};
  // Both strategies buy to close the same six short lots. The other date
  // has ample inventory but an explicit SHFE offset cannot consume it.
  const Risk::Initial opening{3,2,6,6};
  std::array<CounterRoutesV1::Route,2> routes{{{b,4,8,offset,opening},{b,4,8,offset,opening}}};
  routes[1].binding.scope=p.scope;
  std::filesystem::create_directories(archive);
  CounterAuditFixtureV1 log(c.group,archive);
  auto group=CounterRoutesV1::start(c,{c.group,20241128,1,90},{3,1ULL<<30,18,100},
                                   {&terms,1},archive/"primary",routes,1,log.journal);
  assert(group);
  auto* a=group->attach<CtpProtocol>(0);
  auto* z=group->attach<CtpProtocol>(1);
  assert(a && z && &a->positions()==&z->positions());
  ready(*a,b.scope,701);
  ready(*z,p.scope,801);
  const auto check=[&](U lots,U frozen) {
    const Risk::Buckets expected=today ? Risk::Buckets{lots,6,frozen,0} : Risk::Buckets{6,lots,0,frozen};
    assert(z->positions().position(Direction::Short)==expected);
    assert((z->positions().position(Direction::Long)==Risk::Buckets{3,2}));
    assert(!z->positions().frozen());
  };
  check(6,0);
  Ticket first{},second{};
  assert(a->depth({11,1,103,104},F::depth(),105,105,first)==Step::Reserved);
  check(6,4);
  assert(z->submit(first,Id("000001"),106)==Step::Refused);
  assert(a->submit(first,Id("000001"),106)==Step::Submitted);
  F::check_insert(a->protocol(),offset);
  assert(z->depth({11,1,105,106},F::depth(),107,107,second)==Step::Observed && !second.order);
  assert(group->owner().exposure(10)->held==4);
  check(6,4);

  auto order=F::order("000001"," 001",State::Working,0);
  order.CombOffsetFlag[0]=flag;
  assert(a->order(11,order,108)==Outcome::Applied);
  auto fill=F::trade("000001"," 001","F1",1);
  fill.OffsetFlag=flag;
  assert(a->trade(11,fill,109)==Outcome::Applied);
  assert(z->cancel(first,900,110)==Step::Refused);
  assert(a->cancel(first,900,110)==Step::CancelRequested);
  F::check_cancel(a->protocol()," 001");
  order=F::order("000001"," 001",State::Cancelled,1);
  order.CombOffsetFlag[0]=flag;
  assert(a->order(11,order,111)==Outcome::Applied);
  check(5,3);
  assert(!a->confirm(first,{703,1,4,true,false}));
  auto late=F::trade("000001"," 001","F2",1);
  late.OffsetFlag=flag;
  assert(a->trade(11,late,112)==Outcome::Applied);
  assert(a->trade(11,late,113)==Outcome::Duplicate);
  assert(!a->confirm(first,{703,1,4,true,true}));
  assert(!z->confirm(first,{704,2,5,true,true}));
  check(4,2);
  assert(a->confirm(first,{704,2,5,true,true}));
  check(4,0);
  // Only the position hold was reconciled. The owner still retains two
  // unfilled lots of cash risk when the second strategy reserves four.
  assert(group->owner().exposure(10)->held==2);
  assert(z->depth({11,2,112,113},F::depth(),114,114,second)==Step::Reserved);
  assert(first.order!=second.order && first.issuer!=second.issuer);
  assert(z->submit(second,Id("000001"),115)==Step::Refused);
  assert(z->submit(second,Id("1"),115)==Step::Refused);
  assert(z->submit(second,Id("000002"),115)==Step::Submitted);
  F::check_insert(z->protocol(),offset);
  order=F::order("000002"," 002",State::Working,0);
  order.CombOffsetFlag[0]=flag;
  assert(z->order(11,order,116)==Outcome::Applied);
  if (!conflict) {
    log.verify(group->owner(),{&c,1},routes,{&terms,1},2);
    return;
  }
  // A sibling cannot consume the same session's execution a second time
  // under its own valid order reference and system ID.
  auto collision=F::trade("000002"," 002","F1",1);
  collision.OffsetFlag=flag;
  assert(z->trade(11,collision,117)==Outcome::Frozen);
  check(4,4);
  const auto cash=group->owner().exposure(10);
  assert(cash && cash->held==6 && cash->filled==2 && cash->commission==4);
  log.verify(group->owner(),{&c,1},routes,{&terms,1},2,true);
}
}

int main() {
  char tmp[]="/tmp/counter-shared-close-XXXXXX";
  assert(mkdtemp(tmp));
  const std::filesystem::path root(tmp);
  exercise(root/"today",Offset::CloseToday);
  exercise(root/"yesterday",Offset::CloseYesterday);
  exercise(root/"conflict",Offset::CloseToday,true);
  std::filesystem::remove_all(root);
}
