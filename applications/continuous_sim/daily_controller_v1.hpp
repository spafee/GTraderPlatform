#pragma once
#include "controller_v1.hpp"
#include "supervisor_v1.hpp"
#include <gtrader/execution_projection/counter_resources_v1.hpp>
#include <cerrno>
#include <cstring>
#include <sstream>
#include <sys/resource.h>
#include <sys/wait.h>

namespace {
namespace daily_app {
using Resources=counter::CounterResourcesV1;
using Seal=runtime::ReplaySealV1;
using Dispatch=CounterDispatchV1;
using Kind=MemoryRouteKindV1;
// Test-only pipes between two copies of the same executable. No capability,
// channel, owner pointer or counter object crosses the process boundary.
template<class T> void send_packet(int fd,const T& value) {
  static_assert(std::is_trivially_copyable_v<T>);
  auto bytes=std::as_bytes(std::span{&value,1});
  while (!bytes.empty()) {
    const auto n=::write(fd,bytes.data(),bytes.size());
    if (n<0 && errno==EINTR) continue;
    require(n>0,"write packet");
    bytes=bytes.subspan(n);
  }
}
template<class T> T receive_packet(int fd) {
  static_assert(std::is_trivially_copyable_v<T>);
  T value{};
  auto bytes=std::as_writable_bytes(std::span{&value,1});
  while (!bytes.empty()) {
    const auto n=::read(fd,bytes.data(),bytes.size());
    if (n<0 && errno==EINTR) continue;
    require(n>0,"read packet");
    bytes=bytes.subspan(n);
  }
  return value;
}
Scenario profile(std::string_view mode) {
  require(mode=="capacity" || mode=="smoke","expected capacity or smoke");
  Scenario s{2,2,2,4,1,2,0,20241128,20241128,1,0,8,512};
  if (mode=="capacity") {
    s.rounds=25001;
    s.interval_us=250;
    s.order_slots=500000;
    s.budget_mib=24576;
  }
  return s;
}

// A round is contiguous across all bindings. The last depth rounds before
// each cutoff are independently queryable working orders on every route.
struct Controller {
  using Book=RollingAccountsV1;
  Path root,dir;
  Scenario s;
  DailyOptions options;
  Config c;
  std::vector<R::Funding> funds;
  std::vector<S::Tariff> rates;
  S::Limits limits;
  U memory_limit;
  Resources resources;
  Resources::Observation sample{};
  Resources::Lease lease;
  Window w;
  struct Outstanding { U lane; Fact order; U remaining; };
  std::vector<Outstanding> pending;
  std::vector<U> sources;
  Seal local{},origin{},prefix{};
  U term=1,begin=0,count=0,barrier=100,peak=0,elapsed=0;
  std::string text;
  runtime::VerifiedFileCutV1 pin{};
  U post_peak{},read_before{},read_bytes{},warm_ns{},t1{},t7{},recovered{},peak_working{};
  S::DailyTimings times{};

