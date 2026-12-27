#ifdef NDEBUG
#undef NDEBUG
#endif
#include "counter_routes_fixture_v1.hpp"
#include "counter_audit_fixture_v1.hpp"
#include <gtrader/execution_projection/counter_cut_v1.hpp>
#include <cassert>
#include <filesystem>
#include <future>
#include <tuple>

namespace {
using namespace gtrader::execution_projection;
using namespace gtrader::execution_projection::counter;
using Replay=MemoryBusinessGroupV1::Replay;
using Step=BusinessStepV1;
using Change=gtrader::execution::ExecutionCorrectionV2;
using Path=std::filesystem::path;

template<class F> struct Lane {
  using Fixture=RouteFixtureV1<F>;
  using Protocol=typename F::Protocol;
  Fixture fixture;
  typename Fixture::Bridge* bridge{};
  Ticket a{},b{};
  std::size_t index{};
};

void independent_fix_inputs() {
  RouteFixtureV1<FixRouteFixture> first,other;
  const auto before=other.snapshot(47);
  const std::string saved(before);
  for (U seq:{9u,10u,1000000u,1u,999u,1000u}) {
    const auto bytes=first.snapshot(seq);
    const auto fresh=FixRouteFixture::inbound("W",seq,{{262,"1"},{55,"ESZ4"},
      {167,"FUT"},{207,"XCME"},{268,"2"},{269,"0"},{270,"24.5"},{271,"2"},
      {269,"1"},{270,"24.75"},{271,"4"}});
    assert(bytes==fresh.view() && before==saved && bytes.data()!=before.data());
    const fix::View decoded(bytes);
    assert(decoded.valid() && decoded.get(34)==std::to_string(seq) && decoded.count(269)==2);
  }
}

constexpr U first(std::size_t i) { return 10000+100*i; }
constexpr U cancel_id(std::size_t i) { return 8000+i; }

// The second order's provisional 4 @ 99 is independently revised to 3 @ 98.
Change replace(const BusinessPartitionV1& p,U order,std::size_t index) {
  const auto& s=p.scope;
  const U id=20000+index,trade=first(index)+3;
  return {id,s.tenant_id,s.venue_id,p.correction_producer,p.correction_epoch,1,id,trade,
    {s.tenant_id,s.venue_id,s.venue_session_id,trade},0,1,gtrader::execution::CorrectionKindV2::Replace,
    {s.tenant_id,p.correction_producer,s.partition_key,p.correction_epoch,id},
    {s.tenant_id,s.producer_id,s.partition_key,s.epoch,trade},
    gtrader::contracts::ReplacementTradeV2{s.account_id,s.instrument_id,Side::Buy,order,1,3,98}};
}

Replay::Cash expected(const Replay::Funding& f,U ordinal,U filled,U held) {
  const auto fee=f.fee_per_lot,margin=f.margin_per_lot;
  return {ordinal,filled,held,f.opening_balance-filled*fee,
          f.opening_balance-(filled+held)*(margin+fee),
          filled*margin,held*margin,filled*fee,held*fee};
}

void check(const auto& lane,const Replay::Funding& f,const Scope& s,U filled,U held,U pending) {
  const auto& g=*lane.bridge;
  auto x=g.owner().exposure(s.account_id);
  auto cash=expected(f,0,filled,held);
  assert(g.stage()==Stage::Ready && x && x->held==held && x->filled==filled &&
         x->commission==cash.commission && x->used_margin==cash.used_margin &&
         x->frozen_margin==cash.frozen_margin && x->frozen_fees==cash.frozen_commission &&
         x->available==cash.available);
  assert(g.owner().position(s.account_id,s.venue_id,s.instrument_id)==std::int64_t(filled));
  const auto& longs=g.positions().position(Direction::Long);
  assert(longs.today==filled && !longs.yesterday && longs.pending_open==pending);
}

// Independent fixture receipts before the correction stream. The raw venue
// has no working order after cancellation. The owner retains the late window.
FencedCounterV1::History receipt(const BusinessPartitionV1& p,std::size_t i,U count) {
  using Kind=MemoryRouteKindV1;
  const auto& s=p.scope;
  auto plan=[&](U offset,U sequence) -> gtrader::ems::RoutePlanV1 {
    return {p.plan+offset,p.strategy.intent_id_base+sequence,s.tenant_id,s.account_id,
      p.order+offset,p.revision,p.reservation+offset,s.venue_id,s.instrument_id,4,
      p.reservation+offset,Side::Buy,100,s.venue_session_id};
  };
  auto a=plan(0,1),b=plan(count,2);
  const U id=first(i),cancel=cancel_id(i);
  const Fact facts[]{
    {0,Kind::Submit,a,1,0,a.plan_id,0,0,4},
    {0,Kind::Submit,b,2,0,b.plan_id,0,0,4},
    {0,Kind::Accepted,b,2,2,id},
    {0,Kind::Accepted,a,1,3,id+1},
    {0,Kind::Fill,a,1,4,id+2,id+2,0,1,99},
    {0,Kind::Fill,b,2,5,id+3,id+3,0,4,99},
    {0,Kind::CancelRequest,a,1,0,cancel,0,cancel},
    {0,Kind::Cancelled,a,1,6,id+4,0,cancel,3},
    {0,Kind::Fill,a,1,7,id+5,id+5,0,1,99}};
  auto venue=FencedCounterV1::inspect_archive(s,p.limit,1,90,1000,facts);
  assert(venue);
  auto history=venue->history();
  assert(history && history->cut.inspection_only && history->cut.position==6 &&
         history->cut.orders==2 && !history->cut.reserved);
  return *history;
}

void audit(const ContinuousTradingV1::Source& source,const Path& dir,
           const BusinessGroupConfigV1& config,std::span<const Replay::Funding> funding) {
  const auto tip=source.progress().published;
  auto origin=source.copy(dir/"origin"),copy=source.copy(dir/"copy");
  assert(origin && copy && tip==origin->cut.attempted);
  Replay::BudgetPool pool(1ULL<<28);
  auto replay=source.verify(dir/"copy",*copy,tip,pool,1ULL<<27);
  assert(replay && replay->complete());
  std::vector<Replay::AccountCut> accounts;
  std::vector<Replay::PositionCut> positions;
  std::vector<Replay::OrderCut> orders;
  std::vector<FencedCounterV1::History> receipts;
  const auto count=funding.size();
  auto lines=replay->settlement_lines();
  auto sequence=replay->execution_sequence();
  assert(lines && sequence && lines->size()==3*count && sequence->size()==lines->size());
  for (std::size_t i=0;i<count;++i) {
    const auto& p=config.partitions[i];
    const auto& s=p.scope;
    const auto& terms=funding[i];
    const auto cash=expected(terms,tip,5,3);
    assert(replay->funds(terms)==cash);
    accounts.push_back({terms,cash,5});
    positions.push_back({s.account_id,s.venue_id,s.instrument_id,5});
    orders.push_back({s.account_id,s.venue_id,s.instrument_id,p.order,p.reservation,
        p.strategy.intent_id_base+1,{0,2,2,198,cancel_id(i),2,true,true,true}});
    orders.push_back({s.account_id,s.venue_id,s.instrument_id,p.order+count,p.reservation+count,
        p.strategy.intent_id_base+2,{0,3,1,294,0,3,true,true}});
    receipts.push_back(receipt(p,i,count));
    for (U round=0;round<3;++round) {
      const auto n=round*count+i;
      const auto& line=lines->at(n);
      const auto& trade=line.original;
      const bool changed=round==1;
      const U event=first(i)+(round==2 ? 5 : 2+round);
      assert(sequence->at(n)==n+1 && line.source_epoch==s.epoch &&
             trade.envelope.producer_id==s.producer_id && trade.envelope.partition_key==s.partition_key &&
             trade.execution_id==event && trade.envelope.event_id==event &&
             trade.account_id==s.account_id && trade.instrument_id==s.instrument_id &&
             trade.venue_id==s.venue_id && trade.venue_session_id==s.venue_session_id &&
             trade.order_id==p.order+(changed ? count : 0) && trade.side==Side::Buy &&
             trade.quantity_lots==(changed ? 4u : 1u) && trade.price_ticks==99 &&
             line.effective_lots==(changed ? 3u : 1u) && line.effective_price_ticks==(changed ? 98 : 99) &&
             line.correction.has_value()==changed);
      if (changed) assert(line.correction->tie()==replace(p,trade.order_id,i).tie());
    }
  }
  Replay::Reconciliation proof{*origin,config.group.generation,20241128,accounts,positions,orders,receipts};
  const auto match=replay->reconcile(proof);
  assert(match.complete && match.compared==9*count);
  // A stale price, foreign cash or an omitted venue must fail independently.
  orders[1].balance.notional_ticks=297;
  assert(!replay->reconcile(proof).complete);
  orders[1].balance.notional_ticks=294;
  ++accounts.back().cash.commission;
  assert(!replay->reconcile(proof).complete);
  --accounts.back().cash.commission;
  proof.receivers=proof.receivers.first(count-1);
  assert(!replay->reconcile(proof).complete);
}

// Script the independent normalized account answers directly from the
// scenario. Never use the live bridge, journal rows or replay as the oracle.
void account_answers(const CounterAuditFixtureV1& files,const gtrader::runtime::ReplaySealV1& seal,
                     const Binding& b,const Replay::Funding& funding,U index,U count) {
  using Cut=CounterCutV1;
  const bool ctp=b.vendor==Vendor::Ctp,tap=b.vendor==Vendor::Tap,ib=b.vendor==Vendor::Ibkr;
  const int front=ctp ? 3 : 0,session=ctp ? 4 : 0;
  const char server=tap ? 'S' : 0;
  const Id a("000001"),z("000002"),sa=ib ? Id("1") : a,sz=ib ? Id("2") : z;
  const U conn=71+index;
  const Cut::Window window{files.manifest.scope,7,index,1,11+index,conn,13*count,
                           8001,23*count,front,session};
  const Cut::Anchor pin{b,window,seal,512,{21,22,23,24}};
  std::array<Row,2> orders{
    Order{a,sa,server,Side::Buy,Offset::Open,State::Cancelled,100,4,2,front,session},
    Order{z,sz,server,Side::Buy,Offset::Open,State::Partial,100,4,3,front,session}};
  std::array<Row,3> trades{
    Trade{tap ? Id{} : a,sa,Id("000123"),server,Side::Buy,Offset::Open,99,1},
    Trade{tap ? Id{} : z,sz,Id("000124"),server,Side::Buy,Offset::Open,98,3},
    Trade{tap ? Id{} : a,sa,Id("000125"),server,Side::Buy,Offset::Open,99,1}};
  Position p{};
  p.direction=Direction::Long;
  p.lots=5;
  if (ctp || tap) p.today=5;
  const std::array<Row,1> positions{p};
  Funds funds{};
  funds.currency=Id(b.reference.currency.code);
  funds.group=b.currency_group;
  funds.available=expected(funding,0,5,3).available;
  const std::array<Row,1> cash{funds};
  std::array<Cut::Answer,4> answers{{
    {b,window,{{Query::Order,conn,21},true,0},2,true,orders},
    {b,window,{{Query::Trade,conn,22},true,0},3,true,trades},
    {b,window,{{Query::Position,conn,23},true,0},1,true,positions},
    {b,window,{{Query::Funds,conn,24},true,0},1,true,cash}}};
  auto read=[&]{return Cut::compare(pin,files.path,answers);};
  const auto ok=read();
  if (ok.status!=Cut::Status::Matched)
    std::fprintf(stderr,"account %llu difference %.*s at %llu\n",(unsigned long long)index,
                 int(ok.first.field.size()),ok.first.field.data(),(unsigned long long)ok.first.ordinal);
  assert(ok.status==Cut::Status::Matched && ok.independent_rows==7 && !ok.query_evidence);
  // Restoring the pre-correction price alone must fail even if cash matches.
  ++std::get<Trade>(trades[1]).price_ticks;
  auto stale=read();
  assert(stale.status==Cut::Status::Conflict && stale.first.field=="trade.price" &&
         stale.row==2 && stale.first.ordinal);
  --std::get<Trade>(trades[1]).price_ticks;
  ++answers[1].window.route;
  assert(read().status==Cut::Status::Unknown);
}

void run(const Path& dir) {
  std::tuple<Lane<IbkrFixture>,Lane<CqgFixture>,Lane<FixRouteFixture>
#ifdef GTRADER_COUNTER_ALL_NATIVE
    ,Lane<CtpFixture>,Lane<TapFixture>
#endif
  > lanes;
  constexpr auto count=std::tuple_size_v<decltype(lanes)>;
  const auto each=[&](auto fn){std::apply([&](auto&... lane){ (fn(lane),...); },lanes);};
  BusinessGroupConfigV1 config{{1,99,7,11},{},{5,{}},{7,99,99,11,5},95,12,32};
  config.active_slots=2*count;
  std::vector<CounterRoutesV1::Route> routes;
  std::vector<Replay::Funding> funding;
  each([&](auto& lane){
    const auto i=lane.index=routes.size();
    auto b=lane.fixture.binding(i);
    config.partitions.push_back(route_partition(b,i,2));
    funding.push_back({config.group,b.scope.account_id,b.reference.currency,90000+1000*i,100+i,2+i});
    routes.push_back({b,4,0});
  });
  CounterAuditFixtureV1 proof_file(config.group,dir);
  auto shared=CounterRoutesV1::start(config,{config.group,20241128,1,90},
      {3,1ULL<<30,18,100},funding,dir/"orders",routes,1,proof_file.journal);
  assert(shared);
  const auto& owner=shared->owner();
  shared->warm_next(0); // not yet attached
  shared->warm_next(count);
  each([&]<class F>(Lane<F>& lane){
    const auto i=lane.index;
    lane.bridge=shared->attach<typename F::Protocol>(i);
    assert(lane.bridge && &lane.bridge->owner()==&owner);
    assert(lane.fixture.start(*lane.bridge,routes[i].binding,config.group.generation,11+i,first(i)));
  });
  auto all=[&](U filled,U held,U pending){
    each([&](const auto& lane){
      check(lane,funding[lane.index],routes[lane.index].binding.scope,filled,held,pending);
    });
  };
  U now=100;
  {
    gtrader::runtime::HotPathIoScopeV1 hot;
    for (U seq:{1u,2u}) each([&](auto& lane){
      auto& t=seq==1 ? lane.a : lane.b;
      auto& g=*lane.bridge;
      const auto before=owner.published(config.group.generation);
      shared->warm_next(lane.index);
      shared->warm_next(lane.index);
      assert(owner.published(config.group.generation)==before && !t.order);
      now+=3;
      assert(lane.fixture.depth(g,{11+lane.index,seq,now-2,now-1},now,now,t)==Step::Reserved);
      assert(t.order==config.partitions[lane.index].order+(seq==2 ? count : 0));
      assert(lane.fixture.submit(g,t,seq,++now)==Step::Submitted && lane.fixture.received(g,seq));
    });
    assert(!owner.status(0)->available_slots);
    for (U i=0;i<count;++i) shared->warm_next(i); // all order slots occupied
    all(0,8,8);
    // Identical native references and trade ids cannot authorize a foreign ticket.
    auto& other=*std::get<1>(lanes).bridge;
    assert(other.cancel(std::get<0>(lanes).a,8000,++now)==Step::Refused);
    for (U seq:{2u,1u}) each([&](auto& lane){
      assert(lane.fixture.accept(*lane.bridge,seq,++now)==Outcome::Applied);
    });
    each([&](auto& lane){
      assert(lane.fixture.fill(*lane.bridge,1,123,1,++now)==Outcome::Applied);
      assert(lane.fixture.fill(*lane.bridge,1,123,1,++now)==Outcome::Duplicate);
    });
    all(1,7,7);
    each([&](auto& lane){assert(lane.fixture.fill(*lane.bridge,2,124,4,++now)==Outcome::Applied);});
    all(5,3,3);
    each([&](auto& lane){
      assert(lane.bridge->cancel(lane.a,cancel_id(lane.index),++now)==Step::CancelRequested);
    });
    each([&](auto& lane){
      assert(lane.fixture.cancelled(*lane.bridge,1,cancel_id(lane.index),1,++now)==Outcome::Applied);
    });
    all(5,3,3);
    each([&](auto& lane){
      assert(lane.fixture.fill(*lane.bridge,1,125,1,++now,2)==Outcome::Applied);
    });
    all(6,2,2);
    each([&](auto& lane){
      auto c=replace(config.partitions[lane.index],lane.b.order,lane.index);
      assert(lane.bridge->correct(lane.a,"000124",c,++now)==Step::Refused);
      assert(lane.bridge->correct(lane.b,"000124",c,++now)==Step::Corrected);
      assert(lane.bridge->correct(lane.b,"000124",c,++now)==Step::Replay);
      assert(lane.fixture.fill(*lane.bridge,2,124,4,++now)==Outcome::Duplicate);
    });
    all(5,3,3);
  }
  auto source=owner.source(config.group.generation).value();
  std::async(std::launch::async,[&]{audit(source,dir,config,funding);}).get();
  all(5,3,3);
  // Only explicit independent finality clears the inventory reservation.
  // Cash protection is owned separately and survives a read-only audit.
  each([&](auto& lane){
    CounterPositionRiskV1::Finality proof{first(lane.index)+5,2,7,true,false};
    assert(!lane.bridge->confirm(lane.a,proof));
    proof.late_window_closed=true;
    assert(lane.bridge->confirm(lane.a,proof) && lane.bridge->confirm(lane.a,proof));
  });
  all(5,3,1);
  const auto seal=proof_file.verify(owner,{&config,1},routes,funding,count*3);
  for (U i=0;i<count;++i) account_answers(proof_file,seal,routes[i].binding,funding[i],i,count);
  all(5,3,1);
}
}
int main() {
  independent_fix_inputs();
  char tmp[]="/tmp/counter-routes-XXXXXX";
  assert(mkdtemp(tmp));
  run(tmp);
  std::filesystem::remove_all(tmp);
}
