#pragma once
#include "daily_controller_v1.hpp"
#include <mutex>
#include <time.h>

namespace {
namespace daily_app {
namespace rolling {
using Book=RollingAccountsV1;
using I=std::int64_t;

// The first two synthetic sessions are explicit. Later sessions skip weekends.
// The first cut after a settlement uses tomorrow's terms on today's venue.
struct Calendar {
  std::vector<U> dates;
  Calendar(const Scenario& s,U days):dates{s.day,s.next_day} {
    using namespace std::chrono;
    sys_days date=year(int(s.next_day/10000))/unsigned(s.next_day/100%100)/unsigned(s.next_day%100);
    while (dates.size()<=days) {
      do { date+=std::chrono::days{1}; } while (weekday{date}.iso_encoding()>5);
      const year_month_day next{date};
      require(int(next.year())<=9999,"rolling calendar overflow");
      dates.push_back(U(int(next.year()))*10000+unsigned(next.month())*100+unsigned(next.day()));
    }
  }
  U venue(U term) const { return dates.at(term==1 ? 0 : term/2-1); }
  std::vector<S::Tariff> rates(const Scenario& s,U index) const {
    std::vector<S::Tariff> result;
    for (U a=0;a<s.accounts;++a) for (U k=0;k<s.contracts;++k)
      result.push_back({41+index,10+a,dates.at(index),99,100,1+(a+k+index)%2,1,2,7,99+k});
    return result;
  }
  struct Close {
    std::vector<Book::Mark> marks;
    std::vector<Book::DayEnd> terms;
  };
  Close closing(const Config& c,const Scenario& s,U index) const {
    Close close;
    for (U k=0;k<s.contracts;++k)
      close.marks.push_back({c.partitions.at(k).reference.instrument,98+I((index+k)%3)});
    for (const auto& t:rates(s,index))
      close.terms.push_back({t,100,1,Book::Rounding::HalfUp});
    return close;
  }
};

// One independent publisher, one absolute schedule. No restart of the clock
// after a rollover. Only small, explicit replay fixtures can wait for slots.
struct Feed {
  struct alignas(64) Sample {
    Quote quote;
    alignas(64) U a{};
    U b{},c{},d{};
    bool active{};
  };
  // One fixed cell per segment. The close worker only writes the cut and
  // receipt fields of the second segment. Read them only after its future joins.
  struct Timing {
    U entered{},published{},confirmed{},pending{},prepared{},cleanup{};
    U directory{},dispatch{},seal{},release{},notice{},collect{},release_cpu{},cpu_valid{};
    U in_flight{},queued{};
    struct Cut {
      U elapsed{},copies{},replay{},project{},retain{};
      U owner_check{},proof_encode{},proof_publish{},file_bind{},proof_check{},owner_recheck{},file_register{};
      // Open includes stamping and path setup. Directory includes return
      // from write(). These are wall intervals, including scheduling delay.
      U proof_open{},proof_write{},proof_sync{},proof_close{},proof_directory{};
      U stage{},stage_launch{},stage_join{};
      S::Source::CopyTimings archives{};
      void print(const char* side) const {
        std::cerr<<' '<<side<<"_stage_launch_ns="<<stage_launch
                 <<' '<<side<<"_stage_join_ns="<<stage_join
                 <<' '<<side<<"_stage_ns="<<stage<<' '<<side<<"_cut_ns="<<elapsed<<' '<<side<<"_copies_ns="<<copies
                 <<' '<<side<<"_replay_ns="<<replay<<' '<<side<<"_project_ns="<<project
                 <<' '<<side<<"_retain_ns="<<retain
                 <<' '<<side<<"_owner_check_ns="<<owner_check
                 <<' '<<side<<"_proof_encode_ns="<<proof_encode
                 <<' '<<side<<"_proof_publish_ns="<<proof_publish
                 <<' '<<side<<"_proof_open_ns="<<proof_open
                 <<' '<<side<<"_proof_write_ns="<<proof_write
                 <<' '<<side<<"_proof_sync_ns="<<proof_sync
                 <<' '<<side<<"_proof_close_ns="<<proof_close
                 <<' '<<side<<"_proof_directory_ns="<<proof_directory
                 <<' '<<side<<"_file_bind_ns="<<file_bind
                 <<' '<<side<<"_proof_check_ns="<<proof_check
                 <<' '<<side<<"_owner_recheck_ns="<<owner_recheck
                 <<' '<<side<<"_file_register_ns="<<file_register;
        constexpr std::array roles{"local","origin","controller"};
        for (U i=0;i<archives.size();++i) {
          const auto& t=archives[i];
          const auto field=[&](const char* key,U value) {
            std::cerr<<' '<<side<<'_'<<roles[i]<<'_'<<key<<'='<<value;
          };
          field("elapsed_ns",t.elapsed);
          field("write_ns",t.write);
          field("sync_ns",t.sync);
          field("readback_ns",t.readback);
          field("other_ns",t.elapsed-t.write-t.sync-t.readback);
          field("bytes",t.bytes);
          field("commits",t.commits);
        }
      }
    } cut[2];
    struct Receipt {
      U elapsed{},intent{},write{},lookup{},verify{},blocks{};
      U submit_calls{},lookup_calls{};
      U lookup_open{},lookup_sync{},lookup_close{},lookup_read{},lookup_stamp{},lookup_resolve{};
      U pending{},encode{},open{},payload{},sync{},close{},link{};
      void print(const char* side) const {
        std::cerr<<' '<<side<<"_receipt_ns="<<elapsed
                 <<' '<<side<<"_intent_ns="<<intent<<' '<<side<<"_write_ns="<<write
                 <<' '<<side<<"_lookup_ns="<<lookup<<' '<<side<<"_verify_ns="<<verify
                 <<' '<<side<<"_lookup_open_ns="<<lookup_open
                 <<' '<<side<<"_lookup_sync_ns="<<lookup_sync
                 <<' '<<side<<"_lookup_close_ns="<<lookup_close
                 <<' '<<side<<"_lookup_read_ns="<<lookup_read
                 <<' '<<side<<"_lookup_stamp_ns="<<lookup_stamp
                 <<' '<<side<<"_lookup_resolve_ns="<<lookup_resolve
                 <<' '<<side<<"_pending_ns="<<pending
                 <<' '<<side<<"_pending_encode_ns="<<encode
                 <<' '<<side<<"_pending_open_ns="<<open
                 <<' '<<side<<"_pending_write_ns="<<payload
                 <<' '<<side<<"_pending_sync_ns="<<sync
                 <<' '<<side<<"_pending_close_ns="<<close
                 <<' '<<side<<"_pending_link_ns="<<link
                 <<' '<<side<<"_blocks="<<blocks
                 <<' '<<side<<"_submit_calls="<<submit_calls
                 <<' '<<side<<"_lookup_calls="<<lookup_calls;
      }
    } receipt[2];
    S::Retirement::PrimaryJoin primary[2];
    S::Retirement::ReplicaJoin replica[2];
  };
  std::vector<Timing> timing;
  std::vector<Sample> rows;
  std::vector<U> pauses,preparation,boundaries;
  alignas(64) std::atomic<U> published{};
  alignas(64) U backlog{},lag{},first{},completed{},peak{},refused{},start_ns{},step_ns{};
  ServiceThreadV1 thread;
  Feed(const Controller& d,const Calendar& calendar,U terms) {
    const auto& s=d.s;
    auto c=d.c;
    timing.resize(terms);
    rows.reserve(s.count()*terms);
    pauses.reserve(terms-1);
    preparation.reserve(terms-1);
    boundaries.reserve(terms-1);
    U t=100;
    for (U term=1;term<=terms;++term) {
      if (term>1) c=S::successor(c,calendar.venue(term)).value();
      for (U i=0;i<s.count();++i) {
        const auto& p=c.partitions[i%s.routes()];
        t+=10;
        rows.push_back({{p.strategy.source,i/s.routes()+1,7,p.scope.instrument_id,t+1,t+2,
                        {2,1,std::uint32_t(p.scope.trading_day)},98,99,2,4}});
      }
      t+=10;
    }
  }
  void start(U interval,bool dedicated,bool sibling) {
    thread.start([this,interval,dedicated,sibling](const auto& stop) {
      const auto start=Clock::now();
      start_ns=U(std::chrono::duration_cast<std::chrono::nanoseconds>(start.time_since_epoch()).count());
      step_ns=interval*1000;
      for (U i=0;i<rows.size() && !stop.load() && !interrupted.load();++i) {
        const auto due=start+std::chrono::microseconds(i*interval);
        wait_for_tick(due,interval,dedicated,sibling);
        rows[i].a=elapsed_ns();
        published.store(i+1,std::memory_order_release);
      }
    });
  }
  void trade(Controller& d,S& owner,Guard& guard,auto service) {
    const auto active=elapsed_ns();
    const auto& s=d.s;
    const auto offset=(d.term-1)*s.count();
    if (offset) timing[d.term-1].entered=active;
    auto& tickets=d.w.tickets;
    U now=0,reported=0;
    auto fill=[&] {
      const auto k=reported%s.routes();
      const auto& ticket=tickets[reported++%tickets.size()];
      d.apply(owner,k,ticket.handle,d.fill(k,ticket.command,d.lots()),now);
    };
    for (U i=0;i<s.count();++i) {
      const U k=i%s.routes(),index=offset+i;
      auto& row=rows[index];
      auto& ticket=tickets[i%tickets.size()];
      if (i%8==0) guard.check();
      if (i%8==0 || s.count()-i<8) service();
      // Warm the next lane and publication-independent storage only.
      // Do not read the quote until its release has been observed.
      owner.warm_next(k);
#if defined(__GNUC__) || defined(__clang__)
      __builtin_prefetch(&row.quote);
      __builtin_prefetch(&ticket,1);
      __builtin_prefetch(d.w.venues[k].get());
#endif
      U tip,spins=0;
      while ((tip=published.load(std::memory_order_acquire))<=index) {
        require(!interrupted.load(),"rolling interrupted");
        if (s.interval_us>1000) { guard.check(); std::this_thread::sleep_for(100us); }
        else {
          // The initial prefetch can precede A by an entire feed period.
          // Keep the account, order and strategy working set resident.
          if (++spins%1024==0) owner.warm_next(k);
          relax_cpu();
        }
      }
      require(!interrupted.load(),"rolling interrupted");
      backlog=std::max(backlog,tip-index-1);
      const auto t=d.clock_at(i);
      now=t+5;
      try {
        runtime::HotPathIoScopeV1 hot;
        row.b=elapsed_ns();
        // Sample the supervisor only after a refusal. A concurrent block
        // describes the observed state, not necessarily the cause.
        if (owner.quote(k,row.quote,t+3,t+3,ticket.handle)!=B::Reserved)
          throw std::runtime_error(guard.supervisor.blocked() ?
              "daily supervisor blocked at rolling quote" : "rolling quote");
        if (owner.submit(ticket.handle,t+4,ticket.command)!=B::Submitted)
          throw std::runtime_error(guard.supervisor.blocked() ?
              "daily supervisor blocked at rolling submit" : "rolling submit");
        row.c=elapsed_ns();
        d.dispatch(k,ticket.command,t);
        row.d=elapsed_ns();
      } catch (...) { ++refused; throw; }
      row.active=row.a>=active;
      ++completed;
      lag=std::max(lag,row.b-row.a);
      while (row.d-rows[first].d>=1000000000) ++first;
      peak=std::max(peak,completed-first);
      // Maintain the requested live depth. Drain the final outstanding
      // reports alongside later orders instead of queuing a burst at roll.
      if (i+1>=tickets.size()) {
        fill();
        if (i+1>reported && s.count()-i<=tickets.size()) fill();
      }
    }
    while (reported<s.count()) fill();
    d.w.close();
    guard.check(true);
    d.count=s.count();
    // Entry to trade follows the new segment's admission and supervisor
    // checks. Reuse its timestamp, without waiting for the next scheduled A.
    if (offset) boundaries.push_back(active);
  }
  // Called outside run(), including after fencing on a missed boundary.
  // Never inspect a sample the consumer has not acquired from the producer.
  void trace(U count) const {
    for (U i=0;i<timing.size() && i<completed/count;++i) {
      const auto& t=timing[i];
      if (!t.published) break;
      const auto& first_row=rows[i*count];
      U slow=0;
      for (U n=i*count;n<(i+1)*count;++n) slow+=CorePhase::over(rows[n].b,rows[n].c);
      std::cerr<<"rolling_timing term="<<i+1<<" published="<<t.published
               <<" confirmed="<<t.confirmed<<" gap="<<t.published-t.confirmed
               <<" in_flight="<<t.in_flight<<" queued="<<t.queued
               <<" pending="<<t.pending<<" due_ns="<<i*count*step_ns
               <<" entered_ns="<<(t.entered>start_ns ? t.entered-start_ns : 0)
               <<" first_a_ns="<<first_row.a-start_ns<<" first_b_ns="<<first_row.b-start_ns
               <<" last_d_ns="<<rows[(i+1)*count-1].d-start_ns<<" slow_bc="<<slow;
      t.cut[0].print("first");
      t.cut[1].print("second");
      t.receipt[0].print("first");
      t.receipt[1].print("second");
      for (U side=0;side<2;++side) {
        const auto& r=t.replica[side];
        const char* replica=side ? " second_replica_" : " first_replica_";
        std::cerr<<replica<<"attempt="<<r.attempt<<replica<<"published="<<r.published
                 <<replica<<"confirmed="<<r.confirmed<<replica<<"in_flight="<<r.in_flight
                 <<replica<<"queued="<<r.queued<<replica<<"final="<<r.final_confirmed
                 <<replica<<"join_ns="<<r.join_ns;
        const auto& p=t.primary[side];
        const char* prefix=side ? " second_primary_" : " first_primary_";
        std::cerr<<prefix<<"published="<<p.published<<prefix<<"confirmed="<<p.confirmed
                 <<prefix<<"in_flight="<<p.in_flight<<prefix<<"queued="<<p.queued
                 <<prefix<<"verified="<<p.verified<<prefix<<"join_ns="<<p.join_ns
                 <<prefix<<"early_seal="<<p.early_seal<<prefix<<"recheck_ns="<<p.recheck_ns
                 <<prefix<<"join_phase="<<static_cast<U>(p.phase)
                 <<prefix<<"write_ns="<<p.io.write<<prefix<<"sync_ns="<<p.io.sync
                 <<prefix<<"longest_write_ns="<<p.longest_write_ns
                 <<prefix<<"longest_sync_ns="<<p.longest_sync_ns
                 <<prefix<<"bytes="<<p.io.bytes<<prefix<<"sync_calls="<<p.io.commits
                 <<prefix<<"readback_ns="<<p.io.readback;
      }
      std::cerr<<" cleanup_dispatch_ns="<<t.dispatch<<" cleanup_seal_ns="<<t.seal
               <<" cleanup_release_ns="<<t.release<<" cleanup_notice_ns="<<t.notice
               <<" cleanup_collect_ns="<<t.collect<<" cleanup_release_cpu_ns="<<t.release_cpu
               <<" cleanup_cpu_valid="<<t.cpu_valid<<" cleanup_ns="<<t.cleanup<<" directory_ns="<<t.directory<<" prepared_ns="<<t.prepared<<'\n';
    }
  }
  // All routes are complete round robins, including the active tail.
  // Reuse one route's scratch across stages, after the producer has stopped.
  void diagnostics(const Scenario& s) {
    thread.join();
    require(published==rows.size() && completed==rows.size() && !refused,"incomplete rolling feed");
    require((boundaries.size()+1)*s.count()==rows.size() && boundaries.size()==pauses.size(),
            "rolling boundary coverage");
    for (U i=0;i<boundaries.size();++i) {
      const auto next=(i+1)*s.count(),last=rows[next-1].d;
      require(last<=boundaries[i] && boundaries[i]<=rows[next].b,"rolling boundary order");
      boundaries[i]-=last;
      require(boundaries[i]>=pauses[i],"rolling transition coverage");
    }
    std::array<U,20> total{},over{};
    const auto routes=s.routes(),n=rows.size()/routes;
    std::vector<U> values(n);
    for (U k=0;k<routes;++k) {
      std::array<U,4> starts{},slow{};
      for (U i=k;i<rows.size();i+=routes) {
        const auto& x=rows[i];
        require(x.a>=start_ns+i*step_ns && x.a<=x.b && x.b<=x.c && x.c<=x.d &&
                (!i || rows[i-1].d<=x.d),"rolling clock order");
        const auto bin=CorePhase::window(x.b),bucket=CorePhase::bucket(x.b,x.c);
        ++total[bin];
        ++starts[bucket];
        if (CorePhase::over(x.b,x.c)) { ++over[bin];++slow[bucket]; }
      }
      std::cout<<"binding_core_phase="<<k<<" over_total=";
      for (U i=0;i<starts.size();++i) std::cout<<(i?",":"")<<slow[i]<<"/"<<starts[i];
      std::cout<<'\n';
      auto tail=[&](const char* name,U budget,auto duration) {
        for (U i=0;i<n;++i) values[i]=duration(rows[i*routes+k]);
        std::ranges::sort(values);
        std::cout<<"binding_tail="<<k<<" stage="<<name<<" n="<<n
                 <<" p99_ns="<<values[n*99/100]<<" p999_ns="<<values[n*999/1000]
                 <<" p9999_ns="<<values[n*9999/10000]<<" max_ns="<<values.back()
                 <<" budget_ns="<<budget<<" over_budget="
                 <<(values.end()-std::upper_bound(values.begin(),values.end(),budget))<<'\n';
      };
      tail("AB",50000,[](const Sample& x){return x.b-x.a;});
      tail("BC",10000,[](const Sample& x){return x.c-x.b;});
      tail("AC",50000,[](const Sample& x){return x.c-x.a;});
      tail("AD",100000,[](const Sample& x){return x.d-x.a;});
    }
    std::cout<<"application_core_over_10us_by_phase_50us=";
    for (U i=0;i<total.size();++i) std::cout<<(i?",":"")<<over[i]<<"/"<<total[i];
    std::cout<<'\n';
    CoreCadence::report_bc(rows,values,std::cerr);
  }
  void report(const Scenario& s) {
    const auto p99=[](auto& values) {
      std::ranges::sort(values);
      return values.at(values.size()*99/100);
    };
    {
      // All samples passed the schedule and A/B/C/D order checks above.
      // Reuse the wakeup scratch and join the maximum before sorting.
      const U n=rows.size();
      std::vector<U> values(n);
      const auto due=[&](U i){ return start_ns+i*step_ns; };
      const auto over_ms=[&] {
        return values.end()-std::upper_bound(values.begin(),values.end(),1000000ULL);
      };
      for (U i=0;i<n;++i) values[i]=rows[i].a-due(i);
      std::cout<<" wakeup_p99_ns="<<p99(values)<<" wakeup_p999_ns="<<values[n*999/1000]
               <<" wakeup_p9999_ns="<<values[n*9999/10000]<<" wakeup_max_ns="<<values.back()
               <<" wakeup_p50_ns="<<values[n/2]<<" wakeup_over_1ms="<<over_ms();
      U peak_index=0;
      for (U i=0;i<n;++i) {
        values[i]=rows[i].d-due(i);
        if (values[i]>values[peak_index]) peak_index=i;
      }
      const auto& x=rows[peak_index];
      std::cout<<" plan_d_p99_ns="<<p99(values)<<" plan_d_p50_ns="<<values[n/2]
               <<" plan_d_p999_ns="<<values[n*999/1000]<<" plan_d_max_ns="<<values.back()
               <<" plan_d_over_1ms="<<over_ms()<<" plan_d_index="<<peak_index
               <<" plan_d_term="<<1+peak_index/s.count()<<" plan_d_binding="<<peak_index%s.routes()
               <<" plan_d_due_ns="<<due(peak_index)<<" plan_d_a_ns="<<x.a
               <<" plan_d_b_ns="<<x.b<<" plan_d_c_ns="<<x.c<<" plan_d_d_ns="<<x.d;
    }
    std::cout<<" orders="<<completed<<" peak="<<peak<<" refused="<<refused
             <<" backlog_peak="<<backlog<<" max_queue_ns="<<lag
             <<" rotations="<<pauses.size()<<" rotation_p99_ns="<<p99(pauses)
             <<" rotation_max_ns="<<pauses.back()<<" prepare_p99_ns="<<p99(preparation)
             <<" prepare_max_ns="<<preparation.back()
             <<" boundaries="<<boundaries.size()<<" boundary_p99_ns="<<p99(boundaries)
             <<" boundary_max_ns="<<boundaries.back();
    // Every publication counts in the primary distribution. The diagnostic
    // subset includes all quotes published after their segment was ready,
    // even those delayed behind a burst from the previous boundary.
    for (bool active:{false,true}) {
      std::vector<U> bc,ac,ad;
      for (auto* v:{&bc,&ac,&ad}) v->reserve(rows.size());
      for (const auto& x:rows) {
        if (active && !x.active) continue;
        bc.push_back(x.c-x.b);
        ac.push_back(x.c-x.a);
        ad.push_back(x.d-x.a);
      }
      const auto prefix=active ? " active_" : " ";
      std::cout<<prefix<<"samples="<<bc.size();
      if (bc.empty()) continue;
      std::cout<<prefix<<"BC_p99_ns="<<p99(bc)<<prefix<<"AC_p99_ns="<<p99(ac)
               <<prefix<<"AD_p99_ns="<<p99(ad);
    }
  }
};

// Independent arithmetic for the synthetic fixture. Each tick is 100 minor
// units. Mark the carry from yesterday's mark and new purchases from 99.
struct Expected {
  std::vector<I> balances;
  explicit Expected(U accounts):balances(accounts,I(capital)) {}
  struct Day {
    U day;
    I fees,mtm,balance;
    void print() const {
      std::cout<<"rolling_day day="<<day<<" fees="<<fees
               <<" mtm="<<mtm<<" receipts=2 balance_first="<<balance<<std::endl;
    }
  };
  Day check(const Controller& d,const S& owner,const Calendar& calendar,U index) {
    const auto& s=d.s;
    const auto& book=owner.settled();
    const U per=s.strategies*s.rounds*d.lots();
    const I opened=I(2*per),prior=I(index)*opened;
    I total_fee=0,total_pnl=0;
    require(book.daily_size()==s.accounts*s.contracts && book.accounts().size()==s.accounts,
            "rolling account coverage");
    for (U a=0;a<s.accounts;++a) {
      I fee=0,pnl=0;
      const auto opening=balances[a];
      for (U k=0;k<s.contracts;++k) {
        const auto key=Book::Key{10+a,7,99+k};
        const auto row=book.statement(key).value();
        const I mark=98+I((index+k)%3),last=index ? 98+I((index-1+k)%3) : 0;
        const I cost=opened*I(1+(index+a+k)%2);
        const I mtm=100*(prior*(mark-last)+opened*(mark-99));
        require(row.day==calendar.dates[index] && row.version==41+index && row.opening==opening &&
                row.opened==U(opened) && row.prior_lots==prior && row.prior_ticks==last &&
                row.mark_ticks==mark && row.position==prior+opened && row.commission==cost &&
                row.mtm_pnl==mtm && !row.closed_pnl && row.used_margin==100*row.position &&
                book.position(10+a,7,99+k)==row.position &&
                owner.position(10+a,7,99+k)==row.position+I(per),"rolling statement");
        fee+=cost;
        pnl+=mtm;
      }
      const auto& cash=book.accounts().at(10+a);
      const I balance=opening+pnl-fee,margin=100*(prior+opened)*I(s.contracts);
      const U live=s.contracts*per;
      require(cash.balance==balance && cash.available==balance-margin && cash.commission==fee &&
              cash.realized==pnl && cash.used_margin==margin && balance-margin>=I(102*live) &&
              owner.exposure(10+a)==S::Exposure{0,live,2*live,100*live,0,0,U(balance-margin)-102*live},
              "rolling balance or reserve");
      balances[a]=balance;
      total_fee+=fee;
      total_pnl+=pnl;
    }
    return {calendar.dates[index],total_fee,total_pnl,balances.front()};
  }
};

// Only cold settlement workers publish new entries. Each immutable
// entry is visible to the supervisor after the release store, even while
// the next segment is being recorded. The owner never scans this list.
class Retained {
  struct Entry {
    Path path;
    Metadata expected;
    bool intact() const { return sealed_metadata(path)==expected; }
  };
  std::vector<Entry> entries;
  std::atomic<U> published{};
  std::mutex append_mutex; // cold publishers only, never the owner or supervisor
  std::atomic<bool> lost{};
  U cursor{}; // one supervisor at a time
public:
  explicit Retained(U segments):entries(1+7*segments) {}
  void append(std::initializer_list<Path> files) {
    std::lock_guard lock(append_mutex);
    U n=published.load();
    for (const auto& path:files) entries.at(n++)={path,sealed_metadata(path).value()};
    published.store(n,std::memory_order_release);
  }
  // Capture before pinning. The two cold workers can finish out of order,
  // so assign the stable range only when the entire cut is ready to publish.
  using Cut=std::array<Entry,4>;
  static Cut bind(std::array<Path,4> files) {
    Cut cut;
    for (U i=0;i<cut.size();++i) {
      cut[i].path=std::move(files[i]);
      cut[i].expected=sealed_metadata(cut[i].path).value();
    }
    return cut;
  }
  U register_cut(Cut&& cut) {
    std::lock_guard lock(append_mutex);
    const U start=published.load();
    for (U i=0;i<cut.size();++i) {
      require(cut[i].intact(),"rolling proof changed before registration");
      entries.at(start+i)=std::move(cut[i]);
    }
    published.store(start+cut.size(),std::memory_order_release);
    return start;
  }
  // The delivery worker checks the same immutable identities, without
  // borrowing the supervisor's cursor or locking out its periodic audit.
  bool audit_cut(U start) const {
    const U n=published.load(std::memory_order_acquire);
    constexpr U count=std::tuple_size_v<Cut>;
    if (start>n || count>n-start) return false;
    for (U i=0;i<count;++i) if (!entries[start+i].intact()) return false;
    return !lost.load();
  }
  // At most 64 lstat calls per tick. No payload read on a live session.
  // Loss is sticky, including across the handoff to the restart guard.
  bool audit(bool full=false) {
    if (lost.load()) return false;
    const U n=published.load(std::memory_order_acquire);
    if (full) cursor=0;
    for (U left=full?n:std::min<U>(n,64);left;--left) {
      const auto& e=entries[cursor];
      cursor=(cursor+1)%n;
      if (!e.intact()) { lost=true;return false; }
    }
    return true;
  }
};

enum class Mode {
  Continuous,Fixture,HoldNext,HoldClose,HoldFirstReceipt,HoldSecondReceipt,HoldCleanup,
  HoldRelease,ReplaceDirectory,LostPrimary,LostAfterPublish,ReplaceStage,ReplaceBoundProof,
  ReplaceRegisteredProof,DenySecondStage,HoldFirstCut,HoldSecondCut,HoldSecondBusiness,LateFirstBusiness
};

// Retain file identities and receipts, never a retired source or its lease.
// Rebuild the receiver from its own evidence for each historical lookup.
class History {
  using File=runtime::VerifiedFileCutV1;
  struct Pin {
    Seal local,origin;
    File proof,owner;
    U stamp;
  };
  struct Lookup final:D::Consumer {
    Sink sink;
    U& count;
    Lookup(Path dir,U bytes,U& n):sink(std::move(dir),bytes),count(n) {}
    D::Attempt submit(const D::Receipt&,const D::Receipt*) override { return D::Attempt::Rejected; }
    std::optional<D::Receipt> lookup(const D::Key& key) override {
      ++count;
      return sink.lookup(key);
    }
  };
  struct Page:S::DailyPage {
    Calendar::Close end;
    std::array<std::unique_ptr<D>,2> items;
    std::array<std::unique_ptr<Lookup>,2> sinks;
    std::array<S::DailyReceipt,2> entries;
    std::array<const R::Projection*,2> cuts;
    std::vector<std::pair<U,U>> order;
  };
  const Path root,control;
  const Scenario scenario;
  const Calendar& calendar;
  const Config initial;
  Config cursor;
  std::weak_ptr<const Page> previous;
  const R::BudgetPool& pool;
  std::vector<Pin> pins;
  U loads{};
  Scenario at(U term) const {
    auto s=scenario;
    s.day=s.next_day=calendar.venue(term);
    return s;
  }
  std::shared_ptr<const S::DailyPage> load(U index) {
    require(previous.expired() && 2*index<pins.size() && index==loads%(pins.size()/2),
            "rolling page order");
    auto page=std::make_shared<Page>();
    previous=page;
    for (U j=0;j<2;++j) {
      const U term=2*index+j+1;
      const auto s=at(term);
      cursor=term==1 ? initial : S::successor(cursor,s.day).value();
      const auto key=std::to_string(term);
      const auto path=root/key;
      const auto& pin=pins.at(term-1);
      require(runtime::verified_file_cut_v1(control/(key+".proof"))==pin.proof &&
              runtime::verified_file_cut_v1(control/(key+".owner"))==pin.owner &&
              runtime::verified_file_cut_v1(path/"origin")==pin.origin.file &&
              runtime::verified_file_cut_v1(path/"local")==pin.local.file &&
              Storage::verify_receipt(path,pin.stamp),"rolling evidence changed");
      control_v2::Evidence evidence(cursor,s,term,
          {control_v2::read(control/(key+".proof"),s.budget()/8)});
      require(evidence.owner.file==pin.owner && evidence.origin_dev==pin.origin.file.device &&
              evidence.origin_ino==pin.origin.file.inode &&
              evidence.owner.manifest==pin.origin.manifest &&
              evidence.owner.cut.attempted==pin.origin.cut.attempted,"rolling history identity");
      auto replay=R::open(cursor,path/"local",pin.local,&pool);
      require(bool(replay),"rolling history replay");
      replay->advance(UINT64_MAX);
      auto sequence=replay->execution_sequence();
      require(sequence && sequence->size()==s.count(),"rolling sequence extent");
      for (U n=0;n<sequence->size();++n) {
        require(sequence->at(n)==(term-1)*s.count()+n+1,"rolling sequence gap");
        page->order.emplace_back(j,n);
      }
      R::Reconciliation proof{pin.origin,cursor.group.generation,s.day,evidence.accounts,
                              evidence.positions,evidence.orders,evidence.history};
      const auto bytes=s.budget()/8;
      auto& item=page->items[j];
      item=D::prepare_lookup(*replay,18,path/"local",proof,evidence.endpoints,pool,bytes);
      require(item && item->status()==D::Status::Unknown && item->projection(),"rolling lookup");
      page->sinks[j]=std::make_unique<Lookup>(path,bytes+6*sizeof(U),lookups);
      page->cuts[j]=item->projection();
      page->entries[j]={item.get(),page->sinks[j].get()};
    }
    page->end=calendar.closing(cursor,scenario,index);
    page->history={page->cuts,page->end.marks,page->order,page->end.terms};
    page->receipts=page->entries;
    ++loads;
    return page;
  }
public:
  Retained retained;
  U lookups{};
  const U second_stage_limit;
  const U held_cut;
  const Mode mode;
  // Test only. Keep every byte but change the identity at one cut boundary.
  void replace_proof(const Path& proof) const {
    const auto original=control/"2.original";
    std::filesystem::rename(proof,original);
    std::filesystem::copy_file(original,proof);
  }
  History(const Controller& d,const Calendar& plan,U limit,U held_term,Mode test_mode)
      :root(d.root/"segments"),control(RecoveryV2::control(root)),scenario(d.s),
       calendar(plan),initial(d.c),pool(d.resources.readers()),retained(2*(plan.dates.size()-1)),
       second_stage_limit(limit),held_cut(held_term),mode(test_mode) {
    require(std::filesystem::create_directory(root),"rolling history directory");
    RecoveryV2::begin(root,scenario);
    retained.append({control/"start"});
    pins.reserve(2*(plan.dates.size()-1));
  }

