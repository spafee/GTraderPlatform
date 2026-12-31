#include "../applications/continuous_sim/simulation_v1.hpp"
#include "../applications/continuous_sim/supervisor_v1.hpp"
#include "../applications/continuous_sim/control_evidence_v2.hpp"
#include <cstdlib>
#include <semaphore>

namespace {
using Fact=MemoryRouteFactV1;
static_assert(!std::is_copy_constructible_v<S> && !std::is_move_constructible_v<S>);
constexpr U opening=10000;
constexpr auto timeout=std::chrono::seconds(15);

void large_receipt(const Path& dir) {
  namespace fs=std::filesystem;
  require(fs::create_directory(dir),"receipt directory");
  const D::Key key{18,{1,99,1,2},10};
  D::Receipt receipt{key,std::vector<U>(190270)};
  std::vector<U> wire{18,1,99,1,2,10};
  for (U i=0;i<receipt.committed.size();++i) {
    receipt.committed[i]=(i*137U)^(i>>3U);
    wire.push_back(receipt.committed[i]);
  }
  const auto bytes=wire.size()*sizeof(U);
  const auto path=dir/"committed";
  Sink sink(dir,bytes);
  require(sink.submit(receipt,nullptr)==D::Attempt::Submitted &&
          fs::equivalent(dir/"pending",path) && fs::file_size(path)==bytes,"receipt published");
  const auto marker="settlement-v1-18-1-99-1-2-10";
  std::ofstream(dir/marker)<<marker;
  for (const auto& file:{dir/"local",dir/"origin"}) std::ofstream(file)<<"archive";
  const auto stamp=Storage::stamp(wire);
  const auto found=sink.lookup(key);
  require(found && found->key==key && found->committed==receipt.committed &&
          sink.stamp==stamp && Storage::verify_receipt(dir,stamp),"exact budget and original receipt stamp");
  require(!Sink(dir,bytes-1).lookup(key),"receipt exceeds budget by one byte");
  auto other=key;
  ++other.ordinal;
  require(!sink.lookup(other) && !sink.stamp,"wrong receipt header retains no prior stamp");
  // A whole-word mismatch must be returned to resolve() for conflict
  // detection. A torn word or an empty payload supplies no evidence.
  const U tail=receipt.committed.back()^1;
  std::fstream(path,std::ios::binary|std::ios::in|std::ios::out)
      .seekp(bytes-sizeof(U)).write(reinterpret_cast<const char*>(&tail),sizeof(U));
  const auto changed=sink.lookup(key);
  require(changed && changed->committed!=receipt.committed &&
          sink.stamp!=stamp && !Storage::verify_receipt(dir,stamp),"changed receipt tail visible");
  fs::resize_file(path,bytes-1);
  require(!sink.lookup(key) && !sink.stamp,"partial receipt word");
  fs::resize_file(path,6*sizeof(U));
  require(!sink.lookup(key),"receipt header without body");
  fs::resize_file(path,5*sizeof(U));
  require(!sink.lookup(key),"short receipt header");
}

// Stall the independent receipt lookup, after the consumer has committed.
// The deadline is only a deadlock guard. No test depends on elapsed time.
struct DelayedConsumer final:D::Consumer {
  Sink sink;
  U submits{},lookups{};
  std::binary_semaphore entered{0},resume{0};
  explicit DelayedConsumer(const Path& dir):sink(dir) {}
  D::Attempt submit(const D::Receipt& r,const D::Receipt* prior) override {
    ++submits;
    return sink.submit(r,prior);
  }
  std::optional<D::Receipt> lookup(const D::Key& key) override {
    if (++lookups==1) return {}; // first lookup has no receipt yet
    entered.release();
    if (!resume.try_acquire_for(timeout)) return D::Receipt{key,{}};
    return sink.lookup(key);
  }
};

struct Order {
  S::Handle handle{};
  Fact command{};
  Fact fill() const {
    const auto seq=command.quote_sequence;
    return {0,MemoryRouteKindV1::Fill,command.plan,seq,seq+1,701+seq,500+seq,0,1,99};
  }
};

Order dispatch(S& session,const BusinessPartitionV1& p,FencedCounterV1& venue,
               const FencedCounterV1::Channel& channel,U term,U seq,U t) {
  runtime::HotPathIoScopeV1 hot;
  strategy_sim::NormalizedTopOfBookV1 q{p.strategy.source,seq,7,99,t+1,t+2,
      {2,1,std::uint32_t(p.scope.trading_day)},98,99,2,4};
  Order order;
  require(session.quote(0,q,t+3,t+3,order.handle)==B::Reserved,"quote reservation");
  require(session.submit(order.handle,t+4,order.command)==B::Submitted,"order submission");
  require(venue.try_command(channel,term,p.scope,order.command,{t+1,t+2,t+3,10},t+4)
          ==CounterDispatchV1::Applied,"venue dispatch");
  return order;
}

void complete(S& session,const BusinessPartitionV1& p,FencedCounterV1& venue,
              const Order& order,U now) {
  runtime::HotPathIoScopeV1 hot;
  require(venue.try_report(p.scope,order.fill())==CounterDispatchV1::Applied,"venue fill");
  require(session.report(order.handle,p.scope,order.fill(),now)==B::Reported,"owner fill");
}

std::unique_ptr<D> settle(S::Source source,const Path& dir,const Config& config,
                          const R::Funding& funding,const Order& old,
                          FencedCounterV1& venue,DelayedConsumer& consumer) {
  const auto copy=source.copy(dir/"local"),origin=source.copy(dir/"origin");
  require(copy && origin,"old day copies");
  const auto tip=origin->cut.attempted;
  R::BudgetPool pool(1<<22);
  auto replay=source.verify(dir/"local",*copy,tip,pool);
  require(bool(replay),"verified replay");
  replay->advance(UINT64_MAX);
  const auto& p=config.partitions.front();
  const auto& plan=old.command.plan;
  const R::AccountCut account{funding,{tip,1,0,opening-2,opening-102,100,0,2,0},p.limit};
  const R::PositionCut position{10,7,99,1};
  const R::OrderCut closed{10,7,99,plan.order_id,plan.reservation_id,plan.intent_id,
                           {0,1,0,99,0,1,true,false,false,false,false,0}};
  const auto evidence=venue.history().value();
  const R::Reconciliation proof{*origin,config.group.generation,p.scope.trading_day,
      {&account,1},{&position,1},{&closed,1},{&evidence,1}};
  // Exactly enough storage for this evidence and its trailing stamp.
  const U size=25+14+4+18+8+23*evidence.facts().size();
  const auto encoded=control_v2::encode(config,proof,*copy,size+1);
  require(encoded.size()==size && encoded.capacity()>=size+1,"evidence with stamp");
  bool rejected=false;
  try { (void)control_v2::encode(config,proof,*copy,size); }
  catch (const std::runtime_error&) { rejected=true; }
  require(rejected,"evidence including stamp exceeds budget");
  std::array receivers{&venue};
  const auto pin=std::make_shared<S::Source>(source);
  auto delivery=D::prepare_current(*replay,18,dir/"local",proof,receivers,
      [origin,weak=std::weak_ptr<S::Source>(pin)] {
        const auto observer=weak.lock();
        return observer && observer->progress().published==origin->cut.attempted ?
            origin : std::nullopt;
      },pool,65536);
  require(bool(delivery),"reconciliation");
  const std::atomic<bool> stop{};
  require(submit_and_resolve(*delivery,consumer,dir,stop)==D::Status::Confirmed &&
          consumer.submits==1 && consumer.lookups==2,"lookup only after uncertain settlement");
  return delivery;
}

// One owner, two independent accounts, two venues, and three economic
// positions. Verify the same receipt and publication paths as single-day use.
void portfolio(const Path& dir,bool short_account=false,bool restart=false) {
  require(std::filesystem::create_directory(dir),"portfolio directory");
  auto c=initial();
  c.memory_budget_bytes=1ULL<<23;
  c.active_slots=8;
  const auto base=c.partitions.front();
  c.partitions.clear();
  using Book=RollingAccountsV1;
  constexpr U day=20241128;
  const std::array<U,3> sizes{2,3,4};
  const std::array<std::int64_t,3> prices{99,101,99};
  for (U i=0;i<3;++i) {
    auto p=base;
    p.limit=15;
    p.strategy.lots=sizes[i];
    p.strategy.threshold_ticks=prices[i]+1;
    if (short_account && i==2) {
      p.strategy.side=contracts::Side::Sell;
      p.strategy.threshold_ticks=prices[i]-1;
    }
    p.strategy.intent_id_base+=10*i;
    p.scope.account_id=p.strategy.account=p.reference.book.account_id=i==2?20:10;
    p.scope.venue_id=p.strategy.venue=p.reference.instrument.venue_id=i==1?8:7;
    p.scope.instrument_id=p.strategy.instrument=p.reference.instrument.instrument_id=i==1?101:99;
    p.scope.feed_id=p.strategy.source.feed=20+i;
    p.scope.partition_key+=i;
    p.scope.venue_session_id+=i*10;
    p.order+=i;
    p.reservation+=i;
    p.plan+=i;
    c.partitions.push_back(p);
  }
  const auto unit=base.reference.currency;
  const std::array funding{R::Funding{c.group,20,unit,opening,90,3},
                           R::Funding{c.group,10,unit,opening,120,5}};
  // Deliberately out of partition order. The last two keys share capital.
  const std::array rates{S::Tariff{9,20,day,99,90,2,3,2,7,99},
                         S::Tariff{7,10,day,101,120,4,5,3,8,101},
                         S::Tariff{8,10,day,99,100,3,4,2,7,99}};
  const S::Limits limits{4,1ULL<<29,18,32};
  auto wrong=rates;
  wrong[0]=wrong[1];
  require(!S::start_daily(c,{c.group,day,1,100},limits,funding,wrong,dir/"invalid"),
          "duplicate rate cannot stand in for missing account");
  require(!std::filesystem::exists(dir/"invalid"),"invalid rates created an archive");
  auto owner=S::start_daily(c,{c.group,day,1,100},limits,funding,rates,dir/"book");
  require(bool(owner),"portfolio owner");
  std::array<std::unique_ptr<FencedCounterV1>,3> venues;
  std::vector<FencedCounterV1*> receivers;
  std::vector<FencedCounterV1::Channel> prior;
  std::vector<FencedCounterV1::History> histories;
  std::vector<R::PositionCut> positions;
  std::vector<R::OrderCut> orders;
  auto quote=[&](const Config& config,U i,U now) {
    const auto& p=config.partitions[i];
    return strategy_sim::NormalizedTopOfBookV1{p.strategy.source,1,p.scope.venue_id,
        p.scope.instrument_id,now+1,now+2,{2,1,std::uint32_t(p.scope.trading_day)},
        prices[i]-1,prices[i],5,5};
  };
  for (U i=0;i<3;++i) {
    const auto& p=c.partitions[i];
    const auto& s=p.scope;
    venues[i]=std::make_unique<FencedCounterV1>(s,p.limit,1,8);
    auto& venue=*venues[i];
    auto channel=venue.activate(*venue.cut(),1,0,1);
    receivers.push_back(&venue);
    const U now=100+i*10;
    S::Handle h{};
    Fact command{};
    require(channel && owner->quote(i,quote(c,i,now),now+3,now+3,h)==B::Reserved &&
        owner->submit(h,now+4,command)==B::Submitted &&
        venue.try_command(*channel,1,s,command,{now+1,now+2,now+3,10},now+4)
            ==CounterDispatchV1::Applied,"portfolio submission");
    const auto& plan=command.plan;
    const Fact fill{0,MemoryRouteKindV1::Fill,plan,1,2,701+i,501+i,0,sizes[i],prices[i]};
    require(venue.try_report(s,fill)==CounterDispatchV1::Applied &&
            owner->report(h,s,fill,now+5)==B::Reported && venue.revoke(*channel),
            "portfolio fill");
    prior.push_back(std::move(*channel));
    histories.push_back(venue.history().value());
    const auto filled=(p.strategy.side==contracts::Side::Sell ? -1 : 1)*std::int64_t(sizes[i]);
    positions.push_back({s.account_id,s.venue_id,s.instrument_id,filled});
    orders.push_back({s.account_id,s.venue_id,s.instrument_id,plan.order_id,plan.reservation_id,
        plan.intent_id,{0,sizes[i],0,U(prices[i])*sizes[i],0,filled,true}});
  }
  require(owner->exposure(10)->available==opening-2*104-3*125 &&
          owner->exposure(20)->available==opening-4*93,"per-contract reservation rates");
  if (restart) {
    const auto [local,origin]=std::async(std::launch::async,
        [&,source=owner->source(c.group.generation).value()] {
      auto copy=source.copy(dir/"local"),tip=source.copy(dir/"origin");
      require(copy && tip,"restart copies");
      return std::pair{*copy,*tip};
    }).get();
    owner.reset();
    const auto tip=origin.cut.attempted;
    // Replay uses the conservative per-account ceiling. The resumed owner
    // must charge both instruments independently, even in reversed key order.
    const std::array accounts{R::AccountCut{funding[0],{tip,4,0,9988,9628,360,0,12,0},15},
                              R::AccountCut{funding[1],{tip,5,0,9975,9375,600,0,25,0},15}};
    std::array cash{S::DailyCash{20,{0,4,12,360,0,0,9628}},
                    S::DailyCash{10,{0,5,23,560,0,0,9417}}};
    const R::Reconciliation proof{origin,c.group.generation,day,accounts,positions,orders,{}};
    const S::DailyArchive a{c,{c.group,day,1,100},rates,dir/"local",dir/"restored",
                            local,proof,receivers,prior,dir/"origin",[&]{return origin;}};
    const S::DailyRestart plan{{c.group,day,2,200},limits,c.group,65536,{},{},0,cash,positions};
    R::BudgetPool pool(1ULL<<27);
    std::vector<FencedCounterV1::Channel> next;
    const auto restart_owner=[&] {
      return SupervisorV1::recover_daily({&a,1},plan,pool,[&](auto segments,const auto& request) {
        return segments.size()==1 && std::ranges::equal(segments.front().tariffs,rates) &&
               request.grant.scope==c.group && request.grant.term==2;
      },next);
    };
    ++cash[1].risk.commission;
    require(!restart_owner() && next.empty(),"one bad account blocks all grants");
    --cash[1].risk.commission;
    auto restored=restart_owner();
    require(restored && next.size()==3 && restored->exposure(10)==cash[1].risk &&
            restored->exposure(20)==cash[0].risk && restored->position(20,7,99)==-4 &&
            restored->position(10,8,101)==3 && restored->position(10,7,99)==2,
            "portfolio restart with distinct per-instrument costs");
    return;
  }
  auto next=S::successor(c,day).value();
  auto tail=S::prepare(next,{next.group,day,2,200},dir/"next");
  auto newer=rates;
  for (auto& t:newer) { ++t.day; t.version+=10; }
  auto stale=newer;
  stale[0].version=rates[0].version;
  require(tail && !owner->arm(*tail,stale) && owner->arm(*tail,newer) && owner->advance(200),
          "all keys roll at one approved cut");
  const auto generation=c.group.generation;
  auto ticket=owner->capture_retirement(generation);
  require(bool(ticket),"portfolio retirement");
  const auto rounding=Book::Rounding::HalfEven;
  const std::array ends{Book::DayEnd{rates[2],80,1,rounding},Book::DayEnd{rates[1],90,1,rounding},
                        Book::DayEnd{rates[0],70,1,rounding}};
  const std::array marks{Book::Mark{base.reference.instrument,100},
                         Book::Mark{c.partitions[1].reference.instrument,100}};
  std::async(std::launch::async,[&,source=owner->source(generation).value()] {
    auto copy=source.copy(dir/"local"),origin=source.copy(dir/"origin");
    require(copy && origin,"portfolio copies");
    const U tip=origin->cut.attempted;
    R::BudgetPool pool(1ULL<<27);
    auto replay=source.verify(dir/"local",*copy,tip,pool);
    require(bool(replay),"verified portfolio replay");
    replay->advance(UINT64_MAX);
    const std::array accounts{R::AccountCut{funding[0],{tip,4,0,9988,9628,360,0,12,0},15},
                              R::AccountCut{funding[1],{tip,5,0,9975,9375,600,0,25,0},15}};
    const R::Reconciliation proof{*origin,generation,day,accounts,positions,orders,histories};
    require(replay->reconcile(proof).complete,"portfolio raw proof");
    auto delivery=D::prepare_current(*replay,18,dir/"local",proof,receivers,
        [&]{return source.progress().published==tip?origin:std::nullopt;},pool,65536);
    require(bool(delivery),"portfolio reconciliation");
    const std::atomic<bool> stop{true};
    Sink sink(dir);
    require(submit_and_resolve(*delivery,sink,dir,stop)==D::Status::Confirmed,"portfolio receipt");
    const D* ptr=delivery.get();
    require(S::prepare_retirement(*ticket,{&ptr,1},marks,ends),"portfolio prepare");
  }).get();
  require(!ticket->statement() && ticket->statement({10,7,99})->available==9452 &&
          ticket->statement({10,8,101})->balance==9882 &&
          ticket->statement({20,7,99})->available==(short_account?9312:10112),"one capital balance per account");
  S::Revision pending;
  using Day=Book::RevisionDay;
  const std::array update{Day{generation,7,ends[1],100,1},Day{generation,9,ends[2],100,short_account?-2:2}};
  require(owner->capture_revision(pending,ticket.get()) && S::prepare_revision(pending,0,update),
          "multi-account adjustment");
  S::Handle working{};
  require(owner->quote(0,quote(next,0,200),203,203,working)==B::Reserved,
          "new reservation after preparation");
  require(owner->publish_revision(pending,ticket.get()) &&
          owner->position(10,7,99)==2 && owner->position(10,8,101)==4 &&
          owner->position(20,7,99)==(short_account?-6:6) && owner->exposure(10)->available==9362-208 &&
          owner->exposure(10)->held==2 && owner->exposure(20)->available==(short_account?9172:9972),
          "three positions and later reservation survive publication");
  S::Revision conflict;
  const std::array reduce{Day{generation,9,ends[2],100,short_account?-1:1},Day{generation,8,ends[0],100,-1}};
  require(owner->capture_revision(conflict) && S::prepare_revision(conflict,1,reduce) &&
          !owner->publish_revision(conflict) && conflict.position_conflict() &&
          owner->position(10,7,99)==2 && owner->position(20,7,99)==(short_account?-6:6) &&
          owner->settled().revision()==1,"one conflicting account blocks entire publication");
  S::Revision independent;
  const std::array other{Day{generation,7,ends[1],100,-4}};
  require(owner->capture_revision(independent) && S::prepare_revision(independent,1,other) &&
          owner->publish_revision(independent) && owner->position(10,8,101)==0 &&
          owner->exposure(10)->available==9722-208 && owner->exposure(10)->held==2,
          "other contract holds remain frozen without blocking unrelated inventory");
  if (!short_account) return;
  S::Revision shrink,reprice;
  auto fee=ends[2];
  fee.tariff.version=19;
  fee.tariff.open_fee=3;
  fee.numerator=80;
  const std::array cover{Day{generation,9,ends[2],100,3}};
  const std::array prices_only{Day{generation,9,fee,101},Day{generation,8,ends[0],101}};
  auto unsigned_change=prices_only;
  unsigned_change[0].terms.tariff=ends[2].tariff;
  S::Revision invalid;
  require(owner->capture_revision(invalid) && !S::prepare_revision(invalid,2,unsigned_change),
          "a shared mark correction alone cannot authorize a new short margin");
  require(owner->capture_revision(shrink) && S::prepare_revision(shrink,2,cover) &&
          owner->capture_revision(reprice) && S::prepare_revision(reprice,2,prices_only),
          "short reduction and price candidates");
  S::Handle other_working{};
  require(owner->quote(2,quote(next,2,210),213,213,other_working)==B::Reserved &&
          !owner->publish_revision(shrink) && shrink.position_conflict() &&
          owner->position(20,7,99)==-6 && owner->exposure(20)->available==9172-4*93,
          "a late hold prevents an unsafe short reduction");
  require(owner->publish_revision(reprice) && owner->position(20,7,99)==-6 &&
          owner->exposure(20)->held==4 && owner->exposure(20)->available==8708-4*93 &&
          owner->exposure(10)->held==2 && owner->exposure(10)->available==9922-208 &&
          owner->settled().statement({20,7,99})->mtm_pnl==-800,
          "joint mark and short margin change retain both live reservations");
  Fact sent{};
  require(owner->submit(other_working,214,sent)==B::Submitted,"live sell submission");
  const Fact routed{0,MemoryRouteKindV1::Fill,sent.plan,1,2,710,510,0,4,99};
  require(owner->report(other_working,next.partitions[2].scope,routed,215)==B::Reported &&
          owner->position(20,7,99)==-10 && owner->exposure(20)->held==0,
          "a new short fill remains independent of corrected carry");
  const std::array reduce_short{Day{generation,19,fee,101,3}};
  S::Revision released;
  require(owner->capture_revision(released) && S::prepare_revision(released,3,reduce_short) &&
          owner->publish_revision(released) && owner->position(20,7,99)==-7 &&
          owner->settled().position(20,7,99)==-3 &&
          owner->exposure(20)->available==9188-3*80-4*93 &&
          owner->exposure(10)->held==2,"short reduction after the pending fill");
}

void exercise(const Path& dir,bool late_correction,bool pressure);

void check_live(const S& session,U fills,U held,U available,std::int64_t position) {
  const auto cash=session.exposure(10);
  require(cash && cash->held==held && cash->filled==fills && cash->commission==2*fills &&
          cash->used_margin==100*fills && cash->frozen_margin==100*held &&
          cash->frozen_fees==2*held && cash->available==available,"live exposure");
  require(session.position(10,7,99)==position,"combined position");
  const auto status=session.status(0).value();
  require(!status.isolated && status.day==20241129 && status.active==held,"new day active");
}

void daily(const Path& dir,bool late_correction,bool revise=false,bool rebook=false) {
  require(std::filesystem::create_directory(dir),"daily directory");
  auto config=initial();
  auto& p=config.partitions.front();
  p.strategy.threshold_ticks=99;
  p.order_capacity=p.strategy.max_sequence=2;
  const R::Funding funding{config.group,10,p.reference.currency,opening,100,2};
  const S::Tariff initial_terms{41,10,20241128,99,100,2,1,2};
  const S::Tariff next_terms{42,10,20241129,99,150,4,9,6};
  auto session=S::start_daily(config,{config.group,20241128,1,100},{5,1ULL<<30,18,10},
                              funding,initial_terms,dir/"primary");
  require(bool(session),"versioned owner");
  FencedCounterV1 prior(p.scope,p.limit,2,8);
  const auto before=prior.activate(*prior.cut(),1,0,1);
  const auto order=dispatch(*session,p,prior,*before,1,1,100);
  complete(*session,p,prior,order,105);
  const auto tail=S::successor(config,20241128).value();
  auto prepared=S::prepare(tail,{tail.group,20241128,2,200},dir/"tail");
  auto reused=next_terms;
  reused.version=initial_terms.version;
  require(prior.revoke(*before) && prepared && !session->arm(*prepared) &&
          !session->arm(*prepared,&reused) && session->arm(*prepared,&next_terms) &&
          session->advance(200),"cutoff locks next tariff");
  const auto through=order.handle.segment;
  auto ticket=session->capture_retirement(through);
  auto wrong=session->capture_retirement(through);
  require(ticket && wrong,"daily tickets");
  DelayedConsumer consumer(dir);
  std::unique_ptr<D> archived;
  auto background=std::async(std::launch::async,[&,source=session->source(through).value()]() mutable {
    auto receipt=settle(std::move(source),dir,config,funding,order,prior,consumer);
    const D* ptr=receipt.get();
    const RollingAccountsV1::Mark loss{p.reference.instrument,98};
    const RollingAccountsV1::DayEnd end{initial_terms,197,1,RollingAccountsV1::Rounding::HalfEven};
    auto altered=end;
    ++altered.tariff.version;
    require(!S::prepare_retirement(*wrong,{&ptr,1},{&loss,1},&altered),"unapproved daily version");
    require(S::prepare_retirement(*ticket,{&ptr,1},{&loss,1},&end),"daily prepare");
    archived=std::move(receipt);
    const auto row=ticket->statement().value();
    require(row.version==41 && row.opening==10000 && row.mtm_pnl==-100 && row.commission==2 &&
            row.balance==9898 && row.used_margin==197 && row.available==9701,"marked closing");
  });
  if (!consumer.entered.try_acquire_for(timeout)) {
    background.get();
    throw std::runtime_error("daily receipt lookup never reached");
  }
  // Both the post-cutoff tail and the new venue date are tradable while
  // the old receipt is stalled, and both must keep the same new tariff.
  const auto& t=tail.partitions.front();
  FencedCounterV1 tail_venue(t.scope,t.limit,2,8);
  const auto tail_channel=tail_venue.activate(*tail_venue.cut(),2,0,1);
  const auto tail_order=dispatch(*session,t,tail_venue,*tail_channel,2,1,200);
  complete(*session,t,tail_venue,tail_order,205);
  require(session->exposure(10)->available==opening-102-159,"distinct pre-publication terms");
  const auto next=S::successor(tail,20241129).value();
  auto rolled=S::prepare(next,{next.group,20241129,3,300},dir/"next");
  auto changed=next_terms;
  ++changed.open_fee; // same maximum reserve does not authorize changed fees
  require(rolled && !session->arm(*rolled,&changed) && session->arm(*rolled,&next_terms) &&
          session->advance(300),"roll preserves the tail tariff");
  consumer.resume.release();
  background.get();
  const auto& n=next.partitions.front();
  FencedCounterV1 venue(n.scope,n.limit,2,8);
  const auto channel=venue.activate(*venue.cut(),3,0,1);
  S::Revision pending;
  auto terms=initial_terms;
  terms.version=100;
  terms.open_fee=5;
  using Row=RollingAccountsV1::RevisionDay;
  const auto mode=RollingAccountsV1::Rounding::HalfEven;
  const std::array update{Row{through,41,{terms,211,1,mode},100,2}};
  if (revise) {
    require(session->capture_revision(pending,ticket.get()),"capture exact pending ticket");
    require(std::async(std::launch::async,[&] {
      return S::prepare_revision(pending,0,update);
    }).get(),"prepare pending revision");
    require(pending.candidate()->statement()->balance==10095 &&
            pending.candidate()->statement()->available==9462 &&
            pending.candidate()->statement()->position==3,"cold revised result");
  }
  S::Revision historical;
  if (rebook) {
    require(session->capture_revision(historical,ticket.get()),"capture historical execution");
    S::Revision duplicate,stream_duplicate;
    require(session->capture_revision(duplicate,ticket.get()) &&
            session->capture_revision(stream_duplicate,ticket.get()),"capture duplicate evidence");
    require(std::async(std::launch::async,[&] {
      const execution::ExecutionCorrectionV2 change{901,1,7,91,43,1,1001,702,{1,7,31,501},0,1,
          execution::CorrectionKindV2::Replace,{1,91,7,43,901},{1,90,7,42,702},
          contracts::ReplacementTradeV2{10,99,contracts::Side::Buy,order.handle.order,1,1,97}};
      const std::array cuts{archived->projection()};
      const std::array marks{RollingAccountsV1::Mark{p.reference.instrument,98}};
      const std::array schedule{RollingAccountsV1::DayEnd{initial_terms,197,1,mode}};
      const std::array sequence{std::pair<U,U>{0,0}};
      const std::array days{RollingAccountsV1::HistoryDay{cuts,marks,sequence,schedule}};
      const std::array edits{change};
      if (S::prepare_history(duplicate,0,days,edits,edits) ||
          S::prepare_history_stream(stream_duplicate,0,days.size(),
              [&](U i){return &days.at(i);},edits,edits)) return false;
      return S::prepare_history(historical,0,days,std::array{change}) &&
             historical.candidate()->statement()->balance==10098;
    }).get(),"prepare historical execution");
  }
  // The live order arrives after both ordinary and corrected preparation.
  const auto working=dispatch(*session,n,venue,*channel,3,1,300);
  require(!session->publish_retirement(*wrong),"wrong tariff unpublished");
  if (late_correction) {
    const execution::ExecutionCorrectionV2 change{901,1,7,91,43,1,1001,702,{1,7,31,501},0,1,
        execution::CorrectionKindV2::Replace,{1,91,7,43,901},{1,90,7,42,702},
        contracts::ReplacementTradeV2{10,99,contracts::Side::Buy,order.handle.order,1,1,97}};
    require(session->correct(order.handle,change,305)==B::Corrected &&
            !session->publish_retirement(*ticket) && !session->settled().statement() &&
            (!revise || !session->publish_revision(pending,ticket.get())) &&
            session->exposure(10)->available==opening-102-2*159,"corrected old cut stays frozen");
  } else if (revise) {
    auto pin=session->source(through);
    require(pin && !session->publish_revision(pending,ticket.get()) &&
            ticket->statement()->balance==9898 && pending.candidate()->statement()->balance==10095,
            "refused revision leaves both drafts unchanged");
    pin.reset();
    require(!session->publish_revision(pending) &&
            session->publish_revision(pending,ticket.get()) &&
            !session->publish_retirement(*ticket) && !session->publish_revision(pending,ticket.get()) &&
            session->settled().revision()==1 && session->exposure(10)->available==9462-2*159 &&
            session->settled().statement()->adjustment==2 && session->position(10,7,99)==4 &&
            session->exposure(10)->held==1 && session->exposure(10)->filled==1,
            "one publication for pending revision");
    // The combined held counter does not distinguish open and close
    // reservations. Never release the last protected lot on a reduction.
    S::Revision conflict;
    const std::array remove{Row{through,100,{terms,211,1,mode},100,-3}};
    require(session->capture_revision(conflict) && S::prepare_revision(conflict,1,remove) &&
            !session->publish_revision(conflict) && conflict.position_conflict() &&
            session->settled().revision()==1 && session->position(10,7,99)==4 &&
            session->exposure(10)->held==1 && session->exposure(10)->available==9462-2*159,
            "insufficient unreserved carry leaves active book unchanged");
    S::Revision change,stale;
    require(session->capture_revision(change) && session->capture_revision(stale),
            "capture current revision");
    const std::array undo{Row{through,100,{initial_terms,197,1,mode},98,-2}};
    require(std::async(std::launch::async,[&] {
      return S::prepare_revision(change,1,undo) && S::prepare_revision(stale,1,undo) &&
             !session->publish_revision(change);
    }).get(),"background verification cannot publish");
    {
      runtime::HotPathIoScopeV1 hot;
      S::Revision other;
      require(!session->capture_revision(other) && !session->publish_revision(change),
              "revision stays off the order path");
    }
    require(session->publish_revision(change) && !session->publish_revision(stale) &&
            !session->publish_revision(change) && session->settled().revision()==2 &&
            session->settled().statement()->balance==9898 && session->position(10,7,99)==2 &&
            !session->settled().statement()->adjustment,"atomic correction without double posting");
    const auto x=session->exposure(10).value();
    require(x.held==1 && x.filled==1 && x.used_margin==150 && x.frozen_margin==150 &&
            x.commission==9 && x.frozen_fees==9 && x.available==9701-2*159,
            "same outstanding order and later fill survive both revisions");
  } else if (rebook) {
    require(session->publish_revision(historical,ticket.get()) &&
            !session->publish_revision(historical,ticket.get()) && !session->publish_retirement(*ticket) &&
            session->settled().statement()->balance==10098 &&
            session->settled().accounts().at(10).unrealized==0,"mark credited once");
    const auto x=session->exposure(10).value();
    require(x.held==1 && x.filled==1 && x.used_margin==150 && x.frozen_margin==150 &&
            x.commission==9 && x.frozen_fees==9 && x.available==9901-2*159,"corrected exposure intact");
  } else {
    require(session->publish_retirement(*ticket) && !session->publish_retirement(*ticket) &&
            session->settled().statement()->balance==9898 &&
            session->settled().accounts().at(10).unrealized==0,"mark credited once");
    const auto x=session->exposure(10).value();
    require(x.held==1 && x.filled==1 && x.used_margin==150 && x.frozen_margin==150 &&
            x.commission==9 && x.frozen_fees==9 && x.available==9701-2*159,"live exposure intact");
  }
  complete(*session,n,venue,working,306);
  require(session->position(10,7,99)==3 && !session->exposure(10)->held &&
          !session->status(0)->isolated,"new order still fills");
}

// Keep the second writer parked while day one waits for its receipt.
// Deadlines guard against deadlock only. The permits determine the ordering.
void three_segments(const Path& dir) {
  struct Gate {
    std::binary_semaphore entered{0},resume{0};
    bool first=true;
    static int sync(void* context,int fd) noexcept {
      auto& gate=*static_cast<Gate*>(context);
      if (gate.first) {
        gate.first=false;
        gate.entered.release();
        if (!gate.resume.try_acquire_for(timeout)) return -1;
      }
      return ::fsync(fd);
    }
  } gate;
  require(std::filesystem::create_directory(dir),"three segment directory");
  auto a=initial();
  auto& p=a.partitions.front();
  p.order_capacity=p.strategy.max_sequence=2;
  const R::Funding funding{a.group,10,p.reference.currency,opening,100,2};
  auto session=S::start(a,{a.group,20241128,1,100},{3,1ULL<<30,18,10},{&funding,1},dir/"a");
  const auto b=S::successor(a,20241129).value();
  const auto c=S::successor(b,20241202).value();
  const auto d=S::successor(c,20241203).value();
  auto second=S::prepare(b,{b.group,20241129,2,200},dir/"b",{&gate,nullptr,Gate::sync});
  auto third=S::prepare(c,{c.group,20241202,3,300},dir/"c");
  auto fourth=S::prepare(d,{d.group,20241203,4,400},dir/"d");
  require(session && second && third && fourth,"prepare candidates");
  FencedCounterV1 prior(p.scope,p.limit,2,8);
  const auto before=prior.activate(*prior.cut(),1,0,1).value();
  const auto old=dispatch(*session,p,prior,before,1,1,100);
  complete(*session,p,prior,old,105);
  require(prior.revoke(before) && session->arm(*second) && session->advance(200),"second day");
  auto ticket=session->capture_retirement(old.handle.segment);
  require(bool(ticket),"capture first day");
  DelayedConsumer consumer(dir);
  auto background=std::async(std::launch::async,[&,source=session->source(old.handle.segment).value()]() mutable {
    auto receipt=settle(std::move(source),dir,a,funding,old,prior,consumer);
    const D* ptr=receipt.get();
    const RollingAccountsV1::Mark flat{p.reference.instrument,99};
    require(S::prepare_retirement(*ticket,{&ptr,1},{&flat,1}),"prepare first day");
  });
  require(consumer.entered.try_acquire_for(timeout),"receipt stalled");
  const auto trade=[&](const Config& config,U term,U now) {
    const auto& binding=config.partitions.front();
    FencedCounterV1 venue(binding.scope,binding.limit,2,8);
    const auto channel=venue.activate(*venue.cut(),term,0,1).value();
    const auto order=dispatch(*session,binding,venue,channel,term,1,now);
    complete(*session,binding,venue,order,now+5);
    require(venue.revoke(channel),"revoke test venue");
  };
  trade(b,2,200);
  require(gate.entered.try_acquire_for(timeout),"writer stalled");
  require(session->arm(*third) && session->advance(300),"roll during stalled write");
  trade(c,3,300);
  const auto full=session->monitor(0,1).value();
  require(full.state.live_segments==3 && !full.free_segments && full.backlog &&
          !session->arm(*fourth) && session->settled().accounts().empty(),"three credits in use");
  gate.resume.release();
  const auto deadline=std::chrono::steady_clock::now()+timeout;
  while (session->monitor(0,1).value().backlog) {
    require(std::chrono::steady_clock::now()<deadline,"writer catch-up");
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  require(!session->arm(*fourth),"writer catch-up alone cannot retire a segment");
  consumer.resume.release();
  background.get();
  require(session->publish_retirement(*ticket),"publish only first day");
  session->poll_drains();
  const auto charged=session->monitor(0,1).value();
  require(charged.draining==1 && !charged.free_segments && !session->arm(*fourth),
          "retirement still owns its credit");
  std::async(std::launch::async,[old=std::move(ticket)]() mutable {old.reset();}).get();
  session->poll_drains();
  require(session->monitor(0,1)->free_segments==1 && session->arm(*fourth) &&
          !session->monitor(0,1)->free_segments,"reuse exactly one credit");
  const auto cash=session->exposure(10).value();
  require(session->position(10,7,99)==3 && cash.filled==2 && cash.available==opening-306 &&
          session->settled().position(10,7,99)==1,"three fills counted once");
}

void exercise(const Path& dir,bool late_correction) {
  exercise(dir,late_correction,false);
  exercise(dir.string()+"-pressure",late_correction,true);
}

void exercise(const Path& dir,bool late_correction,bool pressure) {
  require(std::filesystem::create_directory(dir),"private directory");
  auto config=initial();
  auto& p=config.partitions.front();
  p.order_capacity=p.strategy.max_sequence=2;
  const R::Funding funding{config.group,10,p.reference.currency,opening,100,2};
  auto session=S::start(config,{config.group,20241128,1,100},{pressure ? 2ULL : 4ULL,1ULL<<30,18,10},
                        {&funding,1},dir/"primary");
  require(bool(session),"session start");
  const auto next=S::successor(config,20241129).value();
  const auto& current=next.partitions.front();
  auto prepared=S::prepare(next,{next.group,20241129,2,200},dir/"next");
  FencedCounterV1 prior(p.scope,p.limit,2,8),venue(current.scope,current.limit,2,8);
  const auto before=prior.activate(*prior.cut(),1,0,1);
  const auto after=venue.activate(*venue.cut(),2,0,1);
  require(before && after,"offline grants");
  const auto old=dispatch(*session,p,prior,*before,1,1,100);
  complete(*session,p,prior,old,105);
  require(prior.revoke(*before) && prepared && session->arm(*prepared) &&
          session->advance(200),"roll before settlement");
  const auto through=old.handle.segment;
  require(!session->capture_retirement(next.group.generation),"cannot retire active segment");
  DelayedConsumer consumer(dir);
  auto pin=session->source(through);
  auto ticket=session->capture_retirement(through);
  auto stale=session->capture_retirement(through);
  auto invalid=session->capture_retirement(through);
  require(pin && ticket && stale && invalid && !session->publish_retirement(*ticket),
          "unprepared ticket");

  auto background=std::async(std::launch::async,[&,source=*pin]() mutable {
    auto receipt=settle(std::move(source),dir,config,funding,old,prior,consumer);
    const D* ptr=receipt.get();
    const RollingAccountsV1::Mark loss{p.reference.instrument,98},flat{p.reference.instrument,99};
    require(!S::prepare_retirement(*invalid,{&ptr,1},{}),"missing mark");
    require(S::prepare_retirement(*stale,{&ptr,1},{&flat,1}),"alternate candidate");
    require(S::prepare_retirement(*ticket,{&ptr,1},{&loss,1}),"prepare with loss");
    require(!S::prepare_retirement(*ticket,{&ptr,1},{&flat,1}),"cannot overwrite candidate");
  });
  if (!consumer.entered.try_acquire_for(timeout)) {
    background.get(); // surface an earlier verification failure
    throw std::runtime_error("receipt lookup never reached");
  }
  // Hold the same prepared successor across receipt delay, publication and
  // physical reclamation. A refused arm must consume neither permit nor bytes.
  const auto third=S::successor(next,20241202).value();
  auto pending=S::prepare(third,{third.group,20241202,3,300},dir/"third");
  require(bool(pending),"prepare third day");
  const auto full=[&] {
    const auto prior_state=session->monitor(0,1).value();
    require(!prior_state.free_segments && !prior_state.fits_next &&
            prior_state.free_bytes>=prior_state.next_bytes && !session->arm(*pending),
            "segment limit alone must block the third day");
    const auto observed=session->monitor(0,1).value();
    require(!observed.state.armed && observed.free_bytes==prior_state.free_bytes &&
            observed.state.live_segments==prior_state.state.live_segments &&
            observed.draining==prior_state.draining,"failed arm changed capacity");
  };
  if (pressure) full();
  const auto first=dispatch(*session,current,venue,*after,2,1,200);
  complete(*session,current,venue,first,205);
  check_live(*session,2,0,opening-204,2);
  require(session->settled().accounts().empty() && session->status(0)->live_segments==2,
          "unconfirmed day remains live");
  if (pressure) full();
  consumer.resume.release();
  background.get();

  // This order did not exist at either capture or preparation.
  const auto second=dispatch(*session,current,venue,*after,2,2,210);
  require(!session->publish_retirement(*ticket),"reader pin must prevent reclamation");
  if (pressure) full();
  pin.reset();
  require(!session->publish_retirement(*invalid),"failed preparation cannot publish");
  require(!std::async(std::launch::async,[&] {
    return session->publish_retirement(*ticket);
  }).get(),"only the trading owner may publish");
  {
    runtime::HotPathIoScopeV1 hot;
    require(!session->capture_retirement(through) && !session->publish_retirement(*ticket),
            "settlement must stay outside the trading hot path");
  }
  check_live(*session,2,1,opening-306,2);
  if (late_correction) {
    // Same quantity, changed execution price. Counts and position alone cannot
    // detect that the captured prefix is stale.
    const execution::ExecutionCorrectionV2 change{901,1,7,91,43,1,1001,702,{1,7,31,501},0,1,
        execution::CorrectionKindV2::Replace,{1,91,7,43,901},{1,90,7,42,702},
        contracts::ReplacementTradeV2{10,99,contracts::Side::Buy,old.handle.order,1,1,97}};
    require(session->correct(old.handle,change,215)==B::Corrected,"late old day correction");
    require(!session->publish_retirement(*ticket) && session->settled().accounts().empty() &&
            session->status(0)->live_segments==2,"changed old history cannot publish");
    check_live(*session,2,1,opening-306,2);
    complete(*session,current,venue,second,216);
    check_live(*session,3,0,opening-306,3);
    return;
  }
  const auto before_publish=session->monitor(0,1).value();
  require(session->publish_retirement(*ticket),"publish while new order is in flight");
  require(!session->publish_retirement(*ticket) && !session->publish_retirement(*stale) &&
          !session->capture_retirement(through),"no duplicate or stale retirement");
  require(session->status(0)->live_segments==1 && session->settled().position(10,7,99)==1,
          "only old day retired");
  session->poll_drains();
  const auto charged=session->monitor(0,1).value();
  require(charged.draining==1 && charged.free_segments==before_publish.free_segments &&
          charged.free_bytes==before_publish.free_bytes,"early credit return");
  if (pressure) full();
  std::async(std::launch::async,[old=std::move(ticket)]() mutable {old.reset();}).get();
  session->poll_drains();
  const auto reclaimed=session->monitor(0,1).value();
  require(!reclaimed.draining && reclaimed.free_segments==charged.free_segments+1 &&
          reclaimed.free_bytes>charged.free_bytes,"background reclamation");
  if (pressure) {
    require(reclaimed.free_segments==1 && reclaimed.fits_next && session->arm(*pending),
            "same successor must arm after actual reclamation");
    const auto armed=session->monitor(0,1).value();
    require(armed.state.armed && !armed.free_segments &&
            armed.free_bytes==charged.free_bytes,"replacement charged exactly once");
  }
  const auto& settled=session->settled().accounts().at(10);
  require(settled.opened_lots==1 && settled.used_margin==100 && settled.commission==2 &&
          settled.unrealized==-100 && settled.available==9798,"old day loss applied once");
  check_live(*session,1,1,opening-406,2);
  complete(*session,current,venue,second,215);
  require(session->report(second.handle,current.scope,second.fill(),216)==B::Replay,
          "new day duplicate fill");
  check_live(*session,2,0,opening-406,3);
}
}

// The same two fills and receipt can describe different execution orders.
// Only the old-first order proves a disjoint prefix for daily publication.
void daily_overlap(const Path& dir,bool new_first) {
  require(std::filesystem::create_directory(dir),"overlap directory");
  auto c=initial();
  auto& p=c.partitions.front();
  p.strategy.threshold_ticks=99;
  p.order_capacity=p.strategy.max_sequence=2;
  const R::Funding funding{c.group,10,p.reference.currency,opening,100,2};
  const S::Tariff old_rate{41,10,20241128,99,100,2,1,2};
  const S::Tariff new_rate{42,10,20241129,99,150,4,9,6};
  auto owner=S::start_daily(c,{c.group,old_rate.day,1,100},{4,1ULL<<30,18,10},
                            funding,old_rate,dir/"primary");
  require(bool(owner),"overlap owner");
  FencedCounterV1 prior(p.scope,p.limit,2,8);
  const auto before=prior.activate(*prior.cut(),1,0,1).value();
  const auto old=dispatch(*owner,p,prior,before,1,1,100);
  const auto through=old.handle.segment;
  const auto tail=S::successor(c,old_rate.day).value();
  auto cutoff=S::prepare(tail,{tail.group,old_rate.day,2,200},dir/"tail");
  const auto next=S::successor(tail,new_rate.day).value();
  auto roll=S::prepare(next,{next.group,new_rate.day,3,300},dir/"next");
  require(prior.revoke(before) && cutoff && owner->arm(*cutoff,&new_rate) && owner->advance(200) &&
          roll && owner->arm(*roll,&new_rate) && owner->advance(300) &&
          !owner->capture_retirement(through),"unfinished prior order survives both boundaries");

  const auto& n=next.partitions.front();
  FencedCounterV1 venue(n.scope,n.limit,2,8);
  const auto channel=venue.activate(*venue.cut(),3,0,1).value();
  const auto fresh=dispatch(*owner,n,venue,channel,3,1,300);
  const auto held=owner->exposure(10).value();
  require(held.held==2 && !held.filled && held.frozen_margin==250 && held.frozen_fees==11 &&
          held.available==opening-102-159 && owner->position(10,7,99)==0,"both rates reserved");
  if (new_first) {
    complete(*owner,n,venue,fresh,305);
    const auto x=owner->exposure(10).value();
    require(!owner->capture_retirement(through) && x.held==1 && x.filled==1 &&
            x.used_margin==150 && x.commission==9 && x.frozen_margin==100 && x.frozen_fees==2 &&
            x.available==held.available && owner->position(10,7,99)==1,"old hold survives new fill");
    complete(*owner,p,prior,old,306);
  } else {
    complete(*owner,p,prior,old,305);
    const auto released=owner->exposure(10).value();
    require(released.held==1 && released.filled==1 && released.frozen_margin==150 &&
            released.frozen_fees==9 && released.used_margin==100 && released.commission==2 &&
            released.available==opening-102-159 && owner->position(10,7,99)==1,
            "late old fill releases only its own hold at the original tariff");
    require(owner->report(old.handle,p.scope,old.fill(),305)==B::Replay &&
            owner->exposure(10)->available==released.available,
            "duplicate old fill cannot release or charge twice");
    complete(*owner,n,venue,fresh,306);
  }
  require(owner->report(old.handle,p.scope,old.fill(),307)==B::Replay,"duplicate prior fill");
  auto ticket=owner->capture_retirement(through);
  require(bool(ticket),"terminal prior order");
  DelayedConsumer consumer(dir);
  consumer.resume.release();
  std::async(std::launch::async,[&,source=owner->source(through).value()]() mutable {
    auto receipt=settle(std::move(source),dir,c,funding,old,prior,consumer);
    const D* ptr=receipt.get();
    const RollingAccountsV1::Mark mark{p.reference.instrument,98};
    const RollingAccountsV1::DayEnd close{old_rate,197,1,RollingAccountsV1::Rounding::HalfEven};
    require(S::prepare_retirement(*ticket,{&ptr,1},{&mark,1},&close),"verified prior-day cut");
    const auto row=ticket->statement().value();
    require(row.day==old_rate.day && row.version==old_rate.version && row.position==1 &&
            row.commission==2 && row.available==9701,"same prior-day candidate");
  }).get();
  const auto working=dispatch(*owner,n,venue,channel,3,2,310);
  require(owner->publish_retirement(*ticket)==(!new_first) && !owner->publish_retirement(*ticket),
          "only a disjoint daily prefix publishes once");
  const auto x=owner->exposure(10).value();
  require(x.held==1 && x.frozen_margin==150 && x.frozen_fees==9 && owner->position(10,7,99)==2 &&
          consumer.submits==1 && consumer.lookups==2,"publication preserves in-flight order");
  if (new_first) {
    require(!owner->settled().statement() && owner->status(0)->live_segments==3 &&
            x.filled==2 && x.used_margin==250 && x.commission==11 && x.available==opening-102-2*159,
            "interleaved fills remain charged to their own segments");
  } else {
    require(owner->settled().statement().value().version==41 && owner->status(0)->live_segments==2 &&
            x.filled==1 && x.used_margin==150 && x.commission==9 && x.available==9701-2*159,
            "only the prior day retires");
  }
  complete(*owner,n,venue,working,315);
  require(owner->position(10,7,99)==3 && !owner->exposure(10)->held &&
          owner->exposure(10)->available==x.available,"new order remains fillable");
}

void change_rates(const Path& dir) {
  require(std::filesystem::create_directory(dir),"rate directory");
  auto c=initial();
  auto& p=c.partitions.front();
  p.strategy.threshold_ticks=99;
  p.order_capacity=p.strategy.max_sequence=2;
  const R::Funding cash{c.group,10,p.reference.currency,opening,100,2};
  S::Tariff t{41,10,20241128,99,100,2,1,2};
  auto owner=S::start_daily(c,{c.group,t.day,1,100},{4,1ULL<<30,18,10},cash,t,dir/"first");
  require(bool(owner),"rate owner");
  FencedCounterV1 old(p.scope,p.limit,2,8);
  auto ch=old.activate(*old.cut(),1,0,1);
  auto prior=dispatch(*owner,p,old,*ch,1,1,100);
  auto next=S::successor(c,t.day).value();
  auto segment=S::prepare(next,{next.group,t.day,2,200},dir/"second");
  t.risk_margin=150;
  t.open_fee=7;
  require(segment && !owner->arm(*segment,&t),"unsigned update");
  ++t.version;
  require(owner->arm(*segment,&t) && owner->advance(200),"intraday switch");
  auto& n=next.partitions.front();
  FencedCounterV1 fresh(n.scope,n.limit,2,8);
  auto active=fresh.activate(*fresh.cut(),2,0,1);
  dispatch(*owner,n,fresh,*active,2,1,200);
  complete(*owner,p,old,prior,210);
  const auto funds=owner->exposure(10);
  require(funds && funds->commission==2 && funds->used_margin==100 &&
          funds->frozen_margin==150 && funds->frozen_fees==7 &&
          funds->available==opening-102-157,"late fill keeps old terms");
}

int main() try {
  char root[]="/tmp/settlement-continuity-XXXXXX";
  require(mkdtemp(root)!=nullptr,"test directory");
  try {
    large_receipt(Path(root)/"receipt");
    change_rates(Path(root)/"rates");
    daily_overlap(Path(root)/"old-first",false);
    daily_overlap(Path(root)/"new-first",true);
    portfolio(Path(root)/"portfolio");
    portfolio(Path(root)/"short",true);
    portfolio(Path(root)/"restart",true,true);
    three_segments(Path(root)/"three");
    exercise(Path(root)/"publish",false);
    exercise(Path(root)/"correct",true);
    daily(Path(root)/"daily",false);
    daily(Path(root)/"historical",false,false,true);
    daily(Path(root)/"daily-correct",true);
    daily(Path(root)/"revision",false,true);
    daily(Path(root)/"revision-late",true,true);
  } catch (...) {
    std::filesystem::remove_all(root);
    throw;
  }
  std::filesystem::remove_all(root);
} catch (const std::exception& error) {
  std::cerr<<error.what()<<'\n';
  return 1;
}
