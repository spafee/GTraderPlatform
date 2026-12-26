#ifdef NDEBUG
#undef NDEBUG
#endif
#include "counter_routes_fixture_v1.hpp"
#include "../applications/continuous_sim/timing_v2.hpp"
#include <gtrader/execution_projection/counter_routes_v1.hpp>
#include <sys/resource.h>
#include <variant>

namespace {
namespace api=gtrader::execution_projection::counter;
using Routes=api::CounterRoutesV1;
constexpr U lots=4;
constexpr U depth=4;
#ifdef GTRADER_COUNTER_ALL_NATIVE
constexpr U protocols=5,route_count=5;
#else
// A fourth binding gives the independent input exactly 200000 samples.
// The two IBKR bindings use distinct simulated accounts.
constexpr U protocols=3,route_count=4;
#endif
static_assert(200000%route_count==0);

U peak_rss() {
  rusage usage{};
  require(getrusage(RUSAGE_SELF,&usage)==0 && usage.ru_maxrss>0,"process RSS");
#ifdef __APPLE__
  return U(usage.ru_maxrss);
#else
  return U(usage.ru_maxrss)*1024;
#endif
}

const char* name(api::Vendor v) {
  switch (v) {
    case api::Vendor::Ibkr: return "IBKR";
    case api::Vendor::Cqg: return "CQG";
    case api::Vendor::Fix: return "FIX";
    case api::Vendor::Ctp: return "CTP";
    case api::Vendor::Tap: return "TAP";
  }
  throw std::runtime_error("unexpected counter");
}

struct Sample {
  U a{},b{},c{},d{},order{};
};

template<class F> struct Channel {
  using Fixture=api::RouteFixtureV1<F>;
  Fixture fixture{};
  typename Fixture::Bridge* gateway{};
  U connection{};

  void start(Routes& routes,const api::Binding& binding,U segment,U i,U first) {
    connection=11+i;
    gateway=routes.attach<typename Fixture::Protocol>(i);
    require(gateway && fixture.start(*gateway,binding,segment,connection,first),"activate route");
  }

  void send(const Quote& q,Sample& sample) {
    const auto id=q.sequence;
    api::Ticket ticket{};
    const auto now=q.receive_time_ns+1;
    sample.b=elapsed_ns();
    require(fixture.depth(*gateway,{connection,q.sequence,q.exchange_time_ns,q.receive_time_ns},
                          now,now,ticket)==B::Reserved,"route quote");
    require(fixture.submit(*gateway,ticket,id,now+1)==B::Submitted,"route submit");
    sample.c=elapsed_ns();
    // Verify the actual outbound vendor representation before taking D.
    require(fixture.received(*gateway,id),"counter did not receive the expected order");
    sample.d=elapsed_ns();
    sample.order=ticket.order;
    require(ticket.order && gateway->latest() && *gateway->latest()==q,"normalized book");
    require(fixture.accept(*gateway,id,now+2)==api::Outcome::Applied,"working report");
  }

  void fill(U id,U now) {
    require(fixture.fill(*gateway,id,id,lots,now)==api::Outcome::Applied,"trade report");
  }

  void check(U expected) const {
    using Direction=api::Direction;
    const auto& risk=gateway->positions();
    require(gateway->stage()==api::Stage::Ready && !risk.frozen() &&
            risk.position(Direction::Long)==api::CounterPositionRiskV1::Buckets{expected} &&
            risk.position(Direction::Short)==api::CounterPositionRiskV1::Buckets{},"counter position");
  }
};

using Lane=std::variant<Channel<api::IbkrFixture>,Channel<api::CqgFixture>,Channel<api::FixRouteFixture>
#ifdef GTRADER_COUNTER_ALL_NATIVE
                        ,Channel<api::CtpFixture>,Channel<api::TapFixture>
#endif
                        >;

struct Workload {
  std::array<Lane,route_count> lanes{Channel<api::IbkrFixture>{},Channel<api::CqgFixture>{},
                                    Channel<api::FixRouteFixture>{},
#ifdef GTRADER_COUNTER_ALL_NATIVE
                                    Channel<api::CtpFixture>{},Channel<api::TapFixture>{}
#else
                                    Channel<api::IbkrFixture>{}
#endif
  };
  std::array<Routes::Route,route_count> routes{};
  Scenario scenario;
  Config config;
  std::vector<R::Funding> funds;
  std::vector<Sample> samples;
  U peak_backlog{},peak_pending{},published{};