  struct Prepared {
    U term;
    ReconciledSegment item;
    Pin pin;
    U file_offset;
    Feed::Timing::Cut timing;
    std::unique_ptr<OfflineReceiptImageV1> image{};
  };
  using First=std::future<Prepared>;
  std::atomic<bool> failed{};
  // Sample only after missing a boundary. Never read the closing worker's
  // unfinished timing counters or use this observation to grant a slot.
  // Distinct cold workers may overlap. Each label has static lifetime.
  std::atomic<const char*> first_phase{"idle"},second_phase{"idle"};
  std::atomic<const char*> close_stage{"idle"},receipt_phase{"idle"};
  std::atomic<bool> held{},release{},hold_business{};

  // Small offline fixture only. The real sync still runs after release.
  static int sync_business(void* context,int fd) noexcept {
    auto& h=*static_cast<History*>(context);
    if (h.hold_business.exchange(false)) {
      h.held=true;
      h.release.wait(false);
    }
    return ::fsync(fd);
  }

  // Time the actual consumer calls on the close worker. Intent includes
  // the cutoff checks and durable marker. Lookup includes resolution.
  struct Receiver final:D::Consumer {
    History& history;
    Feed::Timing::Receipt& detail;
    Sink sink;
    OfflineReceiptImageV1* image{};
    bool hold;
    U write_start{},lookup_start{},stamp{};
    Sink::Pending times{};
    Sink::LookupTimes read_times{};
    bool linked{};
    Receiver(History& h,Feed::Timing::Receipt& timing,const Path& dir,bool inject)
        :history(h),detail(timing),sink(dir,h.scenario.budget()/8+6*sizeof(U)),hold(inject) {}
    D::Attempt submit(const D::Receipt& r,const D::Receipt* prior) override {
      ++detail.submit_calls;
      write_start=elapsed_ns();
      history.receipt_phase="write";
      const auto result=sink.publish(r,prior,&times,image);
      linked=result==D::Attempt::Submitted;
      return result;
    }
    std::optional<D::Receipt> lookup(const D::Key& key) override {
      // Count entry even when an unresolved lookup prevents confirmation.
      ++detail.lookup_calls;
      lookup_start=elapsed_ns();
      // Keep a completed publication visible even if lookup never resolves.
      if (linked && detail.lookup_calls==1) {
        detail.pending=lookup_start-write_start;
        detail.encode=times.encoded-write_start;
        detail.open=times.opened-times.encoded;
        detail.payload=times.written-times.opened;
        detail.sync=times.synced-times.written;
        detail.close=times.closed-times.synced;
        detail.link=lookup_start-times.closed;
      }
      if (hold) {
        // Test only. Leave the published receipt ambiguous until the
        // live window is fenced. Never grant a retry on teardown.
        history.receipt_phase="lookup_held";
        history.held=true;
        history.release.wait(false);
        return {};
      }
      auto receipt=sink.read_receipt(key,&read_times,&history.receipt_phase);
      stamp=sink.stamp;
      return receipt;
    }
  };
  U first_max{},second_max{},first_wait_max{},delivery_max{},ledger_max{},close_max{};
  U overlapped{};

