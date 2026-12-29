#pragma once
#include "simulation_v1.hpp"

#include <atomic>
#include <csignal>
#include <climits>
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
inline void interrupt_run(int) { interrupted.store(true); }

struct DailyOptions {
  U enabled{},losses{},checkpoint{},carry{},kill_after{},silence_ms{5000},min_disk{64ULL<<20},checkpoint_every{};
};
struct Scenario {
  U accounts,strategies,contracts,rounds,segments,slots,interval_us,day,next_day;
  U depth=1,mixed{},order_slots{},budget_mib=1024,overlap{};
  // Logical exchange time for delayed reports. Independent of the wall clock feed.
  U drain_ticks{};
  U routes() const { return accounts*strategies*contracts; }
  U count() const { return routes()*rounds; }
  U capacity() const { return order_slots ? order_slots : depth*routes(); }
  U budget() const { return (1ULL<<20)+(count()<<15)+192*capacity(); }
  U memory() const { return budget_mib<<20; }
  U trading_day(U term) const {
    return segments && term>segments/2 ? next_day : day;
  }
  U start(U term) const { return 100+(term-1)*(count()*10+100+drain_ticks); }
  static Scenario parse(const Path& path,DailyOptions* daily=nullptr) {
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
    if (fields.contains("depth")) s.depth=take("depth");
    if (fields.contains("order_slots")) s.order_slots=take("order_slots");
    if (fields.contains("mixed")) s.mixed=take("mixed");
    if (fields.contains("budget_mib")) s.budget_mib=take("budget_mib");
    if (fields.contains("overlap")) s.overlap=take("overlap");
    if (daily && fields.contains("daily")) {
      daily->enabled=take("daily");
      if (fields.contains("owner_losses")) daily->losses=take("owner_losses");
      if (fields.contains("checkpoint")) daily->checkpoint=take("checkpoint");
      if (fields.contains("checkpoint_every")) daily->checkpoint_every=take("checkpoint_every");
      require(!daily->checkpoint_every || daily->checkpoint,"missing checkpoint option");
      if (fields.contains("carry")) daily->carry=take("carry");
      if (fields.contains("kill_after")) daily->kill_after=take("kill_after");
      if (fields.contains("silence_ms")) daily->silence_ms=take("silence_ms");
      if (fields.contains("min_disk")) daily->min_disk=take("min_disk");
      require(daily->silence_ms>10 && daily->silence_ms<=INT_MAX && daily->min_disk>0 &&
              daily->carry<=1 && (!daily->carry || (s.mixed && s.depth>=2 && daily->losses>=3)),
              "invalid daily supervision");
      require(daily->enabled==1 && daily->checkpoint<=1 && (!daily->checkpoint || daily->losses) &&
              !s.overlap && s.depth && s.rounds && daily->losses<=(s.rounds-1)/s.depth &&
              s.segments && s.segments<=s.slots && (s.segments==1 || s.next_day>s.day),
              "invalid daily lifecycle");
    }
    const auto date=[](U n){return n>=10000000 && n<=99999999 &&
        gtrader::contracts::TradingDayV1{2,1,std::uint32_t(n)}.valid();};
    require(fields.empty() && date(s.day) && date(s.next_day) && s.next_day>=s.day &&
            (s.segments>=2 || s.next_day==s.day) && s.slots>=2 && s.slots<=64 &&
            s.depth && s.depth<=s.rounds && s.mixed<=1 && s.overlap<=1 &&
            (!s.overlap || (s.slots>=3 && s.depth>=2 && s.segments!=1)) &&
            s.budget_mib>12 && s.budget_mib<=(UINT64_MAX>>20) &&
            s.interval_us<=1000000,"invalid scenario");
    U left=(s.memory()-(12ULL<<20))/(1+3*s.slots);
    require(left>(1ULL<<20),"segment budget");
    const U allowance=left-(1ULL<<20);
    left=allowance>>15;
    for (U n:{s.accounts,s.strategies,s.contracts,s.rounds}) {
      require(n && n<=left,"scenario exceeds working memory");
      left/=n;
    }
    if (daily && daily->kill_after)
      require(daily->losses && daily->kill_after>(daily->losses-1)*s.depth*s.routes() &&
              daily->kill_after<=(s.rounds-1)*s.routes(),"invalid interruption");
    if (daily && daily->checkpoint) {
      const auto final_rounds=s.rounds-1-(daily->losses-1)*s.depth;
      require(final_rounds*s.routes()>=2,"checkpoint needs a prefix and a suffix");
    }
    require(s.capacity()>=s.depth*s.routes() &&
            s.capacity()<=(allowance-(s.count()<<15))/192,"order slot budget");
    return s;
  }
};

Config layout(const Scenario& s) {
  auto c=initial();
  const auto prototype=c.partitions.front();
  c.partitions.clear();
  c.memory_budget_bytes=s.budget();
  c.active_slots=s.capacity();
  c.prefault_rows=s.count()*(s.mixed ? 6 : 3);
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
      p.strategy.lots=s.mixed ? 2 : 1;
      p.strategy.max_age_ns=5000000000ULL;
      p.correction_capacity=1;
      p.order_capacity=p.strategy.max_sequence=s.rounds;
      p.limit=s.strategies*s.contracts*s.depth*p.strategy.lots;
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

}
