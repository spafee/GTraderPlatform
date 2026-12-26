#include "../applications/continuous_sim/lifecycle_v2.hpp"

namespace {
// A rejection clears the venue reservation but cannot close the owner's
// provisional hold. Verify the cold proof rejects that incomplete cut.
void unresolved_cut(const Fact& order) {
  const Scenario s{1,1,1,1,1,2,0,20241128,20241128,1,1};
  const auto c=layout(s);
  const auto& scope=c.partitions.front().scope;
  End venue(scope,2,1,6);
  const auto channel=venue.activate(venue.cut().value(),1,0,1);
  const Fact rejected{0,MemoryRouteKindV1::Rejected,order.plan,1,2,2};
  require(channel && venue.try_command(*channel,1,scope,order,{101,102,103,10},104)
              ==CounterDispatchV1::Applied &&
          venue.try_report(scope,rejected)==CounterDispatchV1::Applied &&
          venue.revoke(*channel),"rejected receiver fixture");
  const auto history=venue.history().value();
  require(!history.cut.reserved && !history.cut.position,"rejected receiver order");
  std::vector<R::AccountCut> accounts;
  std::vector<R::PositionCut> positions;
  std::vector<R::OrderCut> orders;
  bool refused=false;
  try {
    mixed_proof(c,balances(c,s),3,{&history,1},accounts,positions,orders);
  } catch (const std::runtime_error&) {
    refused=true;
  }
  require(refused,"rejected cut cleared a hold");
}

void multiple_pending(const Path& dir) {
  const Scenario s{1,1,1,12,1,2,0,20241128,20241128,6,1};
  const auto c=layout(s);
  const auto& p=c.partitions.front();
  const auto funding=balances(c,s);
  auto owner=S::start(c,{c.group,s.day,1,100},{2,1ULL<<24,18,1},funding,dir/"primary");
  End venue(p.scope,p.limit,s.rounds,6*s.rounds);
  const auto channel=venue.activate(venue.cut().value(),1,0,1);
  require(owner && channel,"mixed setup");
  Lifecycle state;
  U observed=0,cancels=0,corrections=0;
  const auto observe=[&](const auto& event) {
    if constexpr (std::is_same_v<std::remove_cvref_t<decltype(event)>,Fact>) {
      if (event.kind==MemoryRouteKindV1::CancelRequest) ++cancels;
      else ++observed;
    } else {
      require(event.replacement && event.replacement->price_ticks==99,"price revision");
      ++corrections;
    }
  };
  std::array<S::Handle,6> handles{};
  std::array<Fact,6> orders{};
  for (U base=0;base<s.rounds;base+=s.depth) {
    runtime::HotPathIoScopeV1 hot;
    for (U i=0;i<s.depth;++i) {
      const auto t=101+10*(base+i);
      const Quote q{p.strategy.source,base+i+1,7,99,t,t+1,{2,1,20241128},98,99,2,4};
      require(owner->quote(0,q,t+2,t+2,handles[i])==B::Reserved &&
              owner->submit(handles[i],t+3,orders[i])==B::Submitted &&
              venue.try_command(*channel,1,p.scope,orders[i],{t,t+1,t+2,10},t+3)
                  ==CounterDispatchV1::Applied,"concurrent admissions");
    }
    require(owner->status(0)->active==s.depth && owner->exposure(10)->held==2*s.depth,
            "depth or risk");
    // Report in reverse submission order. Execution source sequences are
    // receiver-local and must not come from quote_sequence or the slot ID.
    for (U j=s.depth;j>0;--j) {
      auto i=j-1;
      mixed_report(*owner,venue,*channel,1,p,handles[i],orders[i],100+10*(base+s.depth),
                   base+i,state,observe);
    }
    require(!owner->status(0)->active && !owner->exposure(10)->held,"slot reuse");
  }
  require(state.reports==22 && observed==22 && cancels==2 && corrections==2 &&
          state.cancel_refused==2 &&
          state.duplicates==2 && state.cancelled==2 && state.late==2 &&
          state.replaced==2 && venue.revoke(*channel),"mixed event counts");
  const auto history=venue.history().value();
  unresolved_cut(history.facts().front());
  auto source=owner->source(c.group.generation).value();
  std::async(std::launch::async,[&] {
    const auto tip=source.progress().published;
    auto origin=source.copy(dir/"origin"),local=source.copy(dir/"local");
    require(origin && local && tip==origin->cut.attempted,"copy mixed history");
    R::BudgetPool pool(1ULL<<23);
    auto replay=source.verify(dir/"local",*local,tip,pool);
    require(bool(replay),"verify mixed history");
    replay->advance(UINT64_MAX);
    std::vector<R::AccountCut> accounts;
    std::vector<R::PositionCut> positions;
    std::vector<R::OrderCut> expected;
    mixed_proof(c,funding,tip,{&history,1},accounts,positions,expected);
    R::Reconciliation proof{*origin,c.group.generation,s.day,accounts,positions,expected,{&history,1}};
    require(expected.size()==s.rounds && history.cut.position==24 &&
            positions.at(0).lots==24 && accounts.at(0).cash.available==capital-24*102 &&
            expected.at(1).balance.cancelled && expected.at(5).balance.notional_ticks==198 &&
            replay->reconcile(proof).complete,"mixed economic reconciliation");
    expected.at(5).balance.notional_ticks=200;
    require(!replay->reconcile(proof).complete,"uncorrected price accepted");
  }).get();
}
} // namespace

int main() try {
  char name[]="/tmp/lifecycle-v2-XXXXXX";
  require(mkdtemp(name)!=nullptr,"test directory");
  const Path dir(name);
  require(std::filesystem::create_directory(dir/"mixed"),"mixed directory");
  multiple_pending(dir/"mixed");
  exercise_lifecycle(dir);
  std::filesystem::remove_all(dir);
  return 0;
} catch (const std::exception& e) {
  std::cerr<<e.what()<<'\n';
  return 1;
}