  Prepared prepare(S::Source source,Window w,const ReservedSegmentDirectory* reserved=nullptr) {
    require(bool(reserved)==(w.term%2==0),"segment directory ownership");
    const auto start=elapsed_ns();
    const auto key=std::to_string(w.term);
    const auto dir=root/key;
    auto& phase=reserved ? second_phase : first_phase;
    phase="prepare";
    CutTimes times;
    std::unique_ptr<OfflineReceiptImageV1> image;
    if (w.term%2==0) image=std::make_unique<OfflineReceiptImageV1>();
    auto item=reconcile_segment(std::move(source),std::move(w.config),std::move(w.venues),
                                at(w.term),dir,true,&times,{image.get(),second_stage_limit,reserved,&phase});
    phase="bind";
    const auto& cut=*item.receipt->projection()->cut;
    const auto proof=control/(key+".proof"),owner=control/(key+".owner");
    // Bind the delayed submission to these four immutable files. The
    // supervisor observes the same paths as soon as the cut is prepared.
    auto files=Retained::bind({dir/"origin",dir/"local",proof,owner});
    const auto bound=elapsed_ns();
    const auto proof_file=runtime::verified_file_cut_v1(proof).value();
    const auto checked=elapsed_ns();
    Pin pin{cut.local,cut.origin,proof_file,runtime::verified_file_cut_v1(owner).value(),0};
    const auto pinned=elapsed_ns();
    if (mode==Mode::ReplaceBoundProof && w.term==2) replace_proof(proof);
    const auto file_offset=retained.register_cut(std::move(files));
    const auto end=elapsed_ns();
    // Small fixtures only. Keep the verified cut private until the live
    // owner is fenced. Neither the owner nor the other cut waits here.
    if (w.term==held_cut) {
      phase="held";
      held=true;
      release.wait(false);
    }
    const auto& pub=times.retain.publication;
    return {w.term,std::move(item),pin,file_offset,
            {end-start,times.copies-start,times.replay-times.copies,
             times.project-times.replay,end-times.project,
             times.retain.checked-times.project-times.launch,times.retain.encoded-times.retain.checked,
             times.retain.published-times.retain.encoded,bound-times.retain.published-times.join,
             checked-bound,pinned-checked,end-pinned,
             pub.opened-times.retain.encoded,pub.written-pub.opened,pub.synced-pub.written,
             pub.closed-pub.synced,times.retain.published-pub.closed,
             times.stage,times.launch,times.join,times.archives},std::move(image)};
  }

