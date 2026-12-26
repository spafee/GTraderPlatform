#pragma once
#include "simulation_v1.hpp"
#include "supervisor_v1.hpp"
#include <atomic>
#include <csignal>
#include <deque>
#include <map>

// Private to continuous_sim. The owner alone mutates the business group.
// The input thread publishes immutable quotes. Cold tasks receive closed
// counters and a read-only Source and return a confirmed delivery.
namespace {
using namespace std::chrono_literals;
using Clock=std::chrono::steady_clock;
using End=FencedCounterV1;
using Quote=strategy_sim::NormalizedTopOfBookV1;
using Fact=MemoryRouteFactV1;
constexpr U capital=1000000000000000ULL;
static_assert(std::atomic<bool>::is_always_lock_free);
std::atomic<bool> interrupted{};
void interrupt_run(int) { interrupted.store(true); }

struct Scenario {
  U accounts,strategies,contracts,rounds,segments,slots,interval_us,day,next_day;
  U routes() const { return accounts*strategies*contracts; }
  U count() const { return routes()*rounds; }
  U budget() const { return (1ULL<<20)+(count()<<16); }
  U start(U term) const { return 100+(term-1)*(count()*10+100); }
  static Scenario parse(const Path& path) {
    std::ifstream file(path);
    std::map<std::string,U> fields;
    std::string line;
    while (std::getline(file,line)) {
      const auto pos=line.find('=');
      require(pos!=std::string::npos && pos>0,"expected key=value");
      U n{};
      const auto end=line.data()+line.size();
      auto r=std::from_chars(line.data()+pos+1,end,n);
      require(r.ec==std::errc{} && r.ptr==end &&
              fields.emplace(line.substr(0,pos),n).second,"duplicate or invalid field");
    }
    require(file.eof(),"configuration read");
    auto take=[&](const char* key) {
      auto field=fields.extract(key);
      require(!field.empty(),"missing field");
      return field.mapped();
    };
    Scenario s{take("accounts"),take("strategies"),take("contracts"),take("rounds"),
        take("segments"),take("slots"),take("interval_us"),take("day"),0};
    s.next_day=fields.contains("next_day") ? take("next_day") : s.day;
    const auto date=[](U n){return n>=10000000 && n<=99999999 &&
        gtrader::contracts::TradingDayV1{2,1,std::uint32_t(n)}.valid();};
    require(fields.empty() && date(s.day) && date(s.next_day) && s.next_day>=s.day &&
            (s.segments>=2 || s.next_day==s.day) && s.slots>=2 && s.slots<=64 &&
            s.interval_us<=1000000,"invalid scenario");
    U left=(1ULL<<30)/(s.slots+1+2*s.slots);
    require(left>(1ULL<<20),"segment budget");
    left=(left-(1ULL<<20))>>16;
    for (U n:{s.accounts,s.strategies,s.contracts,s.rounds}) {
      require(n && n<=left,"scenario exceeds working memory");
      left/=n;
    }
    return s;
  }
};

Config layout(const Scenario& s) {
  auto c=initial();
  const auto prototype=c.partitions.front();
  c.partitions.clear();
  c.memory_budget_bytes=s.budget();
  c.active_slots=s.routes();
  c.generation_orders=s.count();
  c.coalesce_archive=true;
  for (U a=0;a<s.accounts;++a) for (U b=0;b<s.strategies;++b)
    for (U k=0;k<s.contracts;++k) {
      auto p=prototype;
      const U i=c.partitions.size();
      auto& h=p.scope;
      h.trading_day=s.day;
      h.account_id=p.strategy.account=p.reference.book.account_id=10+a;
      h.book_id=p.strategy.book=p.reference.book.book_id=300+b;
      h.instrument_id=p.strategy.instrument=p.reference.instrument.instrument_id=99+k;
      h.feed_id=p.strategy.source.feed=20+i;
      h.venue_session_id=100+i;
      h.producer_id=1000+2*i;
      p.correction_producer=h.producer_id+1;
      p.order+=i;
      p.reservation+=i;
      p.plan+=i;
      p.strategy.intent_id_base+=i*s.rounds;
      p.strategy.threshold_ticks+=std::int64_t(b);
      p.order_capacity=p.strategy.max_sequence=s.rounds;
      p.limit=s.strategies*s.contracts;
      c.partitions.push_back(p);
    }
  return c;
}
std::vector<R::Funding> balances(const Config& c,const Scenario& s) {
  std::vector<R::Funding> result;
  for (U a=0;a<s.accounts;++a)
    result.push_back({c.group,10+a,c.partitions.front().reference.currency,capital,100,2});
  return result;
}

struct Confirmed {
  std::unique_ptr<D> receipt;
  U stamp;
};
using Venues=std::vector<std::unique_ptr<End>>;
Confirmed reconcile_run(S::Source src,Config c,Venues venues,Scenario s,Path dir) {
  require(std::filesystem::create_directory(dir),"segment directory");
  const auto tip=src.progress().published;
  auto local=src.copy(dir/"local"),origin=src.copy(dir/"origin");
  require(local && origin && tip==origin->cut.attempted,"cold archive");
  R::BudgetPool pool(2*s.budget());
  auto replay=src.verify(dir/"local",*local,tip,pool);
  require(bool(replay),"verify published segment");
  replay->advance(UINT64_MAX);
  std::vector<R::AccountCut> accounts;
  std::vector<R::PositionCut> positions;
  std::vector<R::OrderCut> orders;
  std::vector<End::History> evidence;
  std::vector<End*> endpoints;
  const U lots=s.count()/s.accounts;
  for (auto f:balances(c,s)) {
    accounts.push_back({f,{tip,lots,0,capital-2*lots,capital-102*lots,100*lots,0,2*lots,0},
                        c.partitions.front().limit});
    for (U k=0;k<s.contracts;++k)
      positions.push_back({f.account,7,99+k,std::int64_t(s.rounds*s.strategies)});
  }
  for (auto& venue:venues) {
    endpoints.push_back(venue.get());
    evidence.push_back(venue->history().value());
    const auto& h=evidence.back();
    require(h.cut.orders==s.rounds && !h.cut.reserved &&
            h.cut.position==std::int64_t(s.rounds),"counter finality");
    for (auto& fact:h.facts()) if (fact.kind==MemoryRouteKindV1::Fill) {
      const auto& plan=fact.plan;
      orders.push_back({plan.account_id,7,plan.instrument_id,plan.order_id,
                        plan.reservation_id,plan.intent_id,{0,1,0,99,0,1,true,false,false,false,false,0}});
    }
  }
  require(orders.size()==s.count(),"missing fills");
  R::Reconciliation proof{*origin,c.group.generation,c.partitions.front().scope.trading_day,
                           accounts,positions,orders,evidence};
  auto pin=std::make_shared<S::Source>(src);
  auto receipt=D::prepare_current(*replay,18,dir/"local",proof,endpoints,
      [origin,weak=std::weak_ptr<S::Source>(pin)]{
        auto current=weak.lock();
        return current && current->progress().published==origin->cut.attempted ?
               origin : std::nullopt;
      },pool,s.budget()/8);
  require(bool(receipt),"counter reconciliation");
  Sink sink(dir,s.budget()/8+6*sizeof(U));
  (void)receipt->submit_once(sink,dir);
  require(receipt->resolve(sink)==D::Status::Confirmed,"settlement unresolved");
  return {std::move(receipt),sink.stamp};
}

struct Pending {
  U term,generation;
  std::future<Confirmed> result;
};

bool ready(auto& task) {
  return task.wait_for(0s)==std::future_status::ready;
}

// Each route owns one outstanding command slot. Keep the slot until the
// simulated receiver and business owner have both accounted for its fill.
template<class Service>
Venues drive(S& owner,const Config& c,const Scenario& s,U term,
             const std::atomic<bool>& pressure,Service service,U& peak) {
  const U day=c.partitions.front().scope.trading_day;
  Venues venues;
  std::vector<End::Channel> channels;
  for (const auto& p:c.partitions) {
    auto end=std::make_unique<End>(p.scope,p.limit,s.rounds,s.rounds*5);
    channels.push_back(end->activate(end->cut().value(),term,0,1).value());
    venues.push_back(std::move(end));
  }
  std::vector<Quote> quotes(s.count());
  std::vector<S::Handle> handles(s.routes());
  std::vector<Fact> commands(s.routes());
  std::atomic<U> published{};
  ServiceThreadV1 input([&](const std::atomic<bool>& stop) {
    auto due=Clock::now();
    for (U i=0;i<s.count() && !stop.load();++i) {
      if (s.interval_us) std::this_thread::sleep_until(due);
      due+=std::chrono::microseconds(s.interval_us);
      const auto& p=c.partitions[i%s.routes()];
      const U t=s.start(term)+10*i;
      quotes[i]={p.strategy.source,i/s.routes()+1,7,p.scope.instrument_id,t+1,t+2,
                 {2,1,std::uint32_t(day)},98,99,2,4};
      published.store(i+1,std::memory_order_release);
    }
  });
  U sent=0,reported=0,now=s.start(term);
  // A control failure closes admissions immediately. Consume reports
  // already owed before surfacing the error. Never retry a quote that
  // may have been consumed or infer settlement of the incomplete cut.
  std::exception_ptr failed;
  bool refused=false;
  while (reported<s.count()) {
    if (!failed && !refused && ((sent+reported)%64==0 || sent==reported)) {
      try { service(); }
      catch (...) { failed=std::current_exception(); }
    }
    const U through=published.load(std::memory_order_acquire);
    bool pause=false;
    if (!failed && !refused && !pressure.load()) {
      auto monitor=owner.monitor(0,1);
      require(bool(monitor),"monitor");
      pause=monitor->protecting || monitor->pending_business+2>monitor->high_rows;
      if (pause && sent==reported) {
        std::this_thread::sleep_for(100us);
        continue;
      }
    }
    const bool blocked=pressure.load() || failed || refused;
    if (blocked && sent==reported) {
      if (failed) std::rethrow_exception(failed);
      throw std::runtime_error(refused ? "admission refused" : "resource pressure");
    }
    if (sent==through && sent==reported) {
      std::this_thread::sleep_for(50us);
      continue;
    }
    runtime::HotPathIoScopeV1 hot;
    if (!blocked && !pause && sent<through && sent-reported<s.routes()) {
      const U k=sent%s.routes();
      const auto& q=quotes[sent];
      const auto& p=c.partitions[k];
      now=q.receive_time_ns+1;
      if (owner.quote(k,q,now,now,handles[k])!=B::Reserved) {
        refused=true;
        continue;
      }
      ++now;
      if (owner.submit(handles[k],now,commands[k])!=B::Submitted) {
        refused=true;
        continue;
      }
      require(venues[k]->try_command(channels[k],term,p.scope,commands[k],
          {q.exchange_time_ns,q.receive_time_ns,now-1,p.strategy.max_age_ns},now)
          ==CounterDispatchV1::Applied,"venue submission");
      ++sent;
      peak=std::max(peak,sent-reported);
    } else {
      const U k=reported%s.routes();
      const auto& p=c.partitions[k];
      const auto& order=commands[k];
      Fact fill{0,MemoryRouteKindV1::Fill,order.plan,order.quote_sequence,
                order.quote_sequence+1,order.plan.order_id,order.plan.order_id,0,1,99};
      require(venues[k]->try_report(p.scope,fill)==CounterDispatchV1::Applied,"venue report");
      require(owner.report(handles[k],p.scope,fill,now)==B::Reported,"business report");
      ++reported;
    }
  }
  if (failed) std::rethrow_exception(failed);
  input.join();
  for (U k=0;k<s.routes();++k) require(venues[k]->revoke(channels[k]),"revoke");
  return venues;
}

void continuous(const Path& dir,const Scenario& s,runtime::JournalCommitIoV1 io={}) {
  Storage storage(dir,{1ULL<<30,2*s.budget(),64ULL<<20,2});
  require(storage.sample(s.slots*s.budget(),s.budget(),s.slots),"resource budget");
  // Reserve for the full configured concurrency, including a not-yet-armed
  // successor and all cold workers. Sample disk only off the owner.
  std::atomic<bool> pressure{};
  ServiceThreadV1 resources([&](const std::atomic<bool>& stop) {
    while (!stop.load()) {
      if (!storage.sample(s.slots*s.budget(),s.budget(),s.slots)) {
        pressure.store(true);
        return;
      }
      std::this_thread::sleep_for(20ms);
    }
  });
  auto c=layout(s);
  const U first=c.group.generation;
  auto session=S::start(c,{c.group,s.day,1,s.start(1)},
      {s.slots,1ULL<<30,18,s.accounts*s.contracts,3*s.count()+1},
      balances(c,s),dir/"primary-1",io);
  require(bool(session),"scenario configuration");
  SupervisorV1 watch(*session,dir);
  std::vector<RollingAccountsV1::Mark> marks;
  for (U k=0;k<s.contracts;++k) marks.push_back({c.partitions[k].reference.instrument,99});
  std::deque<Pending> backlog;
  std::future<bool> retention;
  U retired=0;
  auto service=[&] {
    require(watch.poll(),"supervisor");
    session->poll_drains();
    if (retention.valid()) {
      if (!ready(retention)) return;
      require(retention.get(),"history retention");
    }
    if (backlog.empty() || !ready(backlog.front().result)) return;
    auto& head=backlog.front();
    auto window=session->window(head.generation).value();
    if (window.failed && window.backup_confirmed!=window.published) return;
    auto confirmed=head.result.get();
    require(watch.poll(true),"retirement sample");
    const bool previous_drained=!session->monitor(0,1)->draining;
    require(head.term==retired+1 && session->retire(*confirmed.receipt,head.generation,marks),
            "ordered retirement");
    retention=std::async(std::launch::async,[&storage,first,previous_drained,term=head.term,stamp=confirmed.stamp]{
      return (!previous_drained || storage.finish(first)) && storage.retire(term,stamp);
    });
    ++retired;
    backlog.pop_front();
  };
  // Only pace the synthetic source at a segment boundary when all
  // retained slots are occupied. Never await a writer in a business turn.
  auto drain_until=[&](auto done) {
    const auto deadline=Clock::now()+60s;
    do {
      service();
      if (done()) return;
      require(Clock::now()<deadline,"segment control timeout");
      std::this_thread::sleep_for(100us);
    } while (true);
  };
  U term=1,peak=0;
  for (;;++term) {
    const U day=c.partitions.front().scope.trading_day;
    const U next_day=term>=s.segments/2 ? s.next_day : day;
    require(s.start(term+1)>s.start(term),"simulation clock exhausted");
    auto next=std::async(std::launch::async,[&,term,next_day]{
      auto config=S::successor(c,next_day).value();
      auto prepared=S::prepare(config,{config.group,next_day,term+1,s.start(term+1)},
                                dir/("primary-"+std::to_string(term+1)));
      return std::pair{std::move(config),std::move(prepared)};
    });
    auto venues=drive(*session,c,s,term,pressure,service,peak);
    drain_until([&]{return ready(next) && session->monitor(0,1)->fits_next;});
    auto [config,prepared]=next.get();
    require(prepared && session->arm(*prepared) && session->advance(s.start(term+1)),"advance");
    const U generation=c.group.generation;
    backlog.push_back({term,generation,std::async(std::launch::async,reconcile_run,
        session->source(generation).value(),std::move(c),std::move(venues),s,dir/std::to_string(term))});
    c=std::move(config);
    if (interrupted || term==s.segments) break;
    require(watch.poll(true),"boundary supervision");
  }
  drain_until([&]{return backlog.empty() && !retention.valid() && !session->monitor(0,1)->draining;});
  require(watch.poll(true) && retired==term && session->status(0)->live_segments==1,"final drain");
  auto finish=std::async(std::launch::async,[&]{return storage.finish(first);});
  drain_until([&]{return ready(finish);});
  require(finish.get(),"primary retention");
  resources.request_stop();
  resources.join();
  require(!pressure.load(),"resource pressure");
  const auto stats=storage.stats();
  require(stats.warm+stats.cold==term && stats.primaries==term,"history coverage");
  for (U a=0;a<s.accounts;++a) {
    const U lots=s.rounds*s.strategies*term;
    for (U k=0;k<s.contracts;++k)
      require(session->position(10+a,7,99+k)==std::int64_t(lots),"position carry");
    const auto cash=session->exposure(10+a);
    require(cash && !cash->held && cash->available==capital-102*lots*s.contracts,"cash carry");
  }
  std::cout<<"accounts="<<s.accounts<<" strategies="<<s.strategies<<" contracts="<<s.contracts
           <<" orders="<<term*s.count()<<" reports="<<term*s.count()<<" peak_pending="<<peak
           <<" retired="<<retired<<" warm="<<stats.warm<<" cold="<<stats.cold
           <<" switches="<<watch.switches()<<" failures="<<watch.failures()<<" warnings="<<watch.warnings()
           <<" primaries="<<stats.primaries<<" peak_bytes="<<stats.peak_bytes<<'\n';
}

void run_test() {
  char tmp[]="/tmp/continuous-run-XXXXXX";
  require(mkdtemp(tmp)!=nullptr,"temporary directory");
  const auto path=Path(tmp)/"scenario";
  std::ofstream(path)<<"accounts=2\nstrategies=2\ncontracts=2\nrounds=4\nsegments=6\n"
                        "slots=3\ninterval_us=0\nday=20241128\nnext_day=20241129\n";
  continuous(tmp,Scenario::parse(path));
  const auto failed=Path(tmp)/"failed";
  require(std::filesystem::create_directory(failed),"failure fixture");
  continuous(failed,Scenario::parse(path),{nullptr,nullptr,[](void*,int) noexcept{return -1;}});
  require(std::filesystem::exists(failed/"cold/1/standby"),"replacement coverage");
  std::ofstream(path,std::ios::app)<<"accounts=1\n";
  bool rejected=false;
  try { (void)Scenario::parse(path); } catch (const std::runtime_error&) { rejected=true; }
  require(rejected,"duplicate field accepted");
  std::filesystem::remove_all(tmp);
}
}