  explicit Workload(bool full)
      :scenario{route_count,1,1,full?200000/route_count:32,1,2,250,20241128,20241128,depth,
                0,full?500000ULL:0,8192,0},
       config(layout(scenario)),funds(balances(config,scenario)),samples(scenario.count()) {
    config.prefault_rows=4*scenario.count(); // quote, submit, working, fill
    for (U i=0;i<route_count;++i) {
      auto& b=routes[i].binding;
      b=std::visit([i](const auto& lane) {
        using Fixture=typename std::decay_t<decltype(lane)>::Fixture;
        return Fixture::binding(i);
      },lanes[i]);
      routes[i].query_rows=4;
      routes[i].fill_budget=scenario.rounds*lots;
      config.partitions[i]=api::route_partition(b,i,scenario.rounds);
      config.partitions[i].limit=lots*depth;
      require(funds[i].account==b.scope.account_id,"funding order");
      funds[i].currency=b.reference.currency;
    }
  }

  // Each route reserves disjoint event IDs for reports and corrections.
  U first_event(U i) const { return 701+i*(2+lots+1)*scenario.rounds; }

  void observe(const S& owner) {
    const auto monitor=owner.monitor(0,scenario.count());
    require(monitor && !monitor->state.isolated && !monitor->state.denials &&
            !monitor->failed_writers && !monitor->protecting,"owner unavailable");
    peak_backlog=std::max(peak_backlog,monitor->backlog);
    peak_pending=std::max(peak_pending,monitor->state.active);
    published=monitor->published;
  }

  void drive(Routes& group,QuoteFeed& feed) {
    U now=0,done=0;
    const auto complete=[&] {
      std::visit([&](auto& lane){ lane.fill(done/route_count+1,++now); },lanes[done%route_count]);
      ++done;
    };
    for (U i=0;i<samples.size();++i) {
      const auto k=i%route_count;
      if (!feed.arrived(i)) {
        group.warm_next(k);
        while (!feed.arrived(i)) relax_cpu();
      }
      {
        runtime::HotPathIoScopeV1 hot;
        auto q=feed.tick(i);
        // QuoteFeed's original simulation has one venue. Use this route's
        // own venue and calendar, then compare the complete decoded quote.
        q.venue=routes[k].binding.scope.venue_id;
        q.trading_day=routes[k].binding.day();
        auto& m=samples[i];
        std::visit([&](auto& lane){lane.send(q,m);},lanes[k]);
        m.a=feed.record(i,m.b,m.c,m.d);
        now=q.receive_time_ns+3;
        if (i+1-done==depth*route_count) {
          if (!done) {
            const auto state=group.owner().status(0);
            require(state && state->active==depth*route_count,"in-flight depth");
            peak_pending=state->active;
          }
          complete();
        }
      }
      if (i%128==0) observe(group.owner());
    }
    {
      runtime::HotPathIoScopeV1 hot;
      while (done<samples.size()) complete();
    }
  }