  // The first counter window is already revoked. Seal it and reconcile
  // its evidence while the second segment trades. No submission here.
  First stage(S& owner,Window w,const Placement& placement,bool replace_stage) {
    first_phase="queued";
    auto source=owner.source(w.config.group.generation).value();
    return std::async(std::launch::async,[this,&placement,replace_stage,w=std::move(w),
                                         source=std::move(source)]() mutable {
      try {
        placement.leave();
        auto prepared=prepare(std::move(source),std::move(w));
        const auto start=elapsed_ns();
        first_phase="stage_image";
        prepared.image=std::make_unique<OfflineReceiptImageV1>();
        require(prepared.image->stage(*prepared.item.receipt,root/std::to_string(prepared.term),
                                      scenario.budget()/8),"rolling receipt stage");
        prepared.timing.stage=elapsed_ns()-start;
        if (replace_stage) {
          // Test only. Preserve every byte but replace the original inode.
          const auto dir=root/std::to_string(prepared.term);
          std::filesystem::copy_file(dir/".stage",dir/".copy");
          std::filesystem::rename(dir/".copy",dir/".stage");
        }
        first_phase="ready";
        return prepared;
      } catch (...) { failed=true;throw; }
    });
  }

  // The controller has advanced the economic date and captured both cuts.
  // An ambiguous delivery gets a single lookup and no resubmission.
  Controller::Closing close(S& owner,U day,First first,Window last,const Placement& placement,
                            Feed::Timing& timing,std::optional<U> held_index,
                            std::unique_ptr<ReservedSegmentDirectory> reserved) {
    auto ticket=owner.capture_retirement(last.config.group.generation);
    require(ticket && first.valid() && reserved,"rolling retirement cut");
    auto source=owner.source(last.config.group.generation).value();
    second_phase="queued";
    close_stage="queued";
    return std::async(std::launch::async,[this,&placement,&timing,day,held_index,first=std::move(first),reserved=std::move(reserved),
        last=std::move(last),ticket=std::move(ticket),source=std::move(source)]() mutable {
      placement.leave();
      const auto start=elapsed_ns();
      // Drop the pin on this worker, even if the future keeps its closure.
      auto directory=std::move(reserved);
      if (ready(first)) ++overlapped;
      // The second cut does not depend on completion of the first. Only
      // the ordered delivery below requires both fully reconciled snapshots.
      close_stage="second_cut";
      const auto ending=calendar.closing(last.config,scenario,day);
      auto second=prepare(std::move(source),std::move(last),directory.get());
      second_phase="ready";
      close_stage="first_wait";
      const auto wait_start=elapsed_ns();
      std::array batch{first.get(),std::move(second)};
      close_stage="audit";
      first_wait_max=std::max(first_wait_max,elapsed_ns()-wait_start);
      timing.cut[0]=batch[0].timing;
      timing.cut[1]=batch[1].timing;
      first_max=std::max(first_max,timing.cut[0].elapsed);
      second_max=std::max(second_max,timing.cut[1].elapsed);
      const auto submit=elapsed_ns();
      require(directory->matches(root/std::to_string(batch[1].term)),
              "changed second directory");
      if (mode==Mode::ReplaceRegisteredProof && batch[1].term==2) replace_proof(control/"2.proof");
      require(batch[0].term==pins.size()+1 && batch[1].term==batch[0].term+1 &&
              retained.audit_cut(batch[0].file_offset) && retained.audit_cut(batch[1].file_offset),
              "rolling settlement cutoff changed");
      std::array<std::unique_ptr<D>,2> receipts;
      const std::atomic<bool> single_lookup{true};
      for (U j=0;j<2;++j) {
        close_stage=j ? "second_receipt" : "first_receipt";
        auto& prepared=batch[j];
        const auto dir=root/std::to_string(prepared.term);
        receipt_phase="intent";
        const auto receipt_start=elapsed_ns();
        auto& detail=timing.receipt[j];
        Receiver receiver(*this,detail,dir,held_index==j);
        require(bool(prepared.image),"rolling stage ownership");
        receiver.image=prepared.image.get();
        auto result=confirm_segment(std::move(prepared.item),receiver,dir,single_lookup);
        const auto verify=elapsed_ns();
        receipt_phase="verify";
        require(Storage::verify_receipt(dir,result.stamp,&detail.blocks),"rolling settlement receipt");
        const auto end=elapsed_ns();
        // An ambiguous intent can go straight to lookup without submit.
        const auto write=receiver.write_start ? receiver.write_start : receiver.lookup_start;
        detail.elapsed=end-receipt_start;
        detail.intent=write-receipt_start;
        detail.write=receiver.lookup_start-write;
        detail.lookup=verify-receiver.lookup_start;
        // Publish the breakdown only for a resolved and verified receipt.
        const auto& t=receiver.read_times;
        detail.lookup_open=t.opened-receiver.lookup_start;
        detail.lookup_sync=t.synced-t.opened;
        detail.lookup_close=t.closed-t.synced;
        detail.lookup_read=t.read-t.closed;
        detail.lookup_stamp=t.stamped-t.read;
        detail.lookup_resolve=verify-t.stamped;
        detail.verify=end-verify;
        receipt_phase="retain";
        prepared.pin.stamp=result.stamp;
        pins.push_back(prepared.pin);
        const auto& id=result.receipt->key();
        std::string marker="settlement-v1";
        for (U n:{id.consumer,id.scope.tenant,id.scope.partition,id.scope.generation,
                  id.scope.revision,id.ordinal}) {
          marker.push_back('-');
          marker+=std::to_string(n);
        }
        retained.append({dir/"committed",dir/"pending",dir/marker});
        receipts[j]=std::move(result.receipt);
        receipt_phase="idle";
      }
      close_stage="ledger";
      const auto ledger=elapsed_ns();
      delivery_max=std::max(delivery_max,ledger-submit);
      const std::array<const D*,2> items{receipts[0].get(),receipts[1].get()};
      require(S::prepare_retirement(*ticket,items,ending.marks,ending.terms),"rolling day end");
      const auto end=elapsed_ns();
      ledger_max=std::max(ledger_max,end-ledger);
      close_max=std::max(close_max,end-start);
      close_stage="ready";
      return std::move(ticket);
    });
  }

