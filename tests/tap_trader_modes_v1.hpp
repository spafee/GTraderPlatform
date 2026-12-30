#pragma once
#include "tap_protocol_fixture_v1.hpp"
#include <gtrader/execution_projection/counter_routes_v1.hpp>
#include <cstdlib>

// Alice and Bob trade one native contract through independent strategies.
// Alice's buy-to-close must remain a close even if Bob trades direction only.
inline void exercise_tap_trader_modes() {
  using namespace gtrader::execution_projection;
  using namespace gtrader::execution_projection::counter;
  using Trader=TapTraderModeV1;
  using Risk=CounterPositionRiskV1;
  using Step=BusinessStepV1;
  using F=TapFixture;
  const auto base=F::binding();
  const auto tenant=base.scope.tenant_id;
  auto alice=std::make_shared<Trader>(tenant,Id("Alice"));
  auto bob=std::make_shared<Trader>(tenant,Id("Bob"));
  assert(alice->select(tenant,Id("Alice"),Trader::Mode::OpenClose));
  assert(bob->select(tenant,Id("Bob"),Trader::Mode::Net));
  assert(!alice->select(tenant,Id("Bob"),Trader::Mode::Net));
  assert(!bob->select(tenant+1,Id("Bob"),Trader::Mode::OpenClose));

  const Risk::Initial opening{0,0,0,4,Risk::CloseRule::NetYesterdayFirst};
  std::array<CounterRoutesV1::Route,2> routes{{
    {base,4,8,Offset::Net,opening},{base,4,8,Offset::Net,opening}
  }};
  routes[0].trader=alice;
  routes[1].trader=bob;
  BusinessGroupConfigV1 cfg{{1,99,7,11},{},{5,{}},{7,99,99,11,5},95,12,32};
  cfg.active_slots=4;
  for (U i=0;i<routes.size();++i) {
    auto& s=routes[i].binding.scope;
    s.partition_key+=i;
    s.feed_partition+=i;
    cfg.partitions.push_back({s,{{1,s.feed_id,s.feed_partition,s.feed_epoch},10,300,7,s.instrument_id,
        Side::Buy,100,4,99+100*i,4,10},base.reference,902+i,1,802+i,602+i,8,91,43,1,{},2});
  }
  const MemoryBusinessGroupV1::Replay::Funding cash{cfg.group,10,base.reference.currency,90000,100,2};
  char tmp[]="/tmp/tap-traders-XXXXXX";
  assert(mkdtemp(tmp));
  const std::filesystem::path dir(tmp);
  const auto start=[&](const auto& c,const auto& r,Text path) {
    return CounterRoutesV1::start(c,{cfg.group,20241128,1,90},{3,1ULL<<30,18,100},
                                  {&cash,1},dir/path,r,1);
  };
  // Bindings for one tenant and trader must share the same choice.
  auto duplicate=routes;
  duplicate[1].trader=std::make_shared<Trader>(tenant+1,Id("Bob"));
  assert(!start(cfg,duplicate,"wrong-tenant"));
  duplicate[1].trader=std::make_shared<Trader>(tenant,Id("Alice"));
  assert(!start(cfg,duplicate,"split-choice"));
  duplicate[1].trader=alice;
  assert(start(cfg,duplicate,"shared-choice"));

  // A second internal ID cannot be used to evade the shared inventory.
  auto alias=routes;
  auto other=cfg;
  auto& lane=other.partitions[1];
  auto& binding=alias[1].binding;
  lane.scope.instrument_id=lane.strategy.instrument=lane.reference.instrument.instrument_id=
      binding.scope.instrument_id=binding.reference.instrument.instrument_id=100;
  assert(!start(other,alias,"alias"));
  binding.product=Id("NX");
  assert(start(other,alias,"distinct"));

  // C and T both allow an opening order. They still cannot describe
  // the same trading product in one segment.
  {
    auto gross=routes;
    for (auto& route:gross) { route.initial={}; route.offset=Offset::Open; }
    auto conflicting=start(cfg,gross,"conflicting");
    assert(conflicting);
    for (U i=0;i<2;++i) {
      auto* gateway=conflicting->attach<TapProtocol>(i);
      assert(gateway && gateway->connect(11) && gateway->login(11,F::login()));
      auto instrument=F::instrument();
      instrument.commodity.OpenCloseMode=i ? 'T' : 'C';
      const Request request{Query::Instrument,11,1};
      assert(gateway->query(request) && gateway->page({request,true,0},&instrument));
      assert(gateway->activate({gross[i].binding.scope,7,11,701+100*i,true})==(i==0));
    }
  }

  auto group=start(cfg,routes,"shared");
  assert(group);
  const auto ready=[&](U i) {
    auto* g=group->attach<TapProtocol>(i);
    assert(g && g->connect(11) && g->login(11,F::login()));
    auto instrument=F::instrument();
    instrument.commodity.OpenCloseMode=ITapTrade::TAPI_CLOSE_MODE_NONE;
    const Request request{Query::Instrument,11,1};
    assert(g->query(request) && g->page({request,true,0},&instrument));
    assert(g->activate({routes[i].binding.scope,7,11,701+100*i,true}) && g->subscribe());
    return g;
  };
  auto* a=ready(0);
  auto* b=ready(1);
  assert(&a->positions()==&b->positions());
  const auto& shorts=b->positions().position(Direction::Short);
  Ticket first{},second{},blocked{};
  const auto converted=a->tap_preview(Offset::Close);
  assert(converted.reason==Trader::Reason::Allowed && converted.converted() &&
         converted.intent==Offset::Close && converted.native==Offset::Net);
  assert(b->tap_preview().reason==Trader::Reason::Allowed && !b->tap_preview().converted());
  assert(a->depth({11,1,103,104},F::depth(),105,105,first,Offset::Close)==Step::Reserved);
  assert(b->tap_preview().reason==Trader::Reason::Busy);
  assert(b->depth({11,1,105,106},F::depth(),107,107,blocked,Offset::Net)==Step::Observed);
  assert(!blocked.order && shorts.frozen_yesterday==4 && group->owner().exposure(10)->held==4);
  assert(b->withdraw_unsent(first,108)==Step::Refused);
  assert(a->withdraw_unsent(first,109)==Step::Withdrawn);
  assert(!shorts.frozen_yesterday && !group->owner().exposure(10)->held);
  assert(b->depth({11,2,109,110},F::depth(),111,111,second,Offset::Net)==Step::Reserved);
  assert(a->withdraw_unsent(first,112)==Step::Replay && shorts.frozen_yesterday==4);
  assert(a->tap_preview(Offset::Close).reason==Trader::Reason::Busy);
  assert(a->depth({11,2,111,112},F::depth(),113,113,blocked,Offset::Close)==Step::Observed);
  assert(!blocked.order && b->withdraw_unsent(second,114)==Step::Withdrawn);

  // A cancellation response alone does not close the late execution window.
  assert(a->depth({11,3,113,114},F::depth(),115,115,first,Offset::Close)==Step::Reserved);
  assert(a->submit(first,Id("000001"),116)==Step::Submitted);
  F::check_insert(a->protocol(),Offset::Net);
  auto order=F::order("000001"," 001",State::Working,0);
  order.PositionEffect=ITapTrade::TAPI_PositionEffect_NONE;
  assert(a->order(11,order,117)==Outcome::Applied);
  assert(a->cancel(first,901,118)==Step::CancelRequested);
  order=F::order("000001"," 001",State::Cancelled,0);
  order.PositionEffect=ITapTrade::TAPI_PositionEffect_NONE;
  assert(a->order(11,order,119)==Outcome::Applied);
  assert(b->tap_preview().reason==Trader::Reason::Busy);
  assert(b->depth({11,3,118,119},F::depth(),120,120,blocked,Offset::Net)==Step::Observed);
  assert(!blocked.order && !a->confirm(first,{702,0,3,true,false}) && shorts.frozen_yesterday==4);
  assert(a->confirm(first,{702,0,3,true,true}) && !shorts.frozen_yesterday);
  assert(b->depth({11,4,119,120},F::depth(),121,121,second,Offset::Net)==Step::Reserved);
  assert(b->withdraw_unsent(second,122)==Step::Withdrawn);
  group.reset();
  std::filesystem::remove_all(dir);
}