  void check_live(const S& owner) {
    for (U i=0;i<route_count;++i) {
      const auto& s=routes[i].binding.scope;
      const auto total=scenario.rounds*lots;
      const auto state=owner.status(i);
      require(state && !state->active && state->available_slots==scenario.capacity() &&
              !state->remaining_orders && !state->remaining_quotes,"unconsumed orders");
      const auto cash=owner.exposure(s.account_id);
      require(cash && !cash->held && cash->filled==total && !cash->frozen_margin &&
              !cash->frozen_fees && cash->commission==2*total && cash->used_margin==100*total &&
              cash->available==capital-102*total,"owner cash");
      require(owner.position(s.account_id,s.venue_id,s.instrument_id)==std::int64_t(total),
              "owner position");
      std::visit([&](const auto& lane){lane.check(total);},lanes[i]);
    }
  }

  void tails() const {
    for (U k=0;k<route_count;++k) {
      // Count later arrivals waiting at this binding's B, excluding the
      // order in service. This cold calculation never polls the producer.
      U through=k,waiting=0;
      for (U i=k;i<samples.size();i+=route_count) {
        through=std::max(through,i);
        while (through+route_count<samples.size() && samples[through+route_count].a<=samples[i].b)
          through+=route_count;
        waiting=std::max(waiting,(through-i)/route_count);
      }
      std::cout<<"counter_route="<<k<<" vendor="<<name(routes[k].binding.vendor)
               <<" input_waiting_peak="<<waiting<<'\n';
      std::vector<U> values;
      values.reserve(scenario.rounds);
      const auto print=[&](const char* label,auto delta) {
        values.clear();
        for (U i=k;i<samples.size();i+=route_count) {
          const auto& m=samples[i];
          require(m.a && m.a<=m.b && m.b<=m.c && m.c<=m.d &&
                  (!i || (samples[i-1].a<=m.a && samples[i-1].d<=m.b)),"nonmonotonic clock");
          values.push_back(delta(m));
        }
        std::ranges::sort(values);
        std::cout<<"counter_route="<<k<<" vendor="<<name(routes[k].binding.vendor)
                 <<" stage="<<label<<" n="<<values.size()
                 <<" p99_ns="<<values[values.size()*99/100]
                 <<" p999_ns="<<values[values.size()*999/1000]
                 <<" max_ns="<<values.back()<<'\n';
      };
      print("AB",[](const Sample& m){return m.b-m.a;});
      print("BC",[](const Sample& m){return m.c-m.b;});
      print("AC",[](const Sample& m){return m.c-m.a;});
      print("AD",[](const Sample& m){return m.d-m.a;});
    }
  }

  void replay(const Path& path,const runtime::ReplaySealV1& seal) const {
    R::BudgetPool pool(config.memory_budget_bytes);
    auto reader=R::open(config,path,seal,&pool);
    require(bool(reader),"open cold replay");
    reader->advance(UINT64_MAX);
    require(reader->complete() && !reader->difference(),"replay diverged");
    for (const auto& f:funds) {
      const auto total=scenario.rounds*lots;
      const R::Cash expected{published,total,0,capital-2*total,capital-102*total,100*total,0,2*total,0};
      require(reader->funds(f)==expected,"replayed cash");
    }
    const auto lines=reader->settlement_lines();
    const auto sequence=reader->execution_sequence();
    require(lines && sequence && lines->size()==samples.size() && sequence->size()==samples.size(),
            "settlement cardinality");
    for (U i=0;i<samples.size();++i) {
      const auto k=i%route_count;
      const auto& s=routes[k].binding.scope;
      const auto& line=(*lines)[i];
      const auto& t=line.original;
      const auto& e=t.envelope;
      const auto n=i/route_count+1;
      // At fill n the stream contains n fills and up to n+depth-1
      // acknowledgments. Draining never adds another order.
      const auto reports=n+std::min(scenario.rounds,n+depth-1);
      require((*sequence)[i]==i+1 && t.order_id==samples[i].order &&
              t.account_id==s.account_id && t.venue_id==s.venue_id && t.instrument_id==s.instrument_id &&
              t.venue_session_id==s.venue_session_id && e.tenant_id==s.tenant_id &&
              t.order_revision==config.partitions[k].revision && e.producer_id==s.producer_id &&
              e.partition_key==s.partition_key && line.source_epoch==s.epoch &&
              e.producer_sequence==reports+1 && e.event_id==first_event(k)+reports-1 &&
              t.execution_id==e.event_id && t.side==contracts::Side::Buy &&
              t.quantity_lots==lots && t.price_ticks==99 && line.effective_lots==lots &&
              line.effective_price_ticks==99 && !line.correction,"replayed fill identity or economics");
    }
  }

