#include "../applications/continuous_sim/simulation_v1.hpp"
#include <cstdlib>
#include <semaphore>

namespace {
using Fact=MemoryRouteFactV1;
static_assert(!std::is_copy_constructible_v<S> && !std::is_move_constructible_v<S>);
constexpr U opening=10000;
constexpr auto timeout=std::chrono::seconds(15);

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

void daily(const Path& dir,bool late_correction,bool revise=false) {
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
  auto background=std::async(std::launch::async,[&,source=session->source(through).value()]() mutable {
    auto receipt=settle(std::move(source),dir,config,funding,order,prior,consumer);
    const D* ptr=receipt.get();
    const RollingAccountsV1::Mark loss{p.reference.instrument,98};
    const RollingAccountsV1::DayEnd end{initial_terms,197,1,RollingAccountsV1::Rounding::HalfEven};
    auto altered=end;
    ++altered.tariff.version;
    require(!S::prepare_retirement(*wrong,{&ptr,1},{&loss,1},&altered),"unapproved daily version");
    require(S::prepare_retirement(*ticket,{&ptr,1},{&loss,1},&end),"daily prepare");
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

int main() try {
  char root[]="/tmp/settlement-continuity-XXXXXX";
  require(mkdtemp(root)!=nullptr,"test directory");
  try {
    exercise(Path(root)/"publish",false);
    exercise(Path(root)/"correct",true);
    daily(Path(root)/"daily",false);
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
