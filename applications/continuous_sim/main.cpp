#include "controller_v1.hpp"
#include "daily_controller_v1.hpp"
#include "daily_groups_v1.hpp"
#include "daily_rolling_v1.hpp"

namespace {
R::Funding terms(const Config& c,U opening) {
  return {c.group,10,c.partitions.front().reference.currency,opening,100,2};
}
std::unique_ptr<D> settle(S::Source source,const Config& c,const Path& dir,
                          FencedCounterV1& counter,const MemoryRouteFactV1& order,U opening) {
  const auto local=source.copy(dir/"local");
  const auto origin=source.copy(dir/"origin");
  require(local && origin && origin->cut.attempted==source.progress().published,"published tail");
  R::BudgetPool pool(1<<22);
  const auto tip=source.progress().published;
  auto replay=source.verify(dir/"local",*local,tip,pool);
  require(bool(replay),"open replay");
  replay->advance(UINT64_MAX);
  const auto& p=c.partitions.front();
  R::AccountCut account{terms(c,opening),{origin->cut.attempted,1,0,opening-2,opening-102,100,0,2,0},p.limit};
  R::PositionCut position{10,7,99,1};
  R::OrderCut closed{10,7,99,order.plan.order_id,order.plan.reservation_id,order.plan.intent_id,
                     {0,1,0,99,0,1,true,false,false,false,false,0}};
  auto evidence=counter.history();
  require(bool(evidence),"receiver history");
  R::Reconciliation proof{*origin,c.group.generation,p.scope.trading_day,{&account,1},
                         {&position,1},{&closed,1},{&*evidence,1}};
  std::array ends{&counter};
  const auto pin=std::make_shared<S::Source>(source);
  auto item=D::prepare_current(*replay,18,dir/"local",proof,ends,
      [origin,weak=std::weak_ptr<S::Source>(pin)] {
        const auto observer=weak.lock();
        return observer && observer->progress().published==origin->cut.attempted ?
          origin : std::nullopt;},pool,65536);
  require(bool(item),"reconciliation");
  Sink sink(dir);
  (void)item->submit_once(sink,dir);
  require(item->resolve(sink)==D::Status::Confirmed,"settlement");
  return item;
}
void run(const Path& dir,std::span<const U> days,bool loss=false) {
  const U opening=loss ? 204 : 100000000;
  Config c=initial();
  c.partitions[0].scope.trading_day=days.front();
  const auto funding=terms(c,opening);
  auto session=S::start(c,{c.group,days.front(),1,100},{3,1ULL<<30,18,days.size()},
                        {&funding,1},dir/"primary-1");
  require(bool(session),"configuration");
  for (U i=0;i<days.size();++i) {
    const auto& p=c.partitions.front();
    const U t=100*(i+1),term=i+1;
    const auto path=dir/std::to_string(term);
    require(std::filesystem::create_directory(path),"new segment directory");
    auto next=S::successor(c,days[std::min<U>(i+1,days.size()-1)]).value();
    auto ready=std::async(std::launch::async,[&] {
      return S::prepare(next,{next.group,next.partitions[0].scope.trading_day,term+1,t+100},
                        dir/("primary-"+std::to_string(term+1)));});
    FencedCounterV1 counter(p.scope,p.limit,1,8);
    auto channel=counter.activate(*counter.cut(),term,0,1);
    S::Handle h{};
    strategy_sim::NormalizedTopOfBookV1 q{p.strategy.source,1,7,99,t+1,t+2,
        {2,1,std::uint32_t(days[i])},98,99,2,4};
    MemoryRouteFactV1 order{};
    require(channel && session->quote(0,q,t+3,t+3,h)==B::Reserved &&
            session->submit(h,t+4,order)==B::Submitted,"memory order");
    require(counter.try_command(*channel,term,p.scope,order,{t+1,t+2,t+3,10},t+4)
            ==CounterDispatchV1::Applied,"counter order");
    MemoryRouteFactV1 fill{0,MemoryRouteKindV1::Fill,order.plan,1,2,701,501,0,1,99};
    require(counter.try_report(p.scope,fill)==CounterDispatchV1::Applied &&
            session->report(h,p.scope,fill,t+5)==B::Reported && counter.revoke(*channel),"fill");
    auto prepared=ready.get();
    // The scripted harness may pace the next synthetic day at a control
    // boundary. No live quote, report or dispatch waits for a writer.
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(5);
    while (!session->monitor(0,10).value().free_segments) {
      require(std::chrono::steady_clock::now()<deadline,"drain capacity exhausted");
      session->poll_drains();
      std::this_thread::yield();
    }
    require(prepared && session->arm(*prepared) && session->advance(t+100),"roll");
    S::Handle pending{};
    if (loss) {
      q.source=next.partitions.front().strategy.source;
      q.exchange_time_ns+=100;
      q.receive_time_ns+=100;
      require(session->quote(0,q,t+103,t+103,pending)==B::Reserved,"reserve before mark");
    }
    auto receipt=std::async(std::launch::async,settle,session->source(h.segment).value(),
                            std::cref(c),path,std::ref(counter),std::cref(order),opening).get();
    const auto window=session->window(h.segment).value();
    require(!window.unverified_rows && !window.receiver_ack &&
            window.published==window.unacknowledged_rows,"local verification is not a peer receipt");
    const RollingAccountsV1::Mark mark{p.reference.instrument,loss ? 98 : 99};
    require(!session->retire(*receipt,h.segment,{}) &&
            !session->retire(*receipt,h.segment+1,{&mark,1}) &&
            session->retire(*receipt,h.segment,{&mark,1}),"retire");
    if (loss) {
      require(!session->exposure(10) && session->submit(pending,t+104,order)==B::Refused &&
              session->withdraw(pending,t+105)==B::Withdrawn && session->exposure(10) &&
              session->exposure(10)->available<102,"loss must block dispatch");
      return;
    }
    const auto monitor=session->sample(0,10,t+100).value();
    require(monitor.state.live_segments==1 && session->position(10,7,99)==std::int64_t(term) &&
            session->exposure(10)->available==opening-term*102,"carry");
    std::cout<<"day="<<days[i]<<" segment="<<h.segment<<" order="<<h.order
             <<" confirmed=1 position="<<term<<" available="<<session->exposure(10)->available
             <<" live="<<monitor.state.live_segments<<" pending_rows="<<monitor.backlog
             <<" published="<<window.published<<" primary_gap="<<window.primary_gap
             <<" replay_verified="<<window.verified_copy<<" peer_gap="<<window.unacknowledged_rows
             <<" next_bytes="<<monitor.next_bytes<<" protects="<<monitor.protecting
             <<" draining="<<monitor.draining<<" free_segments="<<monitor.free_segments
             <<" free_bytes="<<monitor.free_bytes<<" failed_writers="<<monitor.failed_writers<<" bytes="<<monitor.state.planned_bytes<<'\n';
    c=std::move(next);
  }
}
}
int main(int argc,char** argv) try {
  const bool rolling_test=argc==6 && std::string_view(argv[1])=="--test-daily-rolling";
  if (rolling_test || (argc==5 && std::string_view(argv[1])=="--daily-rolling")) {
    DailyOptions daily;
    auto config=Scenario::parse(argv[3],&daily);
    const auto end=argv[4]+std::strlen(argv[4]);
    U days{};
    const auto r=std::from_chars(argv[4],end,days);
    require(r.ec==std::errc{} && r.ptr==end && !daily.losses && !daily.carry && !daily.kill_after,"rolling daily options");
    using Mode=daily_app::rolling::Mode;
    auto mode=Mode::Continuous;
    if (rolling_test) {
      const std::string_view test=argv[5];
      if (test=="fixture") mode=Mode::Fixture;
      else if (test=="deny-second-stage" && days>=2) mode=Mode::DenySecondStage;
      else if (test=="replace-registered-proof" && days==2) mode=Mode::ReplaceRegisteredProof;
      else if (test=="replace-bound-proof" && days==2) mode=Mode::ReplaceBoundProof;
      else if (test=="replace-first-proof-after-first" && days==2) mode=Mode::ReplaceFirstProofAfterFirst;
      else if (test=="replace-second-proof-after-first" && days==2) mode=Mode::ReplaceSecondProofAfterFirst;
      else if (test=="replace-verified-receipt" && days==2) mode=Mode::ReplaceVerifiedReceipt;
      else if (test=="replace-receipt-after-first" && days==2) mode=Mode::ReplaceReceiptAfterFirst;
      else if (test=="replace-receipt-after-second" && days==2) mode=Mode::ReplaceReceiptAfterSecond;
      else if (test=="replace-stage" && days>=2) mode=Mode::ReplaceStage;
      else if (test=="hold-next") mode=Mode::HoldNext;
      else if (test=="hold-cleanup" && days>=2) mode=Mode::HoldCleanup;
      else if (test=="replace-directory" && days==2) mode=Mode::ReplaceDirectory;
      else if (test=="hold-release" && days==2) mode=Mode::HoldRelease;
      else if (test=="hold-first-cut" && days==2) mode=Mode::HoldFirstCut;
      else if (test=="hold-second-cut" && days==2) mode=Mode::HoldSecondCut;
      else if (test=="hold-second-business" && days==2) mode=Mode::HoldSecondBusiness;
      else if (test=="hold-first-receipt" && days>=2) mode=Mode::HoldFirstReceipt;
      else if (test=="hold-second-receipt" && days>=2) mode=Mode::HoldSecondReceipt;
      else if (test=="hold-close" && days>=2) mode=Mode::HoldClose;
      else if (test=="lost-after-publish" && days>=2) mode=Mode::LostAfterPublish;
      else if (test=="lost-primary" && days>=2) mode=Mode::LostPrimary;
      else throw std::invalid_argument("rolling fixture selection");
    }
    return daily_app::run_rolling(argv[2],config,days,daily,mode);
  }
  if (argc==5 && std::string_view(argv[1])=="--test-daily-loss") {
    DailyOptions daily;
    const auto config=Scenario::parse(argv[3],&daily);
    const std::string_view fault=argv[4];
    require(daily.losses && (fault=="stall" || fault=="partial" || fault=="writer" ||
            (daily.losses>=2 && fault=="resume-stall") ||
            (daily.checkpoint && fault=="checkpoint") ||
            (daily.kill_after && daily.losses>=2 && config.count()<200000 &&
             (fault=="before-sync" || fault=="after-sync")) ||
            (daily.kill_after && daily.losses>=2 && fault=="lost-prior") ||
            (daily.kill_after && (fault=="gap" || fault=="replace-writer" || fault=="missing-identity"))),"offline fault selection");
    return daily_app::execute(argv[2],config,daily,config.memory(),fault);
  }
  if (argc==4 && std::string_view(argv[1])=="--daily-groups")
    return daily_app::run_groups(argv[2],Scenario::parse(argv[3]));
  if (argc>1 && std::string_view(argv[1])=="--daily-controller") return daily_app::run_daily(argc,argv);
  if ((argc==2 || argc==3) && std::string_view(argv[1])=="--application-capacity") {
    require(argc==2 || std::string_view(argv[2])=="--functional-only","capacity policy");
    application_capacity(argc==2);
    return 0;
  }
  if (argc==3 && std::string_view(argv[1])=="--exercise-lifecycle") {
    require(std::filesystem::create_directory(argv[2]),"new directory required");
    exercise_lifecycle(argv[2]);
    return 0;
  }
  if (argc==5 && std::string_view(argv[1])=="--inspect") {
    const auto r=[&]{
      try { return RecoveryV2::inspect(argv[2],argv[3],Scenario::parse(argv[4])); }
      catch (...) { std::cerr<<"inspection stopped frozen=1 submits=0\n"; throw; }
    }();
    std::cout<<"segments="<<r.segments<<" orders="<<r.orders<<" fills="<<r.fills
             <<" confirmed="<<r.confirmed<<" lookups="<<r.lookups<<" submits="<<r.submits
             <<" frozen_lots="<<r.frozen_lots<<" unsettled_lots="<<r.unsettled_lots
             <<" interleaved="<<r.interleaved<<" frozen="<<r.frozen<<'\n';
    return r.frozen?2:0;
  }
  if ((argc==4 || argc==5) && std::string_view(argv[1])=="--run") {
    require(argc!=5 || *argv[4],"missing policy path");
    DailyOptions daily;
    const auto config=Scenario::parse(argv[3],&daily);
    if (daily.enabled) {
      require(argc==4,"daily run uses the pinned daily tariff policy");
      return daily_app::execute(argv[2],config,daily,config.memory());
    }
    require(std::filesystem::create_directory(argv[2]),"new directory required");
    std::signal(SIGINT,interrupt_run);
    std::signal(SIGTERM,interrupt_run);
    continuous(argv[2],config,{},Policy::load(argc==5?argv[4]:"",config.day,config.next_day));
    return 0;
  }
  if (argc==2 && std::string_view(argv[1])=="--run-self-test") {
    run_test();
    return 0;
  }
  if (argc==2 && std::string_view(argv[1])=="--self-test") {
    char tmp[]="/tmp/continuous-sim-XXXXXX";
    require(mkdtemp(tmp)!=nullptr,"temporary directory");
    run(tmp,std::array<U,4>{20241128,20241128,20241129,20241202});
    const auto loss=Path(tmp)/"loss";
    require(std::filesystem::create_directory(loss),"loss directory");
    run(loss,std::array<U,1>{20241128},true);
    std::filesystem::remove_all(tmp);
    return 0;
  }
  require(argc>=4 && std::string_view(argv[1])=="--offline",
          "usage: gtrader_continuous_sim --run NEW_DIRECTORY CONFIG | --offline NEW_DIRECTORY YYYYMMDD [YYYYMMDD ...]");
  std::vector<U> days;
  for (int i=3;i<argc;++i) {
    std::string_view s=argv[i];
    U day{};
    auto parsed=std::from_chars(s.data(),s.end(),day);
    require(s.size()==8 && parsed.ec==std::errc{} && parsed.ptr==s.end() &&
            (days.empty() || days.back()<=day) &&
            contracts::TradingDayV1{2,1,std::uint32_t(day)}.valid(),"invalid trading day");
    days.push_back(day);
  }
  require(std::filesystem::create_directory(argv[2]),"new directory required");
  run(argv[2],days);
  return 0;
} catch (const std::exception& e) {
  std::cerr<<"offline simulation stopped: "<<e.what()<<'\n';
  return 1;
}