  void recover(Controller& d,const Expected& expected,const Book& baseline) {
    const auto& s=d.s;
    const U days=calendar.dates.size()-1,settled=2*days*s.strategies*s.rounds*d.lots();
    require(pins.size()==2*days && d.term==pins.size()+1,"rolling history extent");
    auto q=d.query();
    auto cumulative=q.positions;
    for (auto& row:cumulative) row.lots+=I(settled);
    for (auto& cash:q.cash) {
      const auto credit=expected.balances.at(cash.account-10)-I(100*settled*s.contracts);
      require(credit>=I(capital-cash.risk.available),"rolling recovery funds");
      cash.risk.available=U(credit)-(capital-cash.risk.available);
    }
    S::DailyHistoryStream stream{days,[this](U i) {return load(i);},
      [this](U i,const S::DailyPage& page) {
        auto bound=previous.lock();
        return &page==bound.get() && page.history.cuts.size()==2 &&
            page.history.cuts[0]->cut->origin.file==pins.at(2*i).origin.file &&
            page.history.cuts[1]->cut->origin.file==pins.at(2*i+1).origin.file &&
            std::ranges::equal(page.history.terms,calendar.closing(cursor,scenario,i).terms);
      }};
    S::DailyArchive tail{d.c,{d.c.group,s.day,d.term,d.barrier},d.rates,d.root/"copy",
        d.root/"new",d.local,{d.origin,d.c.group.generation,s.day,q.accounts,q.positions,q.orders,{}},
        q.ends,d.w.channels,d.root/"origin",[&]() -> std::optional<Seal> {
          if (runtime::verified_file_cut_v1(d.root/"origin")!=d.origin.file) return {};
          return d.origin;
        }};
    S::DailyRestart plan{{d.c.group,s.day,d.term+1,d.clock_at(d.count)},d.limits,
                         initial.group,s.budget()/8,{},{},0,q.cash,cumulative};
    std::vector<unsigned char> revoked(s.routes());
    plan.retired_revoked=revoked;
    plan.stream=&stream;
    std::vector<End::Channel> fresh;
    auto trusted=[&](auto items,const auto& approval) {
      return items.size()==1 && items.data()==&tail && &approval==&plan &&
          approval.stream==&stream && stream.days==days && d.current() && retained.audit(true) &&
          control_v2::read(control/"start",4096)==control_v2::header(root,control,scenario);
    };
    auto restored=SupervisorV1::recover_daily({&tail,1},plan,pool,trusted,fresh);
    d.w.channels.swap(fresh);
    Controller::FenceOnError revoke{d};
    require(restored && d.w.channels.size()==s.routes() && previous.expired() &&
            restored->settled().accounts()==baseline.accounts(),"rolling recovery");
    Guard guard(*restored,d.root,d.options,d.pins,[this] {return retained.audit();});
    Controller::FenceOnError revoke_before_join{d};
    guard.check(true);
    for (const auto& row:cumulative) {
      const Book::Key key{row.account,row.venue,row.instrument};
      const auto history=restored->settled().closings(key);
      require(restored->position(row.account,row.venue,row.instrument)==row.lots &&
              history.size()==days && std::ranges::equal(history,baseline.closings(key)),
              "rolling recovered statements");
    }
    for (U k=0;k<d.w.channels.size();++k)
      require(!q.ends[k]->active_reserved(fresh[k]) && q.ends[k]->revoke(d.w.channels[k]),
              "rolling grant closure");
  }
};

// One prepared successor at most. The receiver stays closed until the
// owner has revoked the previous window and installed the new permit.
struct Successor {
  Window window;
  std::vector<S::Tariff> rates;
  std::unique_ptr<S::Prepared> prepared;
  U barrier,elapsed,prepared_at;
  std::unique_ptr<ReservedSegmentDirectory> reserved{};
  U directory_ns{};
};
// Cold release only. CPU is a separate observation, never a credit or timeout.
std::optional<U> release_cpu_ns() {
#ifdef CLOCK_THREAD_CPUTIME_ID
  timespec t{};
  if (::clock_gettime(CLOCK_THREAD_CPUTIME_ID,&t)==0)
    return U(t.tv_sec)*1000000000ULL+U(t.tv_nsec);
#endif
  return {};
}

std::future<Successor> prepare_next(const Controller& d,const Calendar& calendar,
                                    const Placement& placement,Mode mode,History& history) {
  // An unstarted job gives the fault test a deterministic missed barrier.
  const auto policy=mode==Mode::HoldNext ? std::launch::deferred : std::launch::async;
  return std::async(policy,[&calendar,&placement,&history,mode,root=d.root,s=d.s,prior=d.c,
      term=d.term+1,barrier=d.clock_at(d.s.count())] {
    placement.leave();
    const auto before=elapsed_ns(),day=calendar.venue(term);
    auto c=S::successor(prior,day).value();
    runtime::JournalCommitIoV1 io;
    if (mode==Mode::HoldSecondBusiness && term==2)
      io={&history,nullptr,History::sync_business};
    auto prepared=S::prepare(c,{c.group,day,term,barrier},
                             root/("generation-"+std::to_string(c.group.generation)),io);
    require(bool(prepared),"rolling successor");
    Successor result{Window(std::move(c),term,s),calendar.rates(s,(term-1)/2),
                     std::move(prepared),barrier,0,0};
    // term is the successor. Only reserve for the current even window,
    // never for the unadmitted successor. Never create a receipt here.
    if (term%2) {
      const auto start=elapsed_ns();
      const auto dir=root/"segments"/std::to_string(term-1);
      result.reserved=std::make_unique<ReservedSegmentDirectory>(dir);
      result.directory_ns=elapsed_ns()-start;
      if (mode==Mode::ReplaceDirectory && term==3) {
        std::filesystem::rename(dir,root/"detached-directory");
        require(std::filesystem::create_directory(dir),"replace directory fixture");
      }
    }
    result.prepared_at=elapsed_ns();
    result.elapsed=result.prepared_at-before;
    return result;
  });
}

void run(Controller& d,const Calendar& calendar,Feed& feed,U days,Mode mode) {
  const auto& s=d.s;
  // Keep two background CPUs for the live journal and the retiring
  // pair. With two SMT cores this shares the owner core with the feed,
  // never with archive, verification or destructor work.
  Placement placement(s.interval_us && feed.rows.size()>=200000,2);
  const U held_term=mode==Mode::HoldFirstCut ? 1 : mode==Mode::HoldSecondCut ? 2 : 0;
  History history(d,calendar,mode==Mode::DenySecondStage ? 0 : s.budget()/8,held_term,mode);
  Expected expected(s.accounts);
  std::vector<Expected::Day> reports(days);
  d.limits.max_open_layers=2*s.accounts*s.contracts;
  d.limits.history_days=days;
  d.rates=calendar.rates(s,0);
  const bool late_first=mode==Mode::LateFirstBusiness;
  const auto first_generation=d.c.group.generation;
  auto owner=late_first ? d.start({&history,nullptr,History::sync_business}) : d.start();
  if (mode==Mode::HoldRelease)
    require(owner->standby(d.c.group.generation,d.root/"release-replica"),"release fixture replica");
  auto guard=std::make_unique<Guard>(*owner,d.root,d.options,Guard::Files{},
                                      [&history] {return history.retained.audit();},&placement);
  U archive_backlog=0,peak_live=0,early_seals=0;
  // A lagging first primary can catch up during the third live window.
  // Keep both revoked generations until their pair leaves supervision.
  std::array<U,2> seal_candidates{};
  History::First first;
  Controller::Closing closing;
  // Keep the ticket outside the launch closure. If thread creation fails,
  // FenceOnError below must revoke the live window before destruction joins.
  std::unique_ptr<S::Retirement> retired;
  // Compare the three serial stages from the SAME pair. The final
  // retirement has no next window and is excluded only from this diagnostic.
  struct Turn { U term{},total{},close{},cleanup{},prepare{}; } longest;
  U turn_start{},turnovers{};
  std::atomic<const char*> cleanup_stage{"idle"};
  std::future<void> cleanup;
  U cleanup_started{},cleanup_max{},cleaned{},preparing_since{};
  std::future<Successor> next;
  // Unwind in this order: revoke admission, unblock a held fixture,
  // then join closing. A setup exception must not strand the worker.
  struct ReleaseFixture {
    std::atomic<bool>& flag;
    ~ReleaseFixture() { flag=true; flag.notify_all(); }
  } release_fixture{history.release};
  Controller::FenceOnError revoke_before_join{d};
  U configured_rows{};
  std::optional<U> held_index;
  if (mode==Mode::HoldFirstReceipt) held_index=0;
  if (mode==Mode::HoldSecondReceipt) held_index=1;
  guard->check(true);
  d.w.open();
  placement.producer();
  feed.start(s.interval_us,placement.dedicated_feed(),placement.sibling_feed());
  placement.enter();
  for (U term=1;term<=2*days+1;++term) {
    const bool tail=term==2*days+1,retiring=closing.valid();
    // Let the first two fixture segments finish, then withhold publication
    // of the closed pair until the three-slot boundary is reached.
    const bool hold_cleanup=mode==Mode::HoldCleanup && retiring && !tail;
    const bool hold=mode==Mode::HoldClose && retiring && !tail;
    guard->check(true);
    const auto m=owner->monitor(0,1).value();
    peak_live=std::max(peak_live,m.state.live_segments);
    require(!m.failed_writers && !m.state.isolated && !m.protecting &&
            owner->admission_room(3*s.count()),"rolling admission");
    // Publish a verified pair in one owner turn. A cold worker drains both
    // writers before either slot can be used to prepare another successor.
    auto service=[&] {
      require(!history.failed.load(),"rolling first cut failed");
      // The previous receiver is revoked, its final reports applied and
      // its permit transferred. Overlap primary readback with the cold cut.
      for (auto& generation:seal_candidates) {
        if (generation && owner->seal_revoked_daily(generation)) {
          ++early_seals;
          generation=0;
        }
      }
      if (closing.valid()) {
        if (hold || !ready(closing)) return;
        seal_candidates={};
        retired=closing.get();
        guard->check(true); // Last live sample before both primaries leave supervision.
        require(owner->publish_retirement(*retired),"rolling publication");
        cleanup_started=elapsed_ns();
        cleanup_stage="queued";
        cleanup=std::async(hold_cleanup ? std::launch::deferred : std::launch::async,[&placement,&retired,&cleanup_stage,&d,mode,term,
            &timing=feed.timing[term-2],cleanup_started,&history] {
          placement.leave();
          if (mode==Mode::LostAfterPublish && term==5)
            std::filesystem::rename(d.root/"generation-9",d.root/"detached");
          const auto sealing=elapsed_ns();
          timing.dispatch=sealing-cleanup_started;
          cleanup_stage="primary_seal";
          const bool sealed=retired->finish_daily_primaries_with_stats(timing.primary);
          const auto releasing=elapsed_ns();
          timing.seal=releasing-sealing;
          require(sealed,"rolling primary seal");
          const auto cpu=release_cpu_ns();
          cleanup_stage="release";
          if (mode==Mode::HoldRelease && term==3) history.release.wait(false);
          cleanup_stage="replica_join";
          require(retired->join_daily_replicas(timing.replica),"rolling replica join");
          cleanup_stage="release";
          retired.reset();
          const auto end_cpu=release_cpu_ns();
          if (cpu && end_cpu && *end_cpu>=*cpu) {
            timing.cpu_valid=1;
            timing.release_cpu=*end_cpu-*cpu;
          }
          timing.release=elapsed_ns()-releasing;
          cleanup_stage="done";
        });
      }
      if (cleanup.valid()) {
        if (!ready(cleanup)) return;
        const auto noticed=elapsed_ns();
        cleanup.get();
        owner->poll_drains();
        const auto state=owner->monitor(0,1).value();
        require(state.free_segments==2 && state.state.live_segments==1 && !state.draining,
                "rolling slot leak");
        // Read worker fields only after get(). Notice includes future
        // publication and polling, collect includes checking the credits.
        auto& timing=feed.timing[term-2];
        const auto collected=elapsed_ns();
        timing.notice=noticed-cleanup_started-timing.dispatch-timing.seal-timing.release;
        timing.collect=collected-noticed;
        timing.cleanup=collected-cleanup_started;
        cleanup_max=std::max(cleanup_max,timing.cleanup);
        ++cleaned;
      }
      if (!tail && !next.valid()) {
        preparing_since=elapsed_ns();
        next=prepare_next(d,calendar,placement,mode,history);
      }
    };
    // Test-only setup: withhold the cleanup job, not the first receipt.
    // No wait is introduced in continuous mode or at the tested barrier.
    if (hold_cleanup) {
      closing.wait();
      service();
      require(cleanup.valid() && !next.valid(),"cleanup fixture setup");
    }
    if ((mode==Mode::HoldSecondBusiness && term==2) || (late_first && term==1)) {
      // A prebuilt writer can sync its pins long before the first quote.
      // Arm only after every configuration row has been confirmed.
      const auto deadline=Clock::now()+5s;
      for (;;) {
        const auto w=owner->window(d.c.group.generation).value();
        require(!w.failed && Clock::now()<deadline,"primary configuration setup");
        if (w.published && w.primary_confirmed==w.published) {
          configured_rows=w.published;
          break;
        }
        std::this_thread::sleep_for(1ms);
      }
      history.hold_business=true;
    }
    if (late_first && term==3) {
      // Test only. Keep the first primary behind until both receivers
      // have been revoked, then allow both writers to catch up before
      // the first service turn of the third segment.
      const auto deadline=Clock::now()+5s;
      while (!history.held.load()) {
        require(Clock::now()<deadline,"first sync not held");
        std::this_thread::sleep_for(1ms);
      }
      const auto stalled=owner->window(first_generation).value();
      require(stalled.primary_confirmed==configured_rows && stalled.primary_gap>0,
              "first primary did not fall behind");
      history.release=true;
      history.release.notify_all();
      for (auto generation:{first_generation,d.c.group.generation-1}) {
        while (owner->window(generation).value().primary_gap) {
          require(Clock::now()<deadline,"primary catchup");
          std::this_thread::sleep_for(1ms);
        }
      }
    }
    if (mode==Mode::HoldRelease && term==3) {
      // Fixture setup only. The actual third window runs without waiting.
      const auto deadline=Clock::now()+5s;
      while (std::string_view(cleanup_stage.load())!="release") {
        require(Clock::now()<deadline,"retired release hold");
        service();
        std::this_thread::sleep_for(1ms);
      }
      require(cleanup.valid() && !next.valid(),"retired release setup");
    }
    if (mode==Mode::HoldSecondBusiness && term==3) {
      const auto deadline=Clock::now()+5s;
      while (!history.held.load() || std::string_view(cleanup_stage.load())!="primary_seal") {
        require(Clock::now()<deadline,"second primary hold");
        service();
        std::this_thread::sleep_for(1ms);
      }
      require(cleanup.valid() && !next.valid(),"second primary cleanup");
    }
    const bool held_lookup=held_index && term==2*days-1;
    const bool held_pair=held_term && term==3;
    if (held_lookup || held_pair) {
      const auto deadline=Clock::now()+5s;
      // For the first-cut fixture the second worker may still be sealing.
      // Wait for the requested state before starting the third segment.
      while (!history.held.load() ||
             (held_term==1 && std::string_view(history.close_stage.load())!="first_wait")) {
        require(closing.valid() && !ready(closing) && Clock::now()<deadline,"rolling fixture setup");
        std::this_thread::sleep_for(1ms);
      }
    }
    feed.trade(d,*owner,*guard,service);
    const auto before=elapsed_ns();
    const auto after=owner->monitor(0,1).value();
    require(!after.failed_writers && !after.state.denials && !after.state.active,
            "rolling order reconciliation");
    if ((mode==Mode::HoldSecondBusiness && term==2) || (late_first && term==1)) {
      // The join snapshot may be taken after fencing has resumed the writer.
      // Check the unconfirmed business prefix while the owner still has it.
      const auto w=owner->window(d.c.group.generation).value();
      require(configured_rows && w.primary_confirmed==configured_rows && w.primary_gap>0,
              "primary advanced while held");
    }
    auto& measurement=feed.timing[term-1];
    measurement.published=after.published;
    measurement.confirmed=after.confirmed;
    measurement.pending=after.pending_business;
    measurement.in_flight=after.in_flight;
    measurement.queued=after.queued;
    archive_backlog=std::max(archive_backlog,after.backlog);
    // trade() has drained outstanding reports and revoked this window.
    // Never queue the next segment behind settlement, writer cleanup or
    // preparation. Joining a cold worker during teardown grants no rights.
    const bool fixture=late_first || mode==Mode::Fixture || mode==Mode::ReplaceDirectory || mode==Mode::LostPrimary || mode==Mode::LostAfterPublish ||
                       mode==Mode::ReplaceStage || mode==Mode::ReplaceBoundProof ||
                       mode==Mode::ReplaceRegisteredProof || mode==Mode::DenySecondStage ||
                       (held_index && !held_lookup) || (held_term && !held_pair) ||
                       ((mode==Mode::HoldClose || mode==Mode::HoldCleanup ||
                         mode==Mode::HoldSecondBusiness || mode==Mode::HoldRelease) && !retiring);
    if (!tail && !fixture) {
      // The final reports may have crossed the completion of a cold task.
      // Consume its result once without waiting or changing any timestamp.
      service();
      if (closing.valid() || cleanup.valid() || !next.valid() || !ready(next)) {
        const auto& stall=guard->supervisor.reason(Guard::Cause::Stalled);
        const char* stage=closing.valid() ? history.close_stage.load() : "idle";
        const auto windows=owner->windows();
        std::cerr<<"rolling_boundary term="<<term<<" closing="<<closing.valid()
                 <<" cleanup="<<cleanup.valid()<<" prepared="<<next.valid()
                 <<" cleanup_age_ns="<<(cleanup.valid() ? elapsed_ns()-cleanup_started : 0)
                 <<" cleanup_stage="<<(cleanup.valid() ? cleanup_stage.load() : "idle")
                 <<" turn_age_ns="<<(retiring ? elapsed_ns()-turn_start : 0)
                 <<" cleanup_max_ns="<<cleanup_max
                 <<" preparation_age_ns="<<(next.valid() ? elapsed_ns()-preparing_since : 0)
                 <<" pending_rows="<<after.pending_business<<" archive_backlog="<<after.backlog
                 <<" queue_peak="<<feed.backlog<<" prior_close_max_ns="<<(closing.valid() ? 0 : history.close_max)
                 <<" standby="<<guard->supervisor.switches()
                 <<" close_stage="<<stage<<" receipt_phase="<<history.receipt_phase.load()
                 <<" first_cut_phase="<<(closing.valid() ? history.first_phase.load() : "idle")
                 <<" second_cut_phase="<<(closing.valid() ? history.second_phase.load() : "idle")
                 <<" stalled_samples="<<stall.samples
                 <<" stalled_events="<<stall.events<<" stalled_ns="<<stall.duration_ns<<std::endl;
        for (const auto& w:windows)
          std::cerr<<"rolling_writer segment="<<w.segment<<" published="<<w.published
                   <<" confirmed="<<w.primary_confirmed<<" gap="<<w.primary_gap
                   <<" in_flight="<<w.in_flight<<" queued="<<w.queued
                   <<" failed="<<w.failed<<" verified="<<w.verified_copy
                   <<" standby_attempt="<<w.backup_attempt
                   <<" standby_confirmed="<<w.backup_confirmed<<" standby_failed="<<w.backup_failed<<'\n';
        require(!closing.valid() && !cleanup.valid(),"rolling segment credits exhausted");
        throw std::runtime_error("rolling successor missed barrier");
      }
    } else {
      // Final drain has no next order. Small functional fixtures also
      // exercise replay with just one order in a segment and no pacing.
      while (closing.valid() || cleanup.valid()) {
        if (closing.valid()) (void)closing.wait_for(2ms);
        else (void)cleanup.wait_for(2ms);
        guard->check();
        service();
      }
      while (!tail && !ready(next)) {
        (void)next.wait_for(2ms);
        guard->check();
      }
    }
    if (retiring) {
      const U day=(term-3)/2;
      reports[day]=expected.check(d,*owner,calendar,day);
      // Small test only. The third window has been revoked and its writer
      // remains active until the next rotation. Avoid a race with Python.
      if (mode==Mode::LostPrimary && term==3) {
        const auto primary=d.root/("generation-"+std::to_string(d.c.group.generation));
        const auto deadline=Clock::now()+2s;
        while (!std::filesystem::exists(primary)) {
          require(Clock::now()<deadline,"missing fixture writer");
          guard->check();
          std::this_thread::sleep_for(1ms);
        }
        std::filesystem::rename(primary,d.root/"detached");
      }
      // The missing-receipt fixture uses this signal for fault injection.
      if (mode==Mode::Fixture) reports[day].print();
    }
    if (tail) break;
    auto successor=next.get();
    measurement.prepared=successor.elapsed;
    measurement.directory=successor.directory_ns;
    if (retiring) {
      ++turnovers;
      const auto total=successor.prepared_at-turn_start;
      if (total>longest.total)
        longest={term,total,cleanup_started-turn_start,preparing_since-cleanup_started,
                 successor.prepared_at-preparing_since};
    }
    feed.preparation.push_back(successor.elapsed);
    require(owner->arm(*successor.prepared,successor.rates) &&
            owner->advance(successor.barrier),"rolling transition");
    // Original lost-primary fixture exercises the deferred seal path.
    // LostAfterPublish removes the file at reclamation with overlap enabled.
    seal_candidates[(term-1)%2]=mode==Mode::LostPrimary && term==3 ? 0 : d.c.group.generation;
    if (term%2) first=history.stage(*owner,std::move(d.w),placement,mode==Mode::ReplaceStage && term==1);
    else closing=history.close(*owner,term/2-1,std::move(first),std::move(d.w),placement,measurement,
                               term==2*days-2 ? held_index : std::nullopt,
                               std::move(successor.reserved));
    d.w=std::move(successor.window);
    d.c=d.w.config;
    d.rates=std::move(successor.rates);
    d.barrier=successor.barrier;
    d.term=d.w.term;
    d.count=0;
    d.sources.assign(s.routes(),1);
    d.w.open();
    if (term%2==0) turn_start=before;
    feed.pauses.push_back(elapsed_ns()-before);
  }
  placement.leave();
  feed.thread.join();
  if (mode!=Mode::Fixture) for (const auto& day:reports) day.print();
  require(peak_live==3 && cleaned==days,"missing three-slot overlap or cleanup");
  d.s.day=calendar.dates[days-1];
  d.s.next_day=calendar.dates[days];
  d.funds=balances(d.c,d.s);
  std::async(std::launch::async,[&,src=owner->source(d.c.group.generation).value()] {
    d.local=src.copy(d.root/"copy").value();
    d.origin=src.copy(d.root/"origin").value();
  }).get();
  guard->check(true);
  require(d.local.cut.attempted==owner->published(d.c.group.generation) &&
          d.origin.cut.attempted==d.local.cut.attempted,"rolling tail");
  const auto baseline=owner->settled();
  archive_backlog=std::max(archive_backlog,guard->supervisor.reason(Guard::Cause::Backlog).peak);
  const auto switches=guard->supervisor.switches();
  guard.reset();
  owner.reset();
  d.writer_path=d.root/("generation-"+std::to_string(d.c.group.generation));
  d.writer_pin=check_writer(d.writer_path,d.root/"origin");
  d.publish();
  const auto start=elapsed_ns();
  history.recover(d,expected,baseline);
  const auto recovery=elapsed_ns()-start;
  struct rusage usage{};
  require(!getrusage(RUSAGE_SELF,&usage),"rolling memory");
  U rss=usage.ru_maxrss;
#ifdef __linux__
  rss*=1024;
#endif
  U bytes=0;
  for (const auto& file:std::filesystem::recursive_directory_iterator(d.root))
    if (file.is_regular_file() && file.path().filename()!="pending") bytes+=file.file_size();
  feed.diagnostics(s);
  std::cout<<"rolling_completed days="<<days<<" segments="<<2*days<<" active_tail=1"
           <<" slots="<<s.slots<<" peak_live="<<peak_live<<" receipts="<<2*days
           <<" history_keys="<<baseline.daily_size()<<" history_days="<<d.limits.history_days
           <<" settled="<<2*days*s.count()<<" lookups="<<history.lookups
           <<" first_ready="<<history.overlapped<<" first_cut_max_ns="<<history.first_max
           <<" first_wait_max_ns="<<history.first_wait_max<<" second_cut_max_ns="<<history.second_max
           <<" delivery_max_ns="<<history.delivery_max<<" ledger_max_ns="<<history.ledger_max
           <<" close_max_ns="<<history.close_max
           <<" turnovers="<<turnovers<<" turn_term="<<longest.term<<" turn_max_ns="<<longest.total
           <<" turn_close_ns="<<longest.close<<" turn_cleanup_ns="<<longest.cleanup
           <<" turn_prepare_ns="<<longest.prepare
           <<" cleanups="<<cleaned<<" cleanup_max_ns="<<cleanup_max
           <<" recovery_ns="<<recovery<<" peak_rss_bytes="<<rss<<" files_bytes="<<bytes
           <<" early_seals="<<early_seals<<" standby_switches="<<switches<<" archive_backlog_peak="<<archive_backlog<<" recovered=1 frozen=0";
  feed.report(s);
  std::cout<<std::endl;
}
} // namespace rolling

int run_rolling(const Path& root,Scenario s,U days,DailyOptions policy,rolling::Mode mode) try {
  require(s.slots==3 && s.segments==2 && !s.overlap && s.next_day>s.day &&
          days && days<=RollingAccountsV1::maximum_history,"rolling scenario");
  const U terms=2*days+1;
  const auto orders=__uint128_t(terms)*s.count();
  require(mode==rolling::Mode::Continuous || orders<200000,"rolling fixture too large");
  // The owner, candidate and staged append can coexist. Allow vector
  // growth for each full history. This fixture has no intraday schedules.
  const auto history=__uint128_t(days)*s.accounts*s.contracts*6*sizeof(rolling::Book::Close);
  // Both immutable cuts can be pending. Allow three independent staging
  // vectors per cut, including growth of the serialized row buffers.
  const auto buffers=6*U(runtime::ArchiveBatchV1::Snapshot)*2048;
  const auto bytes=history+buffers+days*sizeof(rolling::Expected::Day)+orders*(sizeof(rolling::Feed::Sample)+3*sizeof(U))+
                   terms*(2048+sizeof(U)+sizeof(rolling::Feed::Timing)+7*root.native().size());
  require(bytes<s.memory() && orders*std::max<U>(s.interval_us,1)<INT64_MAX/1000 &&
          orders*(s.mixed+1)<=capital/400,"rolling workload budget");
  rolling::Calendar calendar(s,days);
  require(!::mkdir(root.c_str(),0700),"new private directory required");
  std::signal(SIGINT,interrupt_run);
  std::signal(SIGTERM,interrupt_run);
  Controller d(root,s,policy,s.memory());
  auto feed_budget=d.resources.readers().reserve(U(bytes));
  const auto storage=__uint128_t(terms)*((1ULL<<20)+(s.count()<<15));
  // Two images per pair. No next first cut before retirement. Links share data.
  const auto stage_bytes=2*(__uint128_t(s.budget())/8+6*sizeof(U));
  require(feed_budget && storage+stage_bytes+policy.min_disk<d.sample.disk_available,
          "rolling history budget");
  // Reserve the other two reusable slots once. Historical cuts retain no
  // lease and never require one open file descriptor per past segment.
  auto slots=d.resources.admit({2,s.budget(),s.count()*6,s.count()*4096,128,
      {s.count()*12,2<<20,s.count()*2}},root,{s.memory(),policy.min_disk},d.sample);
  require(bool(slots),"rolling slot budget");
  rolling::Feed feed(d,calendar,terms);
  try { rolling::run(d,calendar,feed,days,mode); }
  catch (...) {
    feed.trace(s.count());
    std::cerr<<"rolling_stopped completed="<<feed.completed
             <<" refused="<<feed.refused<<"\n";
    throw;
  }
  feed.trace(s.count());
  return 0;
} catch (...) {
  std::cerr<<"rolling admission closed frozen=1\n";
  throw;
}
}
}
