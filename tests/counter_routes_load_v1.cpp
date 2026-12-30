#ifdef NDEBUG
#undef NDEBUG
#endif
#include "counter_amend_fix_load_v1.hpp"
#include "counter_amend_native_load_v1.hpp"
#include "counter_failure_diagnostic_v1.hpp"
#include "counter_archive_io_v1.hpp"
#include "../applications/continuous_sim/timing_v2.hpp"
#include <gtrader/execution_projection/counter_routes_v1.hpp>
#include <gtrader/execution_projection/counter_audit_v1.hpp>
#include <gtrader/execution_projection/counter_checkpoint_v1.hpp>
#include <gtrader/execution_projection/counter_snapshot_v1.hpp>
#include <gtrader/execution_projection/counter_resources_v1.hpp>
#include <cstdlib>
#include <sys/resource.h>
#include <variant>
#include "counter_portfolio_oracle_v1.hpp"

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
  U a{},b{},c{},d{},order{},ack{};
};

#include "counter_amend_trace_v1.hpp"
#include "counter_mixed_trace_v1.hpp"

template<class F> struct Channel {
  using Fixture=api::RouteFixtureV1<F>;
  Fixture fixture{};
  typename Fixture::Bridge* gateway{};
  U connection{};

  void start(Routes& routes,const api::Binding& binding,U segment,U i,U first,bool amendments) {
    connection=11+i;
    gateway=routes.attach<typename Fixture::Protocol>(i);
    require(gateway && fixture.start(*gateway,binding,segment,connection,first,amendments),"activate route");
  }

  api::Ticket send(const Quote& q,Sample& sample) {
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
    return ticket;
  }

  void fill(U id,U now) {
    require(fixture.fill(*gateway,id,id,lots,now)==api::Outcome::Applied,"trade report");
  }

  api::Amend prepare(const Quote& q) {
    // The original order is confirmed before the timed producer starts.
    // Its timestamps and request cannot enter the amendment distribution.
    Sample setup{};
    const auto t=send(q,setup);
    constexpr bool rename=Fixture::vendor==api::Vendor::Fix || Fixture::vendor==api::Vendor::Cqg;
    const U seq=q.sequence;
    return {t,700000+seq,1,lots-(seq%2),99,Fixture::reference((rename ? 100000 : 0)+seq)};
  }

  template<bool Trace>
  U change(const api::Amend& a,U seq,U rounds,U now,Sample& m,FixTrace* trace) {
    constexpr bool observe=Trace && Fixture::vendor==api::Vendor::Fix;
    using Peer=std::conditional_t<Fixture::vendor==api::Vendor::Fix,
                                  api::FixAmendLoadV1,api::NativeAmendLoadV1<F>>;
    auto& g=*gateway;
    require(g.amend(a,now)==api::AmendResult::Requested,"amend refused or replayed");
    m.c=elapsed_ns();
    require(Peer::received(g,a,seq,rounds),"incorrect native amendment");
    if constexpr (observe) trace->begin();
    m.d=elapsed_ns();
    // Neither encoding nor the peer receiving the message can switch terms.
    require(g.working(a.ticket)==api::WorkingTerms{Fixture::reference(seq),1,lots,0,a.id,100,false},
            "amendment committed before acceptance");
    if constexpr (observe) {
      trace->checked=elapsed_ns();
      require(Peer::accept(g,a,seq,[&](const auto& raw) {
        typename Fixture::Bridge::AmendTiming timing;
        trace->encoded=elapsed_ns();
        const auto result=g.trace_amend_report(connection,raw,now+1,timing);
        trace->decoded=timing.decoded;
        trace->located=timing.located;
        return result;
      }),"amendment not accepted");
    } else require(Peer::accept(g,a,seq,connection,now+1),"amendment not accepted");
    const U ack=elapsed_ns();
    if constexpr (observe) trace->end();
    api::WorkingTerms expected{a.reference,2,a.lots,0,0,99,false};
    require(g.working(a.ticket)==expected,"wrong effective terms");
    require(Peer::fill(g,a,seq,connection,now+2),"amended execution lost");
    expected.filled=a.lots;
    require(g.working(a.ticket)==expected,"unmatched amended fill");
    m.order=a.ticket.order;
    return ack;
  }

  void check(U expected,U held) const {
    using Direction=api::Direction;
    const auto& risk=gateway->positions();
    require(gateway->stage()==api::Stage::Ready && !risk.frozen() &&
            risk.position(Direction::Long)==api::CounterPositionRiskV1::Buckets{expected,0,0,0,held} &&
            risk.position(Direction::Short)==api::CounterPositionRiskV1::Buckets{},"counter position");
  }
};