  Controller(const Path& root_path,Scenario scenario,DailyOptions policy,U memory)
      :root(root_path),dir(root),s(scenario),options(policy),c(layout(s)),funds(balances(c,s)),
       limits{s.slots,memory,18,s.count()},memory_limit(memory),resources(memory,memory),
       lease(resources.admit({1,s.budget(),s.count()*3,s.count()*2048,128,
             {s.count()*6,1<<20,s.count()}},root,{memory,64ULL<<20},sample)),
       w(admitted(),1,s),sources(s.routes(),1) {
    for (U a=0;a<s.accounts;++a) for (U k=0;k<s.contracts;++k)
      rates.push_back({41,10+a,s.day,99,100,2,1,2,7,99+k});
    pending.reserve(s.depth*s.routes());
  }
  Config& admitted() {
    require(bool(lease),"daily resource admission");
    for (auto& p:c.partitions) p.strategy.threshold_ticks=99;
    return c;
  }
  U lots() const { return c.partitions.front().strategy.lots; }
  U clock_at(U i) const { return barrier+10*(i-begin+1); }
  Window::Ticket issue(S& owner,U i,U t) const {
    const U k=i%s.routes();
    const auto& p=c.partitions[k];
    Quote tick{p.strategy.source,i/s.routes()+1,7,p.scope.instrument_id,t+1,t+2,
               {2,1,std::uint32_t(p.scope.trading_day)},98,99,2,4};
    Window::Ticket ticket;
    runtime::HotPathIoScopeV1 hot;
    require(owner.quote(k,tick,t+3,t+3,ticket.handle)==B::Reserved,"daily reserve");
    require(owner.submit(ticket.handle,t+4,ticket.command)==B::Submitted,"daily submit");
    return ticket;
  }
  void dispatch(U k,const Fact& order,U t) {
    const auto& p=c.partitions[k];
    runtime::HotPathIoScopeV1 hot;
    require(w.venues[k]->try_command(w.channels[k],term,p.scope,order,
        {t+1,t+2,t+3,p.strategy.max_age_ns},t+4)==Dispatch::Applied,"receiver submit");
  }
  Fact fill(U k,const Fact& order,U amount) {
    const U id=++sources[k];
    const Fact trade{0,Kind::Fill,order.plan,order.quote_sequence,id,id,id,0,amount,99};
    runtime::HotPathIoScopeV1 hot;
    require(w.venues[k]->try_report(c.partitions[k].scope,trade)==Dispatch::Applied,"receiver fill");
    return trade;
  }
  void apply(S& owner,U k,S::Handle handle,const Fact& trade,U now,bool repeated=false) {
    runtime::HotPathIoScopeV1 hot;
    const auto& scope=c.partitions[k].scope;
    require(owner.report(handle,scope,trade,now)==B::Reported,"owner fill");
    if (repeated) require(owner.report(handle,scope,trade,now)==B::Replay,"duplicate fill");
  }
  std::unique_ptr<S> start() {
    auto owner=S::start_daily(c,{c.group,s.day,1,100},limits,funds,rates,root/"primary");
    require(bool(owner),"daily start");
    return owner;
  }

