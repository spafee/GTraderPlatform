#ifdef NDEBUG
#undef NDEBUG
#endif
#include "counter_routes_fixture_v1.hpp"
#include <gtrader/execution_projection/counter_routes_v1.hpp>
#include <cassert>
#include <cstdio>
#ifdef GTRADER_COUNTER_CONTENTION_LOAD
#include "../applications/continuous_sim/timing_v2.hpp"
#endif

namespace {
using namespace gtrader::execution_projection;
using namespace gtrader::execution_projection::counter;
using Replay=MemoryBusinessGroupV1::Replay;
using Step=BusinessStepV1;
using F=IbkrFixture;
using Bridge=ContinuousCounterV1<IbkrProtocol>;
using Fixture=RouteFixtureV1<F>;
using Path=std::filesystem::path;

struct Lane {
  Bridge* bridge{};
  IbkrProtocol::Contract contract;
  Id account;
  void start(CounterRoutesV1& group,const Binding& b,U i) {
    bridge=group.attach<IbkrProtocol>(i);
    assert(bridge && bridge->connect(11));
    auto login=F::login();
    login.managed_account=account=b.investor;
    login.contract.local_symbol=b.contract;
    login.contract.con_id+=int(b.scope.instrument_id-99);
    contract=login.contract;
    auto instrument=F::instrument();
    instrument.contract=contract;
    Request q{Query::Instrument,11,1};
    assert(bridge->login(11,login) && bridge->query(q) && bridge->page({q,true,0},&instrument));
    assert(bridge->activate({b.scope,7,11,100000+i*100000,true}) && bridge->subscribe());
  }
  Step admit(U sequence,U reference,U& now) {
    Ticket t{};
    now+=3;
    const auto result=bridge->depth({11,sequence,now-2,now-1},F::depth(),now,now,t);
    if (result!=Step::Reserved) {
      assert(!t.order);
      return result;
    }
    const auto r=Fixture::reference(reference);
    assert(bridge->submit(t,r,++now)==Step::Submitted);
    const auto& input=bridge->protocol().input;
    assert(input.account==account && input.contract==contract && input.order_ref==r);
    return result;
  }
  void complete(U reference,U& now) {
    const auto r=Fixture::reference(reference);
    auto ack=F::order(r.view(),r.view(),State::Working,0);
    ack.terms.account=account;
    ack.terms.contract=contract;
    assert(bridge->order(11,ack,++now)==Outcome::Applied);
    auto fill=F::trade(r.view(),r.view(),r.view(),4);
    fill.account=account;
    fill.contract=contract;
    assert(bridge->trade(11,fill,++now)==Outcome::Applied);
    assert(bridge->trade(11,fill,++now)==Outcome::Duplicate);
  }
};

// Equal native numbers are intentional across accounts. Within an account
// the eight strategies share the same native session and the same cash.
constexpr U per_account=8,accounts=2,bindings=accounts*per_account;
std::vector<CounterRoutesV1::Route> configure(BusinessGroupConfigV1& c,U capacity) {
  std::vector<CounterRoutesV1::Route> routes;
  c.partitions.clear();
  for (U i=0;i<bindings;++i) {
    const auto account=i/per_account;
    auto b=F::binding();
    auto& s=b.scope;
    s.account_id=b.reference.book.account_id=10+account;
    s.book_id=b.reference.book.book_id=300+account;
    s.instrument_id=b.reference.instrument.instrument_id=99+i%2;
    if (i%2) b.contract=Id("ESH5");
    s.partition_key+=i;
    s.feed_partition+=i;
    b.investor=b.cash_account=Fixture::reference(1+account,"DU");
    auto p=route_partition(b,i,capacity);
    p.limit=capacity*per_account*4;
    c.partitions.push_back(p);
    routes.push_back({b,4,0});
  }
  return routes;
}

void contend(const Path& root) {
  constexpr U waves=64,capacity=waves+1,lots=waves*per_account*4;
  BusinessGroupConfigV1 c{{1,99,7,11},{},{5,{}},{7,99,99,11,5},95,12,32};
  auto routes=configure(c,capacity);
  std::vector<Replay::Funding> funds;
  for (U i=0;i<accounts;++i)
    funds.push_back({c.group,10+i,c.partitions.front().reference.currency,(lots+4*i)*102,100,2});
  c.active_slots=bindings*capacity;
  c.memory_budget_bytes=256ULL<<20;
  const auto start=[&]() {
    return CounterRoutesV1::start(c,{c.group,20241128,1,90},{2,1ULL<<30,18,4096},
                                  funds,root/"overlap",routes);
  };
  const auto query_rows=routes.front().query_rows;
  routes.front().query_rows=SIZE_MAX;
  assert(!start());
  routes.front().query_rows=query_rows;
  routes.front().history.amendments=SIZE_MAX;
  assert(!start());
  routes.front().history.amendments=SIZE_MAX/8;
  assert(!start());
  routes.front().history={};
  auto group=start();
  assert(group);
  std::array<Lane,bindings> lanes;
  for (U i=0;i<bindings;++i) lanes[i].start(*group,routes[i].binding,i);
  assert(&lanes[0].bridge->positions()==&lanes[2].bridge->positions());
  assert(&lanes[0].bridge->positions()!=&lanes[1].bridge->positions());
  assert(&lanes[0].bridge->positions()!=&lanes[per_account].bridge->positions());
  const auto& owner=group->owner();
  U now=100;
  gtrader::runtime::HotPathIoScopeV1 hot;
  for (U seq=1;seq<=waves;++seq)
    for (U i=0;i<bindings;++i)
      assert(lanes[i].admit(seq,(seq-1)*per_account+i%per_account+1,now)==Step::Reserved);
  // Account 10 has physical slots and lot quota but insufficient money.
  // The remaining 408 minor units in account 11 can be spent exactly once.
  assert(owner.status(0)->active==waves*bindings && owner.status(0)->available_slots==bindings);
  assert(owner.exposure(10)->held==lots && !owner.exposure(10)->available);
  assert(owner.exposure(11)->held==lots && owner.exposure(11)->available==408);
  for (U i=0;i<bindings;++i)
    assert(lanes[i].admit(capacity,1+waves*per_account,now)==
           (i==per_account ? Step::Reserved : Step::Observed));
  assert(owner.status(0)->active==waves*bindings+1);
  assert(owner.exposure(11)->held==lots+4 && !owner.exposure(11)->available);
  // Deliver in reverse order while reusing the same external IDs between accounts.
  lanes[per_account].complete(1+waves*per_account,now);
  for (U seq=waves;seq;--seq)
    for (U i=bindings;i-->0;)
      lanes[i].complete((seq-1)*per_account+i%per_account+1,now);
  assert(!owner.status(0)->active && !group->evidence_lost());
  for (U i=0;i<accounts;++i) {
    const auto x=owner.exposure(10+i);
    assert(x && !x->held && !x->available && x->filled==lots+i*4 &&
           x->commission==2*x->filled && x->used_margin==100*x->filled);
    for (U j=0;j<2;++j) {
      const U filled=lots/2+(j?0:i*4);
      const auto& position=lanes[per_account*i+j].bridge->positions().position(Direction::Long);
      assert(position.today==filled && !position.yesterday && !position.pending_open &&
             owner.position(10+i,7,99+j)==std::int64_t(filled));
    }
  }
  std::printf("accounts=%llu strategies=%llu contracts_per_account=2 peak_in_flight=%llu\n",
              (unsigned long long)accounts,(unsigned long long)bindings,
              (unsigned long long)(bindings*waves+1));
}

#ifdef GTRADER_COUNTER_CONTENTION_LOAD
// A single independent feed drives every account, contract and strategy.
// Hold a full 1024 submitted orders before delivering the oldest response.
bool timed(const Path& root,bool full) {
  const U rounds=full ? 200000/bindings : 70;
  constexpr U window=64*bindings;
  const U quantity=rounds*per_account*4;
  const Scenario scene{accounts,4,2,rounds,1,2,250,20241128,20241128,64,0,
                       full ? 500000ULL : window,8192,0};
  auto c=layout(scene);
  auto routes=configure(c,rounds);
  auto funds=balances(c,scene);
  for (auto& f:funds) f.opening_balance=quantity*102;
  c.memory_budget_bytes=scene.memory();
  c.prefault_rows=4*scene.count();
  c.coalesce_archive=true;
  // Use the same writer CPU budget as the other paced order feeds.
  Placement placement(full,2);
  auto group=CounterRoutesV1::start(c,{c.group,20241128,1,90},{2,scene.memory(),18,scene.count()},
                                     funds,root/"stream",routes);
  assert(group);
  std::array<Lane,bindings> lanes;
  for (U i=0;i<bindings;++i) lanes[i].start(*group,routes[i].binding,i);
  const auto& owner=group->owner();
  QuoteFeed feed(scene,c,1,1);
  const auto number=[](U i){return (i/bindings)*per_account+i%per_account+1;};
  const auto published=owner.published(7);
  std::vector<U> ids(scene.count());
  U done=0,now=0;
  placement.producer();
  feed.publish(full ? scene.interval_us : 0,placement.dedicated_feed(),placement.sibling_feed());
  placement.enter();
  const auto scheduling_start=owner_scheduling();
  for (U i=0;i<scene.count();++i) {
    const U j=i%bindings;
    if (!feed.arrived(i)) {
      group->warm_next(j);
      // The previous response can finish almost a full period before A.
      // Refresh only owner-private storage while waiting for publication.
      U spins=0;
      while (!feed.arrived(i)) {
        if (++spins%1024==0) group->warm_next(j);
        relax_cpu();
      }
    }
    gtrader::runtime::HotPathIoScopeV1 hot;
    auto& lane=lanes[j];
    auto& gateway=*lane.bridge;
    const auto& q=feed.tick(i);
    now=q.receive_time_ns+1;
    Ticket t{};
    const auto begin=elapsed_ns();
    assert(gateway.depth({11,q.sequence,q.exchange_time_ns,q.receive_time_ns},
                         F::depth(),now,now,t)==Step::Reserved);
    const auto reference=Fixture::reference(number(i));
    assert(gateway.submit(t,reference,++now)==Step::Submitted);
    const auto sent=elapsed_ns();
    const auto& r=gateway.protocol().input;
    assert(r.account==lane.account && r.order_ref==reference && r.order_id==int(number(i)) &&
           r.contract==lane.contract && r.action==Id("BUY") && r.order_type==Id("LMT") &&
           r.total==4 && r.limit==25);
    feed.record(i,begin,sent,elapsed_ns());
    assert(gateway.latest() && *gateway.latest()==q);
    ids[i]=t.order;
    if (i+1-done==window) {
      if (!done) assert(owner.status(0)->active==window);
      lanes[done%bindings].complete(number(done),now);
      ++done;
    }
  }
  {
    gtrader::runtime::HotPathIoScopeV1 hot;
    while (done<scene.count()) {
      lanes[done%bindings].complete(number(done),now);
      ++done;
    }
  }
  const auto scheduling_end=owner_scheduling();
  placement.leave();
  report_owner_scheduling(scheduling_start,scheduling_end);
  const auto final=owner.published(7);
  assert(final==published+4*scene.count());
  assert(!owner.status(0)->active && owner.status(0)->available_slots==scene.capacity() &&
         !owner.status(0)->denials);
  for (const auto& f:funds) {
    const auto x=owner.exposure(f.account);
    assert(x && x->filled==quantity && x->commission==2*quantity && x->used_margin==100*quantity &&
           !x->held && !x->available);
    for (U k:{99,100}) assert(owner.position(f.account,7,k)==std::int64_t(quantity/2));
  }
  auto seal=std::async(std::launch::async,[&,source=owner.source(7).value()] {
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(60);
    while (source.progress().local.confirmed<final) {
      assert(std::chrono::steady_clock::now()<deadline);
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return source.copy(root/"copy");
  }).get();
  assert(seal && seal->cut.attempted==final);
  group.reset();
  Replay::BudgetPool pool(scene.memory());
  auto replay=Replay::open(c,root/"copy",*seal,&pool);
  assert(replay);
  replay->advance(UINT64_MAX);
  assert(replay->complete() && !replay->difference());
  for (const auto& f:funds) {
    const Replay::Cash expected{final,quantity,0,quantity*100,0,quantity*100,0,quantity*2,0};
    assert(replay->funds(f)==expected);
  }
  const auto lines=replay->settlement_lines();
  assert(lines && lines->size()==ids.size());
  for (U i=0;i<ids.size();++i) {
    const auto& e=lines->at(i);
    const auto& route=routes[i%bindings].binding.scope;
    assert(e.original.order_id==ids[i] && e.original.account_id==route.account_id &&
           e.original.instrument_id==route.instrument_id &&
           e.original.envelope.partition_key==route.partition_key &&
           e.effective_lots==4 && e.effective_price_ticks==99);
  }
  std::cout<<"counter_contention orders="<<scene.count()<<" slots="<<scene.capacity()
           <<" accounts="<<accounts<<" strategies="<<bindings<<" contracts=2 inflight_peak="
           <<window<<" archive_gap_final=0 replay=matched"<<std::endl;
  return !full || feed.validate(true,scene,true);
}
#endif
}

int main(int argc,char** argv) {
  char tmp[]="/tmp/counter-contention-XXXXXX";
  assert(mkdtemp(tmp));
  contend(tmp);
#ifdef GTRADER_COUNTER_CONTENTION_LOAD
  assert(argc==1 || (argc==2 && Text(argv[1])=="--application-capacity"));
  const bool passed=timed(tmp,argc==2);
#else
  (void)argv;
  const bool passed=argc==1;
#endif
  std::filesystem::remove_all(tmp);
  return passed ? 0 : 1;
}