  bool run(const Path& path,bool full,bool enforce) {
    Placement placement(full);
    auto group=Routes::start(config,{config.group,scenario.day,1,scenario.start(1)},
                             {2,scenario.memory(),18,scenario.count()},funds,path/"primary",routes,1);
    require(bool(group),"start shared owner");
    for (U i=0;i<route_count;++i)
      std::visit([&](auto& lane){
        lane.start(*group,routes[i].binding,config.group.generation,i,first_event(i));
      },lanes[i]);
    observe(group->owner());
    const auto initial=published;
    const auto planned=group->owner().status(0).value().planned_bytes;
    std::cout<<"counter_load_begin protocols="<<protocols<<" routes="<<route_count
             <<" slots="<<scenario.capacity()<<" orders="<<scenario.count()
             <<" planned_owner_bytes="<<planned<<std::endl;
    QuoteFeed feed(scenario,config,1,1);
    placement.producer();
    feed.publish(scenario.interval_us);
    placement.enter();
    drive(*group,feed);
    placement.leave();
    check_live(group->owner());
    const auto deadline=Clock::now()+60s;
    for (;;) {
      observe(group->owner());
      require(published==initial+4*samples.size(),"incomplete published history");
      const auto window=group->owner().window(config.group.generation);
      require(window && !window->failed,"archive worker failed");
      if (!window->primary_gap) break;
      require(Clock::now()<deadline,"asynchronous archive did not drain");
      std::this_thread::sleep_for(1ms);
    }
    const auto live_rss=peak_rss();
    tails();
    const auto seal=std::async(std::launch::async,
        [source=group->owner().source(config.group.generation).value(),path] {
          return source.copy(path/"copy");
        }).get();
    require(seal && seal->cut.attempted==published,"copy incomplete");
    // Do not keep two full-size owners and their indexes alive together.
    group.reset();
    replay(path/"copy",*seal);
    std::cout<<"counter_protocols="<<protocols<<" routes="<<route_count<<" samples="<<samples.size()
             <<" slots="<<scenario.capacity()<<" inflight_peak="<<peak_pending
             <<" archive_gap_sampled_max="<<peak_backlog<<" archive_gap_final=0"
             <<" published="<<published<<" planned_owner_bytes="<<planned
             <<" live_peak_rss_bytes="<<live_rss<<" peak_rss_bytes="<<peak_rss()
             <<" replay=matched enforce_performance="<<enforce<<'\n';
    return !full || feed.validate(enforce,scenario);
  }
};
}

int main(int argc,char** argv) try {
  const bool full=argc>=2 && std::string_view(argv[1])=="--application-capacity";
  const bool enforce=full && argc==2;
  require(argc==1 || enforce || (full && argc==3 && std::string_view(argv[2])=="--functional-only"),
          "usage: gtrader_counter_routes_load_v1 [--application-capacity [--functional-only]]");
  char tmp[]="/tmp/counter-routes-XXXXXX";
  require(mkdtemp(tmp)!=nullptr,"temporary directory");
  struct Cleanup {
    Path path;
    ~Cleanup() { std::error_code error; std::filesystem::remove_all(path,error); }
  } cleanup{tmp};
  return Workload(full).run(cleanup.path,full,enforce) ? 0 : 1;
} catch (const std::exception& error) {
  std::cerr<<"counter routes failed: "<<error.what()<<'\n';
  return 1;
}