using Lane=std::variant<Channel<api::IbkrFixture>,Channel<api::CqgFixture>,Channel<api::FixRouteFixture>
#ifdef GTRADER_COUNTER_ALL_NATIVE
                        ,Channel<api::CtpFixture>,Channel<api::TapFixture>
#endif
                        >;

// Both paced paths construct the private FIX W frame inside B-C. Hint
// only its existing storage while idle, without reading a future quote.
void warm_snapshot(Lane& lane) noexcept {
  if (auto* fix=std::get_if<Channel<api::FixRouteFixture>>(&lane))
    fix->fixture.input.warm_encode();
}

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
  const bool amendments;
  Scenario scenario;
  Config config;
  std::vector<R::Funding> funds;
  std::vector<Sample> samples;
  U peak_backlog{},peak_pending{},published{};
  std::vector<api::Amend> requests;
  std::vector<FixTrace> traces;
  U held() const { return amendments ? scenario.rounds/2 : 0; }
  U filled() const { return scenario.rounds*lots-held(); }

  Workload(bool full,bool change)
      :amendments(change),scenario{route_count,1,1,full?200000/route_count:32,1,2,250,20241128,20241128,depth,
                0,full ? 500000ULL : (change ? 32*route_count : 0),8192,0},
       config(layout(scenario)),funds(balances(config,scenario)),samples(scenario.count()) {
    if (amendments) requests.resize(scenario.count());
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
      config.partitions[i].limit=lots*(amendments ? scenario.rounds : depth);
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

  void prepare_changes(Routes& group,const QuoteFeed& feed) {
    for (U i=0;i<requests.size();++i) {
      const auto k=i%route_count;
      auto q=feed.tick(i);
      q.venue=routes[k].binding.scope.venue_id;
      q.trading_day=routes[k].binding.day();
      {
        runtime::HotPathIoScopeV1 hot;
        requests[i]=std::visit([&](auto& lane){return lane.prepare(q);},lanes[k]);
      }
      if (i%128==0) observe(group.owner());
    }
    observe(group.owner());
    require(peak_pending==requests.size(),"missing working order");
  }

  template<bool Trace>
  void drive_changes(Routes& group,QuoteFeed& feed) {
    // The independent producer publishes the index of an immutable change
    // request at A. Do not inspect the request or warm its order before A.
    U now=scenario.start(1)+10*requests.size();
    for (U i=0;i<requests.size();++i) {
      if (!feed.arrived(i)) {
        std::visit([](auto& lane){lane.gateway->warm_amend_writer();},lanes[i%route_count]);
        while (!feed.arrived(i)) relax_cpu();
      }
      {
        runtime::HotPathIoScopeV1 hot;
        auto& m=samples[i];
        m.b=elapsed_ns();
        m.ack=std::visit([&](auto& lane) {
          return lane.template change<Trace>(requests[i],i/route_count+1,scenario.rounds,now,m,
              Trace ? &traces[i/route_count] : nullptr);
        },lanes[i%route_count]);
        m.a=feed.record(i,m.b,m.c,m.d);
        now+=3;
        require(m.ack>=m.d && (!i || samples[i-1].ack<=m.b),"amendment clock");
      }
      if (i%128==0) observe(group.owner());
    }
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
        warm_snapshot(lanes[k]);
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
      const auto total=filled();
      const auto state=owner.status(i);
      require(state && state->active==held()*route_count &&
              state->available_slots+state->active==scenario.capacity() &&
              !state->remaining_orders && !state->remaining_quotes,"unconsumed orders");
      const auto cash=owner.exposure(s.account_id);
      require(cash && cash->held==held() && cash->filled==total && cash->frozen_margin==100*held() &&
              cash->frozen_fees==2*held() && cash->commission==2*total && cash->used_margin==100*total &&
              cash->available==capital-102*(total+held()),"owner cash");
      require(owner.position(s.account_id,s.venue_id,s.instrument_id)==std::int64_t(total),
              "owner position");
      std::visit([&](const auto& lane){lane.check(total,held());},lanes[i]);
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
                 <<" p9999_ns="<<values[values.size()*9999/10000]<<" max_ns="<<values.back()<<'\n';
      };
      print("AB",[](const Sample& m){return m.b-m.a;});
      print("BC",[](const Sample& m){return m.c-m.b;});
      print("AC",[](const Sample& m){return m.c-m.a;});
      print("AD",[](const Sample& m){return m.d-m.a;});
      if (amendments) {
        print("DE",[](const Sample& m){return m.ack-m.d;});
        print("AE",[](const Sample& m){return m.ack-m.a;});
        if (routes[k].binding.vendor==api::Vendor::Fix) confirmation_tail(samples,k,traces);
      }
    }
    if (amendments) {
      std::vector<U> delays;
      delays.reserve(samples.size());
      for (const auto& m:samples) delays.push_back(m.ack-m.a);
      std::ranges::sort(delays);
      std::cout<<"amend_confirmation=AE n="<<delays.size()
               <<" p50_ns="<<delays[delays.size()/2]<<" p99_ns="<<delays[delays.size()*99/100]
               <<" p999_ns="<<delays[delays.size()*999/1000]
               <<" p9999_ns="<<delays[delays.size()*9999/10000]<<" max_ns="<<delays.back()<<'\n';
    }
  }

  U replay(const Path& path,const runtime::ReplaySealV1& seal) const {
    R::BudgetPool pool(config.memory_budget_bytes);
    auto reader=R::open(config,path,seal,&pool);
    require(bool(reader),"open cold replay");
    reader->advance(UINT64_MAX);
    require(reader->complete() && !reader->difference(),"replay diverged");
    for (const auto& f:funds) {
      const auto total=filled();
      const R::Cash expected{published,total,held(),capital-2*total,capital-102*(total+held()),
                             100*total,100*held(),2*total,2*held()};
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
      // The amendment run acknowledges all originals before A. The ordinary
      // run acknowledges up to n+depth-1 originals before the nth fill.
      const auto reports=n+(amendments ? scenario.rounds : std::min(scenario.rounds,n+depth-1));
      const auto quantity=amendments ? lots-(n%2) : lots;
      require((*sequence)[i]==i+1 && t.order_id==samples[i].order &&
              t.account_id==s.account_id && t.venue_id==s.venue_id && t.instrument_id==s.instrument_id &&
              t.venue_session_id==s.venue_session_id && e.tenant_id==s.tenant_id &&
              t.order_revision==config.partitions[k].revision && e.producer_id==s.producer_id &&
              e.partition_key==s.partition_key && line.source_epoch==s.epoch &&
              e.producer_sequence==reports+1 && e.event_id==first_event(k)+reports-1 &&
              t.execution_id==e.event_id && t.side==contracts::Side::Buy &&
              t.quantity_lots==quantity && t.price_ticks==99 && line.effective_lots==quantity &&
              line.effective_price_ticks==99 && !line.correction,"replayed fill identity or economics");
    }
    return lines->size();
  }

  bool run(const Path& path,bool full,bool enforce,bool trace) {
    if (trace) traces.resize(scenario.rounds);
    // Keep a full core available for the asynchronous writer on two-core
    // SMT hosts. The amendment driver retains its original placement.
    Placement placement(full,amendments ? 1 : 2);
    auto group=Routes::start(config,{config.group,scenario.day,1,scenario.start(1)},
                             {2,scenario.memory(),18,scenario.count()},funds,path/"primary",routes,1);
    require(bool(group),"start shared owner");
    for (U i=0;i<route_count;++i)
      std::visit([&](auto& lane){
        lane.start(*group,routes[i].binding,config.group.generation,i,first_event(i),amendments);
      },lanes[i]);
    observe(group->owner());
    const auto initial=published;
    const auto planned=group->owner().status(0).value().planned_bytes;
    std::cout<<"counter_load_begin protocols="<<protocols<<" routes="<<route_count
             <<" slots="<<scenario.capacity()<<" orders="<<scenario.count()
             <<" planned_owner_bytes="<<planned<<std::endl;
    QuoteFeed feed(scenario,config,1,1);
    if (amendments) prepare_changes(*group,feed);
    placement.producer();
    feed.publish(scenario.interval_us,placement.dedicated_feed(),placement.sibling_feed());
    placement.enter();
    const auto scheduling_start=owner_scheduling();
    if (trace) drive_changes<true>(*group,feed);
    else if (amendments) drive_changes<false>(*group,feed);
    else drive(*group,feed);
    const auto scheduling_end=owner_scheduling();
    placement.leave();
    report_owner_scheduling(scheduling_start,scheduling_end);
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
    const U fills=replay(path/"copy",*seal);
    if (amendments) {
      const U confirmed=std::ranges::count_if(samples,[](const Sample& m){return m.ack!=0;});
      const U reduced=std::ranges::count(requests,lots-1,&api::Amend::lots);
      require(confirmed==samples.size() && reduced==held()*route_count,"incomplete amendment mix");
      std::cout<<"amend_protocols="<<protocols<<" routes="<<route_count
               <<" samples="<<samples.size()<<" slots="<<scenario.capacity()
               <<" confirmed="<<confirmed<<" fills="<<fills
               <<" price_only="<<confirmed-reduced<<" price_and_quantity="<<reduced
               <<" held_lots="<<held()*route_count<<" filled_lots="<<filled()*route_count<<'\n';
    }
    std::cout<<"counter_protocols="<<protocols<<" routes="<<route_count<<" samples="<<samples.size()
             <<" slots="<<scenario.capacity()<<" inflight_peak="<<peak_pending
             <<" archive_gap_sampled_max="<<peak_backlog<<" archive_gap_final=0"
             <<" published="<<published<<" planned_owner_bytes="<<planned
             <<" live_peak_rss_bytes="<<live_rss<<" peak_rss_bytes="<<peak_rss()
             <<" replay=matched enforce_performance="<<enforce<<'\n';
    return !full || feed.validate(enforce,scenario,true);
  }
};
#include "counter_continuation_v1.hpp"
#include "counter_mixed_load_v1.hpp"
}