  // The trusted controller builds the query from the original receiver
  // streams. No simulated holding is inferred from a round count or from
  // the recovered owner's account state.
  struct Query {
    std::vector<R::OrderCut> orders;
    std::vector<R::PositionCut> positions;
    std::vector<R::AccountCut> accounts;
    std::vector<S::DailyCash> cash;
    std::vector<End*> ends;
    std::vector<S::WorkingOrder> working;
  };
  Query query() const {
    Query q;
    q.orders.reserve(count);
    std::map<std::array<U,3>,std::int64_t> holdings;
    std::map<U,std::pair<U,U>> totals;
    for (U k=0;k<s.routes();++k) {
      auto* end=w.venues[k].get();
      q.ends.push_back(end);
      const auto history=end->history().value();
      const auto& cut=history.cut;
      const auto& p=c.partitions[k];
      const auto& scope=p.scope;
      require(cut.scope==scope && cut.term==term && !cut.isolated && !cut.inspection_only &&
              cut.orders==count/s.routes() && cut.position>=0,"receiver cut");
      const auto first=q.orders.size();
      U source=1;
      for (const auto& row:history.facts()) {
        const auto& plan=row.plan;
        require(valid_memory_route_fact_v1(row,scope,0,source+1) &&
                plan.intent_id==p.strategy.intent_id_base+row.quote_sequence &&
                plan.side==p.strategy.side && plan.lots==lots() && plan.limit_price_ticks==99,
                "receiver identity");
        if (row.kind==Kind::Submit) {
          require(row.quote_sequence==q.orders.size()-first+1,"quote sequence");
          q.orders.push_back({scope.account_id,7,scope.instrument_id,plan.order_id,
                              plan.reservation_id,plan.intent_id,{}});
          auto& b=q.orders.back().balance;
          b.sent=true;
          b.reserved=lots();
        } else {
          require(row.quote_sequence && row.quote_sequence<=q.orders.size()-first &&
                  row.kind==Kind::Fill && row.price_ticks==99,"unexpected receiver report");
          ++source;
          auto& order=q.orders[first+row.quote_sequence-1];
          auto& b=order.balance;
          require(plan.order_id==order.order && plan.reservation_id==order.reservation &&
                  row.lots && row.lots<=b.reserved,"receiver fill identity");
          b.reserved-=row.lots;
          b.external+=row.lots;
          b.position+=std::int64_t(row.lots);
          b.notional_ticks+=99*row.lots;
        }
      }
      U held=0;
      for (auto i=first;i<q.orders.size();++i) {
        const auto& order=q.orders[i];
        if (!order.balance.reserved) continue;
        held+=order.balance.reserved;
        q.working.push_back({{c.group.generation,order.order},order.balance.reserved,
                              0,S::QueryTerms::Original});
      }
      require(held==cut.reserved && held+U(cut.position)==cut.orders*lots() &&
              source==sources[k],"receiver lots");
      holdings[{scope.account_id,7,scope.instrument_id}]+=cut.position;
      auto& [n,h]=totals[scope.account_id];
      n+=U(cut.position);
      h+=held;
    }
    for (const auto& [key,n]:holdings) q.positions.push_back({key[0],key[1],key[2],n});
    for (const auto& f:funds) {
      const auto [n,held]=totals.at(f.account);
      require(held<=c.partitions.front().limit && n+held<=capital/102,"receiver funding");
      const U available=capital-102*(n+held);
      q.accounts.push_back({f,{origin.cut.attempted,n,held,capital-2*n,available,100*n,100*held,
                              2*n,2*held},c.partitions.front().limit-held});
      q.cash.push_back({f.account,{held,n,2*n,100*n,100*held,2*held,available}});
    }
    require(q.orders.size()==count && q.working.size()==pending.size(),"query coverage");
    const auto per_lane=count/s.routes();
    for (U index=0;index<pending.size();++index) {
      const auto& item=pending[index];
      const auto lane=index%s.routes(),seq=per_lane-s.depth+1+index/s.routes();
      const auto& order=q.orders.at(lane*per_lane+seq-1);
      require(item.lane==lane && item.order.quote_sequence==seq &&
              item.order.plan.order_id==order.order && item.order.plan.intent_id==order.intent &&
              item.order.plan.reservation_id==order.reservation &&
              item.remaining==order.balance.reserved,"query working order mismatch");
    }
    return q;
  }
  // The surviving controller owns the baseline and the receiver objects.
  // A file or an operator request alone cannot confer a grant.
  std::string manifest() const {
    std::ostringstream out;
    out<<"daily-v2 "<<c.group.tenant<<' '<<c.group.partition<<' '<<c.group.generation
       <<' '<<c.group.revision<<' '<<s.day<<' '<<term<<' '<<barrier<<' '<<term+1<<' '<<clock_at(count)<<' '<<count<<' '
       <<s.capacity()<<' '<<s.routes()<<' '<<capital<<' '<<pending.size()<<'\n';
    for (const auto& r:rates)
      out<<r.version<<' '<<r.account<<' '<<r.venue<<' '<<r.instrument<<' '<<r.fill_ticks
         <<' '<<r.risk_margin<<' '<<r.open_fee<<' '<<*r.close_today<<' '<<*r.close_yesterday<<'\n';
    for (const auto& seal:{local,origin}) {
      const auto& m=seal.manifest;
      const auto& f=seal.file;
      require(m.scope==c.group && seal.cut.scope==c.group && m.valid() && !m.experiment &&
              !seal.cut.first_loss && f.length==f.file_size,"invalid cut");
      out<<m.domain<<' '<<m.schema<<' '<<m.code<<' '<<m.configuration<<' '<<m.initial
         <<' '<<m.references<<' '<<m.seed<<' '<<seal.cut.attempted<<' '<<f.device<<' '
         <<f.inode<<' '<<f.length<<' '<<f.crc32<<'\n';
    }
    for (const auto& venue:w.venues) {
      const auto h=venue->cut().value();
      out<<h.scope.account_id<<' '<<h.scope.book_id<<' '<<h.scope.instrument_id<<' '
         <<h.term<<' '<<h.last_quote<<' '<<h.receiver_ns<<' '<<h.orders<<' '<<h.facts
         <<' '<<h.position<<' '<<h.reserved<<'\n';
    }
    for (const auto& item:pending)
      out<<item.lane<<' '<<item.order.plan.order_id<<' '<<item.remaining<<'\n';
    out<<s.rounds<<' '<<s.segments<<' '<<s.next_day<<' '<<s.depth<<' '<<lots()<<' '
       <<prefix.file.inode<<' '<<prefix.file.length<<' '<<prefix.file.crc32<<'\n';
    return out.str();
  }
  void publish() {
    text=manifest();
    const auto path=dir/"manifest";
    const auto tmp=dir/"pending";
    const int fd=::open(tmp.c_str(),O_WRONLY|O_CREAT|O_EXCL,0600);
    require(fd>=0,"manifest staging");
    const auto state=runtime::journal_commit_bytes_v1(fd,
        {reinterpret_cast<const std::uint8_t*>(text.data()),text.size()});
    require(!::close(fd) && state==runtime::JournalCommitStatusV1::Durable &&
            !::link(tmp.c_str(),path.c_str()) && !::unlink(tmp.c_str()),"publish manifest");
    const auto folder=::open(dir.c_str(),O_RDONLY|O_DIRECTORY);
    require(folder>=0 && !::fsync(folder) && !::close(folder),"sync directory");
    pin=runtime::verified_file_cut_v1(path).value();
    require(bool(resources.retain(path,pin)),"manifest retention");
  }
  bool current() const {
    const auto path=dir/"manifest";
    if (runtime::verified_file_cut_v1(path)!=pin || manifest()!=text) return false;
    std::ifstream file(path);
    std::string data(text.size(),' ');
    return file.read(data.data(),data.size()) && data==text && file.peek()==EOF;
  }
  void next_term() {
    barrier=clock_at(count);
    begin=count;
    ++term;
  }
  std::unique_ptr<S> recover(S::DailyCheckpoint* point,bool remote) {
    require(current(),"manifest mismatch");
    auto q=query();
    R::Reconciliation proof{origin,c.group.generation,s.day,q.accounts,q.positions,q.orders,{}};
    S::DailyArchive archive{c,{c.group,s.day,term,barrier},rates,dir/"copy",dir/"new",local,proof,
        q.ends,w.channels,dir/"origin",[&]() -> std::optional<Seal> {
          if (runtime::verified_file_cut_v1(dir/"origin")!=origin.file) return {};
          return origin;
        }};
    archive.checkpoint=point;
    const auto next=clock_at(count);
    S::DailyRestart plan{{c.group,s.day,term+1,next},limits,c.group,s.budget()/8,
                         {},{},0,q.cash,q.positions};
    plan.working=q.working;
    plan.timings=&times;
    std::vector<End::Channel> fresh;
    auto trusted=[&](auto items,const auto& approval) {
      return items.size()==1 && items.data()==&archive && &approval==&plan &&
          approval.grant.scope==c.group && approval.grant.day==s.day &&
          approval.grant.term==term+1 && approval.grant.valid_from_ns==next &&
          approval.working.size()==pending.size() && current();
    };
    t1=elapsed_ns()-elapsed;
    auto owner=SupervisorV1::recover_daily({&archive,1},plan,resources.readers(),trusted,fresh);
    require(owner && fresh.size()==s.routes(),"daily recovery");
    for (const auto& row:q.cash) require(owner->exposure(row.account)==row.risk,"cash mismatch");
    for (const auto& row:q.positions)
      require(owner->position(row.account,row.venue,row.instrument)==row.lots,"position mismatch");
    for (const auto& item:pending) {
      const auto k=item.lane;
      Fact duplicate{};
      require(q.ends[k]->try_command(w.channels[k],term,c.partitions[k].scope,item.order,{},next)
                ==Dispatch::Fenced &&
              owner->submit({c.group.generation,item.order.plan.order_id},next+1,duplicate)==B::Replay,
              "old order cannot resend");
    }
    w.channels.swap(fresh);
    if (remote) {
      // Only the parent has access to the actual IPC receiver. The child
      // inherited a revoked snapshot. Discard its validation channels before
      // the parent may grant the next term. No packet carries a capability.
      w.close();
      send_packet(1,'V');
    }
    next_term();
    for (const auto& item:pending) {
      const auto trade=remote ? memory_route_from_words_v1(receive_packet<MemoryRouteWordsV1>(0))
                              : fill(item.lane,item.order,item.remaining);
      apply(*owner,item.lane,{c.group.generation,item.order.plan.order_id},trade,barrier+2,true);
    }
    pending.clear();
    for (const auto& row:q.cash)
      require(owner->exposure(row.account).value().held==0,"residual working risk");
    return owner;
  }

