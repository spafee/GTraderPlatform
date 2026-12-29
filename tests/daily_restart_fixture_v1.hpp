#pragma once
#include "../applications/continuous_sim/simulation_v1.hpp"
#include "../applications/continuous_sim/supervisor_v1.hpp"

namespace {
using Venue=FencedCounterV1;
using Book=RollingAccountsV1;
using Fact=MemoryRouteFactV1;
using Edit=execution::ExecutionCorrectionV2;
constexpr U opening=10000,day=20241128;
constexpr S::Limits limits{5,1ULL<<29,18,10};
constexpr S::Tariff first{41,10,day,99,100,2,1,2,7,99};
constexpr S::Tariff updated{42,10,day,99,150,4,9,6,7,99};
constexpr S::Tariff tomorrow{42,10,day+1,99,150,4,9,6,7,99};

// The independent simulated receiver survives loss of the trading owner.
// Account and position evidence is calculated from this one-lot scenario,
// never copied from the restored owner's risk or balance APIs.
struct Segment {
  Config config;
  S::Permit permit;
  S::Tariff rate;
  Path dir;
  const BusinessPartitionV1& p;
  Venue venue;
  std::array<Venue*,1> endpoints{&venue};
  Venue::Channel channel;
  S::Handle order{};
  Fact command{};
  runtime::ReplaySealV1 local{},origin{};
  R::AccountCut account{};
  R::PositionCut position{10,7,99,1};
  R::OrderCut closed{};

  Segment(Config c,U term,S::Tariff t,const Path& root,U facts=8)
      :config(std::move(c)),permit{config.group,config.partitions.front().scope.trading_day,term,100*term},
       rate(t),dir(root/std::to_string(term)),p(config.partitions.front()),venue(p.scope,p.limit,2,facts),
       channel(venue.activate(*venue.cut(),term,0,1).value()) {
    require(std::filesystem::create_directory(dir),"segment directory");
    account.terms={config.group,10,p.reference.currency,opening,rate.risk_margin,rate.reserve_fee()};
  }

  void roll(S& owner) {
    auto plan=S::prepare(config,permit,dir/"primary");
    require(plan && owner.arm(*plan,&rate) && owner.advance(permit.valid_from_ns),"switch");
  }
  void submit(S& owner,const Venue::Channel& link,U term,U seq,U start) {
    runtime::HotPathIoScopeV1 hot;
    strategy_sim::NormalizedTopOfBookV1 tick{p.strategy.source,seq,7,99,start+1,start+2,
      {2,1,std::uint32_t(p.scope.trading_day)},98,99,2,4};
    require(owner.quote(0,tick,start+3,start+3,order)==B::Reserved,"reserve");
    require(owner.submit(order,start+4,command)==B::Submitted,"submit");
    require(venue.try_command(link,term,p.scope,command,{start+1,start+2,start+3,10},start+4)
            ==CounterDispatchV1::Applied,"simulated receiver");
  }
  void fill(S& owner,U now) {
    runtime::HotPathIoScopeV1 hot;
    const U seq=command.quote_sequence;
    const Fact trade{0,MemoryRouteKindV1::Fill,command.plan,seq,seq+1,701+seq,500+seq,0,1,99};
    require(venue.try_report(p.scope,trade)==CounterDispatchV1::Applied,"receiver fill");
    require(owner.report(order,p.scope,trade,now)==B::Reported,"owner fill");
  }
  void snapshot(S& owner) {
    std::async(std::launch::async,[&,src=owner.source(config.group.generation).value()] {
      local=src.copy(dir/"copy").value();
      origin=src.copy(dir/"origin").value();
    }).get();
    attest_fill();
  }
  void attest_fill() {
    const U fee=rate.reserve_fee(),margin=rate.risk_margin;
    account.cash={origin.cut.attempted,1,0,opening-fee,opening-fee-margin,margin,0,fee,0};
    account.available_lots=p.limit;
    const auto& plan=command.plan;
    closed={10,7,99,plan.order_id,plan.reservation_id,plan.intent_id,
            {0,1,0,99,0,1,true,false,false,false,false,0}};
  }
  S::DailyArchive archive() {
    return {config,permit,{&rate,1},dir/"copy",{},local,
        {origin,config.group.generation,permit.day,{&account,1},{&position,1},{&closed,1},{}},
        endpoints,{&channel,1},dir/"origin",[this]{return origin;}};
  }

  std::unique_ptr<D> receipt(const R::BudgetPool& pool,bool lookup_only) {
    auto a=archive();
    const auto h=venue.history().value();
    a.proof.receivers={&h,1};
    auto replay=R::open(config,a.local,local,&pool);
    require(bool(replay),"reopen historical copy");
    replay->advance(UINT64_MAX);
    auto result=D::prepare_current(*replay,limits.consumer,a.local,a.proof,endpoints,
                                   a.latest,pool,65536);
    require(bool(result),"reconcile prior day");
    if (lookup_only) return result;
    Sink sink(dir);
    require(result->submit_once(sink,dir)==D::Status::Unknown,"one settlement attempt");
    require(result->resolve(sink)==D::Status::Confirmed,"confirm existing downstream receipt");
    return result;
  }
};
}