int main(int argc,char** argv) try {
  const bool long_run=argc==2 && std::string_view(argv[1])=="--joint-retention";
  const bool inherited=argc==3 && std::string_view(argv[2])=="--inherit-cpus";
  const bool burst_trace=(argc==2 || inherited) && std::string_view(argv[1])=="--joint-retention-trace";
  const bool joint=argc>=2 && std::string_view(argv[1])=="--joint";
  const bool retention=argc==2 && std::string_view(argv[1])=="--retention";
  const bool trace=argc>=2 && std::string_view(argv[1])=="--amend-trace";
  const bool amendments=trace || (argc>=2 && std::string_view(argv[1])=="--amend");
  const bool mixed_trace=argc>=2 && std::string_view(argv[1])=="--mixed-trace";
  const bool mixed=mixed_trace || (argc>=2 && std::string_view(argv[1])=="--mixed");
  if (burst_trace) argc=1;
  else if (amendments || mixed || retention || joint || long_run) { --argc; ++argv; }
  const bool full=argc>=2 && std::string_view(argv[1])=="--application-capacity";
  require(!(trace || mixed_trace) || !full || (argc==3 && std::string_view(argv[2])=="--functional-only"),
          "tracing is diagnostic only");
  const char* gate=std::getenv("GTRADER_ENFORCE_PERFORMANCE");
  const bool enforce=full && argc==2 && (!amendments || (gate && std::string_view(gate)=="1"));
  require(argc==1 || (full && argc==2) || (full && argc==3 && std::string_view(argv[2])=="--functional-only"),
          "usage: gtrader_counter_routes_load_v1 [--amend|--amend-trace|--mixed|--mixed-trace|--retention|--joint|--joint-retention] [--application-capacity [--functional-only]] or --joint-retention-trace [--inherit-cpus]");
  char tmp[]="/tmp/counter-routes-XXXXXX";
  require(mkdtemp(tmp)!=nullptr,"temporary directory");
  struct Cleanup {
    Path path;
    ~Cleanup() { std::error_code error; std::filesystem::remove_all(path,error); }
  } cleanup{tmp};
  if (burst_trace) return MixedLoad(false,64,true).run<true>(cleanup.path,false,false,inherited) ? 0 : 1;
  if (long_run) return MixedLoad(false,64,true).run(cleanup.path,false,false) ? 0 : 1;
  if (joint) return MixedLoad(full,10,true).run(cleanup.path,full,enforce) ? 0 : 1;
  if (retention) return MixedLoad(false,64).run(cleanup.path,false,false) ? 0 : 1;
  if (mixed && !full) MixedLoad(false).interleaved(cleanup.path);
  if (mixed_trace) return MixedLoad(full).run<true>(cleanup.path,full,false) ? 0 : 1;
  if (mixed) return MixedLoad(full).run(cleanup.path,full,enforce) ? 0 : 1;
  return Workload(full,amendments).run(cleanup.path,full,enforce,trace) ? 0 : 1;
} catch (const std::exception& error) {
  std::cerr<<"counter routes failed: "<<error.what()<<'\n';
  return 1;
}