  U working_lots(U i,U end) const {
    return end-i<=s.depth*s.routes() ? (s.mixed && i%2 ? 1 : lots()) : 0;
  }
  void pace(Clock::time_point start_time,U offset) const {
    if (s.interval_us)
      std::this_thread::sleep_until(start_time+std::chrono::microseconds(offset*s.interval_us));
  }
  // An owner never writes storage on a trading turn. The checkpoint source
  // is captured in memory and its immutable prefix is copied on a worker.
  [[noreturn]] void child(U end,bool warm,const Path& output) {
    auto owner=!count ? start() : recover(nullptr,true);
    dir=output;
    const auto source=owner->source(c.group.generation).value();
    std::future<Seal> snapshot;
    // Destroy the promise before joining the worker on an early exception.
    std::promise<U> published;
    if (warm)
      snapshot=std::async(std::launch::async,[&,request=published.get_future()]() mutable {
        return source.copy_through(dir/"prefix",request.get()).value();
      });
    const U cut=end-std::max<U>(1,(end-begin)/10)-1;
    const auto started=Clock::now();
    for (U i=begin;i<end;++i) {
      pace(started,i-begin);
      const auto t=clock_at(i);
      const auto ticket=issue(*owner,i,t);
      send_packet(1,memory_route_words_v1(ticket.command));
      if (working_lots(i,end)<lots()) {
        const auto trade=memory_route_from_words_v1(receive_packet<MemoryRouteWordsV1>(0));
        apply(*owner,i%s.routes(),ticket.handle,trade,t+5);
      }
      if (warm && i==cut) published.set_value(source.progress().published);
    }
    if (warm) send_packet(1,snapshot.get());
    std::async(std::launch::async,[&] {
      send_packet(1,source.copy(dir/"copy").value());
      send_packet(1,source.copy(dir/"origin").value());
    }).get();
    require(receive_packet<char>(0)=='X',"cut not received");
    ::_exit(73);
  }
  void resume_link(int commands,int replies) {
    require(receive_packet<char>(commands)=='V' &&
            runtime::verified_file_cut_v1(dir/"copy")==local.file &&
            runtime::verified_file_cut_v1(dir/"origin")==origin.file && current(),"unverified owner");
    std::vector<End::Channel> fresh;
    fresh.reserve(w.venues.size());
    const auto next=clock_at(count);
    try {
      for (auto& end:w.venues) {
        const auto cut=end->cut().value();
        require(cut.term==term && !cut.isolated && !cut.inspection_only,"stale receiver");
        fresh.push_back(end->activate(cut,term+1,cut.last_quote,next,next).value());
      }
    } catch (...) {
      for (U i=0;i<fresh.size();++i) (void)w.venues[i]->revoke(fresh[i]);
      throw;
    }
    w.channels.swap(fresh);
    next_term();
    for (const auto& item:pending)
      send_packet(replies,memory_route_words_v1(fill(item.lane,item.order,item.remaining)));
    pending.clear();
  }
  // Fork only from the single-threaded supervisor, before it creates any
  // Session or checkpoint, and never while the receiver has a live grant.
  pid_t lose(U end,bool warm,std::unique_ptr<S::DailyCheckpoint>& point) {
    const auto output=!count?root:root/("cut-"+std::to_string(term+1));
    if (count) require(std::filesystem::create_directory(output),"cut directory");
    int orders[2],reports[2];
    require(!::pipe(orders) && !::pipe(reports),"daily pipes");
    const auto pid=::fork();
    require(pid>=0,"fork");
    if (!pid) {
      if (::dup2(orders[1],1)<0 || ::dup2(reports[0],0)<0) ::_exit(126);
      for (int fd:{orders[0],orders[1],reports[0],reports[1]}) if (fd>2) ::close(fd);
      try { child(end,warm,output); }
      catch (const std::exception& e) { std::cerr<<"daily owner: "<<e.what()<<std::endl; }
      ::_exit(127);
    }
    ::close(orders[1]);
    ::close(reports[0]);
    try {
      if (!count) w.open();
      else resume_link(orders[0],reports[1]);
      dir=output;
      std::deque<U> arrivals;
      for (U i=begin;i<end;++i) {
        const U k=i%s.routes();
        const auto order=memory_route_from_words_v1(receive_packet<MemoryRouteWordsV1>(orders[0]));
        dispatch(k,order,clock_at(i));
        const U now=elapsed_ns();
        arrivals.push_back(now);
        while (now-arrivals.front()>=1000000000) arrivals.pop_front();
        peak=std::max<U>(peak,arrivals.size());
        const auto held=working_lots(i,end);
        if (held) pending.push_back({k,order,held});
        if (held<lots()) send_packet(reports[1],memory_route_words_v1(fill(k,order,lots()-held)));
      }
      peak_working=std::max<U>(peak_working,pending.size());
      count=end;
      if (warm) {
        prefix=receive_packet<Seal>(orders[0]);
        require(bool(resources.retain(dir/"prefix",prefix.file)),"checkpoint retention");
        // Prepare in the surviving controller before the simulated loss.
        const U before=elapsed_ns();
        point=S::prepare_daily_checkpoint(c,dir/"prefix",prefix,resources.readers());
        require(bool(point),"checkpoint preparation");
        warm_ns=elapsed_ns()-before;
      }
      local=receive_packet<Seal>(orders[0]);
      origin=receive_packet<Seal>(orders[0]);
      require(local.file.inode!=origin.file.inode && local.manifest==origin.manifest &&
          local.cut.attempted==origin.cut.attempted && !origin.cut.first_loss &&
          local.file.length==origin.file.length && local.file.crc32==origin.file.crc32 &&
          resources.retain(dir/"copy",local.file) && resources.retain(dir/"origin",origin.file),
          "independent copies");
      send_packet(reports[1],'X');
    } catch (...) {
      for (U k=0;k<w.channels.size();++k) (void)w.venues[k]->revoke(w.channels[k]);
      ::kill(pid,SIGKILL);
      while (::waitpid(pid,nullptr,0)<0 && errno==EINTR) {}
      throw;
    }
    ::close(orders[0]);
    ::close(reports[1]);
    int status{};
    pid_t result;
    do result=::waitpid(pid,&status,0); while (result<0 && errno==EINTR);
    require(result==pid && WIFEXITED(status) && WEXITSTATUS(status)==73,"owner loss");
    w.close();
    publish();
    return pid;
  }
  // Logical read bytes for all controller threads, including cached reads.
  // macOS reports no /proc counter. Keep unavailable separate from zero.
  static std::optional<U> reads() {
#ifdef __linux__
    std::ifstream input("/proc/self/io");
    std::string label;
    U value{};
    if (input>>label>>value && label=="rchar:") return value;
#endif
    return {};
  }
  void trade(S& owner,U from,U to) {
    std::deque<U> arrivals;
    const auto started=Clock::now();
    for (U i=from;i<to;++i) {
      pace(started,i-from);
      const U k=i%s.routes(),t=clock_at(i);
      const auto ticket=issue(owner,i,t);
      dispatch(k,ticket.command,t);
      const auto now=elapsed_ns();
      if (elapsed && !t7) t7=now-elapsed;
      arrivals.push_back(now);
      while (now-arrivals.front()>=1000000000) arrivals.pop_front();
      post_peak=std::max<U>(post_peak,arrivals.size());
      apply(owner,k,ticket.handle,fill(k,ticket.command,lots()),t+5);
    }
    w.close();
    count=to;
    for (const auto& end:w.venues) {
      const auto cut=end->cut().value();
      require(!cut.reserved && cut.orders==s.rounds && cut.position==std::int64_t(s.rounds*lots()),
              "complete generation");
    }
  }
  void seal(S& owner,const Path& path,bool more) {
    const auto tip=owner.published(c.group.generation);
    const auto src=owner.source(c.group.generation).value();
    const auto result=std::async(std::launch::async,[&] {return src.copy(path);}).get();
    require(result && result->cut.attempted==tip && tip>origin.cut.attempted &&
            resources.retain(path,result->file),"continuation durability");
    local=*result;
    // At the cold segment boundary, credit only the progress already
    // confirmed by the session. A copied file alone cannot clear backlog.
    require(owner.sample(0,1,elapsed_ns()).has_value(),"daily archive progress");
    // A continuation emits quote, submit and fill for each order. Only
    // replay the sealed cut if those rows could trip protection. Keep one
    // spare row because reaching the high watermark latches protection
    // before the next sample can credit confirmations from either writer.
    const auto rows=3*s.count()+1;
    if (more && !owner.admission_room(rows)) {
      const bool verified=std::async(std::launch::async,[&] {
        return bool(src.verify(path,local,tip,resources.readers()));
      }).get();
      require(verified && owner.sample(0,1,elapsed_ns()) && owner.admission_room(rows),
              "daily continuation credit");
    }
  }
  void roll(S& owner,U venue_day,const std::vector<S::Tariff>& schedule) {
    const auto t=clock_at(count);
    auto next=S::successor(c,venue_day).value();
    auto prepared=std::async(std::launch::async,[&] {
      return S::prepare(next,{next.group,venue_day,term+1,t},
                        root/("generation-"+std::to_string(next.group.generation)));
    }).get();
    require(prepared && owner.arm(*prepared,schedule) && owner.advance(t),"generation rollover");
    c=std::move(next);
    barrier=t;
    ++term;
    count=begin=0;
  }
  // Pin the completed day. Only the cold worker opens files or submits the
  // downstream receipt. The owner installs the verified replacement once.
  using Closing=std::future<std::unique_ptr<S::Retirement>>;
  Closing close_day(S& owner) {
    const auto old=c;
    auto tomorrow=rates;
    for (auto& rate:tomorrow) { rate.day=s.next_day; ++rate.version; }
    // The economic day changes before the simulated exchange date.
    roll(owner,s.day,tomorrow);
    auto ticket=owner.capture_retirement(old.group.generation);
    require(bool(ticket),"retirement cutoff");
    auto terms=std::exchange(rates,std::move(tomorrow));
    return std::async(std::launch::async,[this,old,terms=std::move(terms),venues=std::move(w.venues),
        ticket=std::move(ticket),src=owner.source(old.group.generation).value()]() mutable {
      const auto path=root/"continuation";
      const auto origin_path=root/"closing";
      const auto approved=src.copy(origin_path).value();
      require(approved.cut.attempted==local.cut.attempted &&
              resources.retain(origin_path,approved.file),"closing archive");
      auto replay=src.verify(path,local,approved.cut.attempted,resources.readers());
      require(bool(replay),"closing replay");
      replay->advance(UINT64_MAX);
      std::vector<R::AccountCut> accounts;
      std::vector<R::PositionCut> positions;
      std::vector<R::OrderCut> orders;
      std::vector<End*> ends;
      std::vector<End::History> evidence;
      for (auto& venue:venues) {
        ends.push_back(venue.get());
        evidence.push_back(venue->history().value());
      }
      mixed_proof(old,funds,approved.cut.attempted,evidence,accounts,positions,orders);
      R::Reconciliation proof{approved,old.group.generation,s.day,accounts,positions,orders,evidence};
      auto receipt=D::prepare_current(*replay,18,path,proof,ends,[&]() -> std::optional<Seal> {
        if (runtime::verified_file_cut_v1(origin_path)!=approved.file) return {};
        return approved;
      },resources.readers(),s.budget()/8);
      require(bool(receipt),"closing reconciliation");
      const auto target=root/"settlement";
      require(std::filesystem::create_directory(target),"settlement directory");
      Sink sink(target,s.budget()/8+6*sizeof(U));
      require(submit_and_resolve(*receipt,sink,target,interrupted)==D::Status::Confirmed,
              "unconfirmed settlement");
      std::vector<Book::Mark> marks;
      for (U k=0;k<s.contracts;++k) marks.push_back({old.partitions[k].reference.instrument,99});
      std::vector<Book::DayEnd> schedule;
      for (const auto& r:terms) schedule.push_back({r,100,1,Book::Rounding::HalfUp});
      const D* ptr=receipt.get();
      require(S::prepare_retirement(*ticket,{&ptr,1},marks,schedule),"closing ledger");
      return std::move(ticket);
    });
  }
  void install(S& owner,Closing& closing) {
    auto ticket=closing.get();
    require(owner.publish_retirement(*ticket),"publish closing");
    ticket.reset();
    const auto until=Clock::now()+60s;
    while (owner.monitor(0,1).value().draining) {
      require(Clock::now()<until,"retirement drain timeout");
      owner.poll_drains();
      std::this_thread::yield();
    }
  }
  void verify(S& owner,U days) const {
    const auto n=s.count()/s.accounts*lots();
    const auto live=days==1 ? n : (days-1)*n;
    for (const auto& f:funds) {
      require(owner.exposure(f.account)==S::Exposure{0,live,2*live,100*live,0,0,capital-102*n*days},
              "final cash");
      for (U k=0;k<s.contracts;++k)
        require(owner.position(f.account,7,99+k)==std::int64_t(days*n/s.contracts),"final position");
    }
  }
  void run() {
    Resources::Lease recovery;
    std::vector<Resources::Lease> successors;
    std::unique_ptr<S> owner;
    if (!options.losses) {
      owner=start();
      w.open();
    }
    for (U round=1;round<=options.losses;++round) {
      const bool last=round==options.losses;
      const auto end=(last?s.rounds-1:round*s.depth)*s.routes();
      const bool warm=last && options.checkpoint;
      std::unique_ptr<S::DailyCheckpoint> point;
      const auto writer=dir/"new";
      const auto old=lose(end,warm,point);
      // The previous writer is dead. Its possibly incomplete journal still
      // occupies space after the lease ends, but is never restart evidence.
      if (recovery && std::filesystem::file_size(writer)) {
        const auto file=runtime::verified_file_cut_v1(writer);
        require(file && resources.retain(writer,*file),"prior writer storage");
      }
      recovery={};
      if (warm) require(prefix.cut.attempted<local.cut.attempted,"verified checkpoint");
      std::cout<<"daily_ready owner="<<old<<" orders="<<count<<" peak="<<peak
               <<" term="<<term<<" working="<<pending.size()<<std::endl;
      std::string request;
      require(std::getline(std::cin,request) && request=="--resume-daily","explicit resume required");
      read_before=reads().value_or(0);
      elapsed=elapsed_ns();
      recovery=resources.admit({1,warm?1ULL<<20:s.budget(),s.count()*3,s.count()*2048,128,
          {s.count()*3,1<<20,s.count()}},dir,{memory_limit,64ULL<<20},sample);
      require(bool(recovery),"restart budget");
      if (last) {
        owner=recover(point.get(),false);
        if (warm) require(times.prefix_rows && times.delta_rows,"empty incremental replay");
        recovered=count;
        if (auto io=reads(); io && read_before && *io>=read_before) read_bytes=*io-read_before;
      } else {
        require(current(),"stale restart");
      }
    }
    trade(*owner,begin,s.count());
    verify(*owner,1);
    seal(*owner,root/"continuation",s.segments>1);
    if (s.segments>1) {
      const auto reserve=[&] {
        successors.push_back(resources.admit({1,s.budget(),s.count()*3,s.count()*2048,128,
            {s.count()*6,1<<20,s.count()}},root,{memory_limit,64ULL<<20},sample));
        require(bool(successors.back()),"generation admission");
      };
      reserve();
      auto closing=close_day(*owner);
      // A third live segment permits tomorrow to trade while the prior
      // receipt is being prepared. Two slots retain the strict drain boundary.
      if (s.slots==2) install(*owner,closing);
      for (U segment=2;segment<=s.segments;++segment) {
        if (segment>2 || (segment==2 && closing.valid())) reserve();
        roll(*owner,s.next_day,rates);
        w=Window(c,term,s);
        w.open();
        sources.assign(s.routes(),1);
        origin={};
        trade(*owner,0,s.count());
        if (closing.valid()) install(*owner,closing);
        verify(*owner,segment);
        seal(*owner,root/("continuation-"+std::to_string(segment)),segment<s.segments);
      }
    }
    struct rusage usage{};
    require(!getrusage(RUSAGE_SELF,&usage),"peak memory");
    U rss=usage.ru_maxrss;
#ifdef __linux__
    rss*=1024;
#endif
    U bytes=0;
    for (const auto& file:std::filesystem::recursive_directory_iterator(root))
      if (file.is_regular_file()) bytes+=file.file_size();
    std::cout<<(options.losses?"daily_resumed":"daily_completed")
             <<" owner="<<::getpid()<<" slots="<<s.capacity()<<" new="<<s.count()*s.segments-recovered
             <<" T1_ns="<<t1<<" T2_ns="<<times.load<<" T3_ns="<<times.replay
             <<" T4_ns="<<times.rebuild<<" T5_ns="<<times.reconcile<<" T6_ns="<<times.authorize
             <<" T7_ns="<<t7<<" peak_rss_bytes="<<rss<<" files_bytes="<<bytes
             <<" archive_bytes="<<local.file.length<<" disk_available="<<sample.disk_available
             <<" checkpoint_ns="<<warm_ns<<" prefix_rows="<<times.prefix_rows
             <<" delta_rows="<<times.delta_rows<<" losses="<<options.losses
             <<" post_peak="<<post_peak<<" recovery_read_bytes="<<read_bytes
             <<" read_sample="<<(read_bytes!=0)
             <<" working_peak="<<peak_working<<" segments="<<s.segments<<" day="<<s.next_day
             <<" orders="<<s.count()*s.segments<<" lots="<<lots()*s.count()*s.segments
             <<" settled="<<(s.segments>1?s.count():0)<<std::endl;
  }
};
int execute(const Path& root,Scenario s,DailyOptions options,U memory) {
  require(!::mkdir(root.c_str(),0700),"new private directory required");
  std::signal(SIGPIPE,SIG_IGN);
  Controller controller(root,s,options,memory);
  controller.run();
  return 0;
}
int run_daily(int argc,char** argv) {
  require(argc==4 || argc==5,"--daily-controller DIR smoke|capacity [memory MiB]");
  const auto s=profile(argv[3]);
  U memory=s.budget_mib;
  if (argc==5) {
    const auto end=argv[4]+std::strlen(argv[4]);
    auto r=std::from_chars(argv[4],end,memory);
    require(r.ec==std::errc{} && r.ptr==end && memory && memory<=s.budget_mib,"memory MiB");
  }
  return execute(argv[2],s,{1,1,0},memory<<20);
}
}
}
