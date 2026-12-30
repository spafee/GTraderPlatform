#pragma once
#include "tap_protocol_fixture_v1.hpp"
#include "counter_audit_fixture_v1.hpp"
#include <cstdlib>

// One account, trading session and delivery month. Only the product, its
// instrument identity and its associated strategy/quote stream differ.
inline void exercise_tap_mixed_modes() {
  using namespace gtrader::execution_projection;
  using namespace gtrader::execution_projection::counter;
  using F=TapFixture;
  using Risk=CounterPositionRiskV1;
  using Step=BusinessStepV1;
  using Bridge=ContinuousCounterV1<TapProtocol>;
  constexpr Text products[]{"NX","CX","TX"};
  constexpr Text refs[]{"000001","000002","000003"};
  constexpr Text systems[]{" 001"," 002"," 003"};
  constexpr char modes[]{ITapTrade::TAPI_CLOSE_MODE_NONE,ITapTrade::TAPI_CLOSE_MODE_OPENCOVER,
                         ITapTrade::TAPI_CLOSE_MODE_CLOSETODAY};
  constexpr char effects[]{ITapTrade::TAPI_PositionEffect_NONE,ITapTrade::TAPI_PositionEffect_COVER,
                           ITapTrade::TAPI_PositionEffect_COVER_TODAY};
  const auto base=F::binding();
  std::array<CounterRoutesV1::Route,3> routes{{
    {base,4,4,Offset::Net,{0,0,1,2,Risk::CloseRule::NetYesterdayFirst}},
    {base,4,4,Offset::Close,{0,0,1,4,Risk::CloseRule::YesterdayFirst}},
    {base,4,4,Offset::CloseToday,{0,0,4,1}}
  }};
  BusinessGroupConfigV1 cfg{{1,99,7,11},{},{5,{}},{7,99,99,11,5},95,12,32};
  cfg.active_slots=3;
  cfg.amendment_capacity=1;
  for (U i=0;i<routes.size();++i) {
    auto& b=routes[i].binding;
    b.product=Id(products[i]);
    auto& s=b.scope;
    s.instrument_id=b.reference.instrument.instrument_id=99+i;
    s.partition_key+=i;
    s.feed_partition+=i;
    cfg.partitions.push_back({s,{{1,s.feed_id,s.feed_partition,s.feed_epoch},10,300,7,s.instrument_id,
        Side::Buy,100,4,99+i,1,10},b.reference,902+i,1,802+i,602+i,12,91,43,1,{},1});
  }
  const MemoryBusinessGroupV1::Replay::Funding cash{cfg.group,10,base.reference.currency,90000,100,2};
  char tmp[]="/tmp/tap-mixed-modes-XXXXXX";
  assert(mkdtemp(tmp));
  const std::filesystem::path dir(tmp);
  auto trader=std::make_shared<TapTraderModeV1>(base.scope.tenant_id,Id("Alice"));
  const auto run=[&](bool mismatched,bool convert=false) {
    const auto archive=dir/(mismatched ? "mismatch" : convert ? "converted" : "mixed");
    std::filesystem::create_directories(archive);
    CounterAuditFixtureV1 audit(cfg.group,archive);
    auto group=CounterRoutesV1::start(cfg,{cfg.group,20241128,1,90},{3,1ULL<<30,18,100},
        {&cash,1},archive/"primary",routes,1,audit.journal);
    assert(group);
    std::array<Bridge*,3> lanes{};
    for (U i=0;i<routes.size();++i) {
      auto* g=lanes[i]=group->attach<TapProtocol>(i);
      assert(g && g->connect(11) && g->login(11,F::login()));
      auto instrument=F::instrument();
      F::set(instrument.commodity.CommodityNo,products[i]);
      F::set(instrument.contract.CommodityNo,products[i]);
      // Swap N and C, and withhold the distinct close-today capability for T.
      instrument.commodity.OpenCloseMode=modes[mismatched ? (i==1 ? 0 : 1) : i];
      const Request request{Query::Instrument,11,1};
      assert(g->query(request) && g->page({request,true,0},&instrument));
      assert(g->activate({routes[i].binding.scope,7,11,701+100*i,true,true})==!mismatched);
      if (!mismatched) assert(g->subscribe());
    }
    if (mismatched) {
      assert(!group->owner().exposure(10)->held);
      return;
    }
    std::array<Ticket,3> tickets{};
    U now=105;
    for (U i=0;i<routes.size();++i) {
      auto depth=F::depth();
      F::set(depth.Contract.Commodity.CommodityNo,products[i]);
      auto& g=*lanes[i];
      assert(g.depth({11,1,now-2,now-1},depth,now,now,tickets[i])==Step::Reserved);
      if (i) assert(g.submit(tickets[i],Id(refs[0]),++now)==Step::Refused);
      assert(g.submit(tickets[i],Id(refs[i]),++now)==Step::Submitted);
      assert(g.protocol().input.PositionEffect==effects[i] &&
             offline::read(g.protocol().input.CommodityNo)==products[i]);
      ++now;
    }
    const auto order=[&](U i,State state,U filled) {
      auto row=F::order(refs[i],systems[i],state,filled);
      F::set(row.CommodityNo,products[i]);
      row.PositionEffect=effects[i];
      return row;
    };
    const auto fill=[&](U i,Text match,U lots) {
      auto row=F::trade(refs[i],systems[i],match,lots);
      F::set(row.CommodityNo,products[i]);
      row.PositionEffect=effects[i];
      return row;
    };
    assert(group->owner().exposure(10)->held==12);
    for (U i:{2u,0u,1u}) assert(lanes[i]->order(11,order(i,State::Working,0),++now)==Outcome::Applied);
    auto& net=*lanes[0];
    assert(net.amend({tickets[0],951,1,4,99,Id(refs[0])},++now)==AmendResult::Requested);
    assert(net.protocol().amendment.ReqData.PositionEffect==ITapTrade::TAPI_PositionEffect_NONE);
    auto revised=order(0,State::Working,0);
    revised.OrderPrice=24.75;
    TapProtocol::NativeAmend ack{951,ITapTrade::APIORDER_MODIFY,revised,0};
    assert(net.amend_report(11,ack,++now)==AmendResult::Accepted);
    const auto first=fill(0,"N1",2);
    assert(net.trade(11,first,++now)==Outcome::Applied);
    assert(net.trade(11,first,++now)==Outcome::Duplicate);
    const auto& shorts=net.positions().position(Direction::Short);
    assert(shorts.today==1 && !shorts.yesterday);
    assert(lanes[1]->trade(11,fill(1,"C1",4),++now)==Outcome::Applied);
    assert(lanes[2]->trade(11,fill(2,"T1",4),++now)==Outcome::Applied);
    const auto last=fill(0,"N2",2);
    assert(net.trade(11,last,++now)==Outcome::Applied);
    assert(shorts==Risk::Buckets{});
    assert((net.positions().position(Direction::Long)==Risk::Buckets{1}));
    assert((lanes[1]->positions().position(Direction::Short)==Risk::Buckets{1}));
    assert((lanes[2]->positions().position(Direction::Short)==Risk::Buckets{0,convert ? 0U : 1U}));
    auto done=order(0,State::Filled,4);
    done.OrderPrice=revised.OrderPrice;
    const Request orders{Query::Order,11,2},trades{Query::Trade,11,3};
    assert(net.query(orders) && net.page({orders,true,0},&done));
    assert(std::get<Order>(net.rows(orders)->front()).offset==Offset::Net);
    assert(net.query(trades) && net.page({trades,true,0},&last));
    assert(std::get<Trade>(net.rows(trades)->front()).offset==Offset::Net);
    const auto ledger=group->owner().exposure(10);
    assert(ledger && ledger->filled==12 && !ledger->held && ledger->commission==24);
    if (convert) {
      // The historical audit must not depend on the current preference.
      assert(trader->select(base.scope.tenant_id,trader->id(),TapTraderModeV1::Mode::OpenClose));
    }
    audit.verify(group->owner(),{&cfg,1},routes,{&cash,1},4);
  };
  run(true);
  run(false);
  // One trader selects direction-only input for all three products.
  assert(trader->select(base.scope.tenant_id,trader->id(),TapTraderModeV1::Mode::Net));
  for (auto& r:routes) r.trader=trader;
  routes[1].offset=routes[2].offset=Offset::Open;
  routes[2].initial.short_yesterday=0;
  run(false,true);
  std::filesystem::remove_all(dir);
}
