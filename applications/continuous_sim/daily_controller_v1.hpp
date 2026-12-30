#pragma once
#include "controller_v1.hpp"
#include "daily_watch_v1.hpp"
#include <gtrader/execution_projection/counter_resources_v1.hpp>
#include <cerrno>
#include <cstring>
#include <exception>
#include <sstream>
#include <sys/resource.h>
#include <sys/wait.h>

namespace {
namespace daily_app {
using Resources=counter::CounterResourcesV1;
using Seal=runtime::ReplaySealV1;
using Dispatch=CounterDispatchV1;
using Kind=MemoryRouteKindV1;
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
  Guard::Files pins;
  U post_peak{},read_before{},read_bytes{},warm_ns{},t1{},t7{},recovered{},peak_working{};
  S::DailyTimings times{};
  U early_fenced{},lost_at{},fenced_at{},ready_at{},detected_at{},checkpoint_count{},crashes{},late{},carried{};
  Path writer_path;
  std::optional<runtime::VerifiedFileCutV1> writer_pin;
  std::string_view fault;

  // Install after resources that can join a worker on destruction. Revoke
  // reachable channels before unwinding those resources on a local failure.
  struct FenceOnError {
    Controller& controller;
    ~FenceOnError() {
      if (std::uncaught_exceptions()) controller.fence();
    }
  };

  Controller(const Path& root_path,Scenario scenario,DailyOptions policy,U memory,const Resources* shared=nullptr)
      :root(root_path),dir(root),s(scenario),options(policy),c(layout(s)),funds(balances(c,s)),
       limits{s.slots,memory,18,s.count()},memory_limit(memory),resources(shared ? *shared : Resources(memory,memory)),
       lease(resources.admit({1,s.budget(),s.count()*3,s.count()*(2048+6*sizeof(S::Source::Image)),128,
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
  Window::Ticket issue(S& owner,U i,U t,const Guard& guard) const {
    const U k=i%s.routes();
    const auto& p=c.partitions[k];
    Quote tick{p.strategy.source,i/s.routes()+1,7,p.scope.instrument_id,t+1,t+2,
               {2,1,std::uint32_t(p.scope.trading_day)},98,99,2,4};
    Window::Ticket ticket;
    runtime::HotPathIoScopeV1 hot;
    // A background revocation can race the preceding check. Read the
    // supervisor flag only on refusal and retain the exact failed step.
    if (owner.quote(k,tick,t+3,t+3,ticket.handle)!=B::Reserved)
      throw std::runtime_error(guard.supervisor.blocked() ?
          "daily supervisor blocked at daily reserve" : "daily reserve");
    if (owner.submit(ticket.handle,t+4,ticket.command)!=B::Submitted)
      throw std::runtime_error(guard.supervisor.blocked() ?
          "daily supervisor blocked at daily submit" : "daily submit");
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
  std::unique_ptr<S> start(runtime::JournalCommitIoV1 io={}) {
    auto owner=S::start_daily(c,{c.group,s.day,1,100},limits,funds,rates,root/"primary",io);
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
              cut.orders==count/s.routes()+(k<count%s.routes()) && cut.position>=0,"receiver cut");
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
    std::set<std::pair<U,U>> seen;
    for (const auto& item:pending) {
      const auto lane=item.lane,seq=item.order.quote_sequence;
      require(lane<s.routes() && seq && seq<=count/s.routes()+(lane<count%s.routes()) &&
              seen.emplace(lane,seq).second,"duplicate working order");
      const auto first=lane*(count/s.routes())+std::min<U>(lane,count%s.routes());
      const auto& order=q.orders.at(first+seq-1);
      require(item.order.plan.order_id==order.order && item.order.plan.intent_id==order.intent &&
              item.order.plan.reservation_id==order.reservation &&
              item.remaining && item.remaining==order.balance.reserved,"query working order mismatch");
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
    // Bind at publication, before any resume request. Re-capturing these
    // stamps when the replacement starts could bless an intervening edit.
    pins={{path,pin},{dir/"copy",local.file},{dir/"origin",origin.file}};
    if (writer_pin) pins.emplace_back(writer_path,*writer_pin);
    if (prefix.file.length) pins.emplace_back(prefix_path,prefix.file);
  }
  bool current() const {
    for (const auto& file:pins) if (!file.intact()) return false;
    const auto path=dir/"manifest";
    auto audit=[&] {return !writer_pin || runtime::verified_file_cut_v1(writer_path)==writer_pin;};
    std::future<bool> writer;
    if (writer_pin && prefix.file.length) writer=std::async(std::launch::async,audit);
    if (prefix.file.length && runtime::verified_file_cut_v1(prefix_path)!=prefix.file) return false;
    if (!(writer.valid() ? writer.get() : audit())) return false;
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
  std::unique_ptr<S> recover(S::DailyCheckpoint* point,bool remote,runtime::JournalCommitIoV1 io={}) {
    require(current(),"manifest mismatch");
    auto q=query();
    R::Reconciliation proof{origin,c.group.generation,s.day,q.accounts,q.positions,q.orders,{}};
    S::DailyArchive archive{c,{c.group,s.day,term,barrier},rates,dir/"copy",dir/"new",local,proof,
        q.ends,w.channels,dir/"origin",[&]() -> std::optional<Seal> {
          if (runtime::verified_file_cut_v1(dir/"origin")!=origin.file) return {};
          return origin;
        }};
    archive.checkpoint=point;
    archive.writer_io=io;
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
    w.channels.swap(fresh);  // fresh now holds the revoked predecessor channels.
    FenceOnError revoke{*this};
    for (const auto& row:q.cash) require(owner->exposure(row.account)==row.risk,"cash mismatch");
    for (const auto& row:q.positions)
      require(owner->position(row.account,row.venue,row.instrument)==row.lots,"position mismatch");
    for (const auto& item:pending) {
      const auto k=item.lane;
      Fact duplicate{};
      require(q.ends[k]->try_command(fresh[k],term,c.partitions[k].scope,item.order,{},next)
                ==Dispatch::Fenced &&
              owner->submit({c.group.generation,item.order.plan.order_id},next+1,duplicate)==B::Replay,
              "old order cannot resend");
    }
    if (remote) {
      // Only the parent has access to the actual IPC receiver. The child
      // inherited a revoked snapshot. Discard its validation channels before
      // the parent may grant the next term. No packet carries a capability.
      w.close();
      send_packet(1,'V');
      send_packet(1,t1);
      send_packet(1,times);
      if (fault=="resume-stall") {
        // Stop reading the in-flight reports immediately after validation.
        std::this_thread::sleep_for(3s);
        ::_exit(77);
      }
    }
    next_term();
    std::vector<Outstanding> carry;
    for (auto item:pending) {
      const auto k=item.lane;
      const S::Handle handle{c.group.generation,item.order.plan.order_id};
      if (carrying(item) && remote) {
        if (item.remaining==lots()) {
          const auto partial=memory_route_from_words_v1(receive_packet<MemoryRouteWordsV1>(0));
          require(partial.kind==Kind::Fill && partial.lots==1,"missing partial");
          apply(*owner,k,handle,partial,barrier+2,true);
          --item.remaining;
        }
        carry.push_back(item);
        continue;
      }
      if (carrying(item)) {
        require(!remote && item.remaining==1,"unexpected carried risk");
        auto observe=[](const auto&) {};
        auto& state=w.lifecycle[k];
        state.source=sources[k];
        runtime::HotPathIoScopeV1 hot;
        lifecycle::Response<decltype(observe)> response{*owner,*w.venues[k],w.channels[k],term,
            c.partitions[k],handle,item.order,barrier+2,state,observe};
        response.cancel_one();
        require(owner->exposure(c.partitions[k].scope.account_id).value().held,"cancel must preserve hold");
        response.duplicate(response.report(Kind::Fill,1,99));
        sources[k]=state.source;
        ++late;
        continue;
      }
      const auto trade=remote ? memory_route_from_words_v1(receive_packet<MemoryRouteWordsV1>(0))
                              : fill(item.lane,item.order,item.remaining);
      apply(*owner,item.lane,{c.group.generation,item.order.plan.order_id},trade,barrier+2,true);
    }
    pending.swap(carry);
    for (const auto& row:q.cash) {
      U held=0;
      for (const auto& item:pending)
        if (c.partitions[item.lane].scope.account_id==row.account) held+=item.remaining;
      require(owner->exposure(row.account).value().held==held,"residual working risk");
    }
    return owner;
  }

  bool carrying(const Outstanding& item) const {
    return options.carry && item.order.quote_sequence==1;
  }
  U working_lots(U i,U end) const {
    if (options.carry && i<s.routes()) return lots();
    const U depth=s.depth-(options.carry && term>1);
    return end-i<=depth*s.routes() ? (s.mixed && i%2 ? 1 : lots()) : 0;
  }
  void pace(Clock::time_point start_time,U offset) const {
    if (s.interval_us)
      std::this_thread::sleep_until(start_time+std::chrono::microseconds(offset*s.interval_us));
  }
  // An owner never writes storage on a trading turn. The checkpoint source
  // is captured in memory and its immutable prefix is copied on a worker.
  [[noreturn]] void child(U end,const Path& output,Flight& flight) {
    timeout_ms=options.silence_ms;
    const auto writer=count ? dir/"new" : root/"primary";
    auto io=flight.writer(fault!="missing-identity");
    if (fault=="before-sync" && count<options.kill_after && options.kill_after<=end) {
      io.sync=[](void* context,int) noexcept {
        return static_cast<Flight*>(context)->hold_fixture_sync();
      };
    }
    auto owner=!count ? start(io) : recover(nullptr,true,io);
    Guard guard(*owner,output,options,pins,[&] {return flight.intact(writer);});
    guard.check(true);
    dir=output;
    const auto source=owner->source(c.group.generation).value();
    const auto started=Clock::now();
    for (U i=begin;i<end;++i) {
      pace(started,i-begin);
      guard.check();
      flight.begin();
      const auto t=clock_at(i);
      const auto ticket=issue(*owner,i,t,guard);
      const auto command=memory_route_words_v1(ticket.command);
      if (i==begin && (fault=="partial" || fault=="stall")) {
        if (fault=="partial") send_packet(1,command.front());
        ::raise(SIGSTOP);
      }
      send_packet(1,command);
      if (working_lots(i,end)<lots()) {
        const auto trade=memory_route_from_words_v1(receive_packet<MemoryRouteWordsV1>(0));
        apply(*owner,i%s.routes(),ticket.handle,trade,t+5);
      }
      if (i+1==options.kill_after && fault=="gap") flight.interrupt();
      flight.commit(source,i+1,begin,end,options.checkpoint_every);
      if (i+1==options.kill_after) flight.interrupt();
    }
    guard.check(true);
    const auto cut=std::async(std::launch::async,[&] {
      return source.copy(dir/"copy").value();
    }).get();
    guard.check(true);
    send_packet(1,cut);
    require(receive_packet<char>(0)=='X',"cut not received");
    ::_exit(73);
  }
  // Only the fault harness may select a side of the first confirmation.
  // The archive worker can flush the initial headers without a single order.
  // Prepare the fixture before granting channels, never on a trading turn.
  void prepare_loss_fixture(const Flight& flight,U end) const {
    const bool before=fault=="before-sync";
    if (!before && fault!="after-sync" && fault!="replace-writer" &&
        fault!="missing-identity" && fault!="lost-prior") return;
    if (count>=options.kill_after || options.kill_after>end) return;
    const auto until=Clock::now()+std::chrono::milliseconds(options.silence_ms/2);
    while (!(before ? flight.fixture_sync_entered() : flight.confirmed())) {
      require(Clock::now()<until,"loss fixture missing writer event");
      std::this_thread::sleep_for(1ms);
    }
  }
  void resume_link(int commands,int replies,const Flight& flight,U end) {
    require(receive_packet<char>(commands)=='V',"missing validation");
    t1=receive_packet<U>(commands);
    times=receive_packet<S::DailyTimings>(commands);
    prepare_loss_fixture(flight,end);
    require(runtime::verified_file_cut_v1(dir/"copy")==local.file &&
            runtime::verified_file_cut_v1(dir/"origin")==origin.file && current(),"unverified owner");
    // The long recovery deadline ends before granting any channel. Initial
    // outstanding fills already travel under the active owner's deadline.
    timeout_ms=options.silence_ms;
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
    std::vector<Outstanding> carry;
    for (auto item:pending) {
      if (carrying(item)) {
        if (item.remaining==lots()) {
          send_packet(replies,memory_route_words_v1(fill(item.lane,item.order,1)));
          --item.remaining;
        }
        ++carried;
        carry.push_back(item);
      } else send_packet(replies,memory_route_words_v1(fill(item.lane,item.order,item.remaining)));
    }
    pending.swap(carry);
  }
  void receive_owner(OwnerProcess& peer,const Path& output,U end,Flight& flight,
                     const std::atomic<bool>& blocked) {
    // Recovery of a large previous generation may take longer than a
    // trading heartbeat. The old authority is already revoked here.
    timeout_ms=count ? std::max<U>(options.silence_ms,60000) : options.silence_ms;
    const auto next_writer=!count?root/"primary":dir/"new";
    if (!count) {
      prepare_loss_fixture(flight,end);
      w.open();
    } else resume_link(peer.commands,peer.replies,flight,end);
    writer_path=next_writer;
    writer_pin.reset();
    dir=output;
    t7=0;
    std::deque<U> arrivals;
    bool interrupted=false,revoked=false;
    try {
      for (U i=begin;i<end;++i) {
        const U k=i%s.routes();
        const auto order=memory_route_from_words_v1(receive_packet<MemoryRouteWordsV1>(peer.commands));
        require(!blocked.load(),"checkpoint failed");
        dispatch(k,order,clock_at(i));
        const U now=elapsed_ns();
        if (elapsed && !t7) t7=now-elapsed;
        arrivals.push_back(now);
        while (now-arrivals.front()>=1000000000) arrivals.pop_front();
        peak=std::max<U>(peak,arrivals.size());
        const auto held=working_lots(i,end);
        if (held) pending.push_back({k,order,held});
        count=i+1;
        if (held<lots()) send_packet(peer.replies,memory_route_words_v1(fill(k,order,lots()-held)));
      }
      w.close();
      revoked=true;
      timeout_ms=std::max<U>(options.silence_ms,60000);
      local=receive_packet<Seal>(peer.commands);
      timeout_ms=options.silence_ms;
      send_packet(peer.replies,'X');
    } catch (const Disconnected&) { interrupted=true; }
    detected_at=elapsed_ns();
    if (!revoked) w.close();
    fenced_at=revoked ? detected_at : elapsed_ns();
    const int status=peer.wait();
    lost_at=flight.interrupted_at();
    if (!lost_at) lost_at=detected_at;
    early_fenced=revoked;
    if (interrupted) {
      require(WIFSIGNALED(status) && flight.complete(count) && count>begin,
              "unverified loss boundary");
      ++crashes;
    } else require(WIFEXITED(status) && WEXITSTATUS(status)==73 && flight.complete(count),
                   "owner exit");
    peak_working=std::max<U>(peak_working,pending.size());
    // Always compare two storage objects. A killed writer can leave an
    // arbitrary byte prefix. Keep it immutable and compare it to the
    // independent in-memory handoff before allowing any recovery request.
    const auto rows=flight.image();
    std::future<Seal> copy;
    if (interrupted) {
      if (fault=="replace-writer") {
        std::filesystem::rename(writer_path,dir/"original-writer");
        std::filesystem::copy_file(dir/"original-writer",writer_path);
      }
      require(flight.confirmed(),"unconfirmed writer: no synchronized prefix");
      require(flight.intact(writer_path,true),"unconfirmed writer: identity or length changed");
      // The owner is reaped. Seal the immutable image into separate files
      // concurrently, but never publish a copy without the original writer.
      copy=std::async(std::launch::async,[&,rows] {
        return S::Source::archive_image(c,rows,dir/"recovered").value();
      });
    }
    origin=S::Source::archive_image(c,rows,dir/"origin").value();
    if (interrupted) {
      writer_pin=check_writer(writer_path,dir/"origin",flight.expected_writer());
      require(bool(resources.retain(writer_path,*writer_pin)),"interrupted writer storage");
      local=copy.get();
      require(flight.intact(writer_path,true),"writer substitution");
      require(!::link((dir/"recovered").c_str(),(dir/"copy").c_str()) &&
              !::unlink((dir/"recovered").c_str()),"conflicting interrupted copy");
    }
    require(local.file.inode!=origin.file.inode && local.manifest==origin.manifest &&
        local.cut.attempted==origin.cut.attempted && !origin.cut.first_loss &&
        local.file.length==origin.file.length && local.file.crc32==origin.file.crc32 &&
        resources.retain(dir/"copy",local.file) && resources.retain(dir/"origin",origin.file),
        "independent copies");
  }

  // Only the main controller thread prepares and consumes the private
  // checkpoint. Its receiver keeps accepting IPC traffic during each build.
  void checkpoints(Flight& flight,const Path& output,std::future<void>& receiver,
                   std::unique_ptr<S::DailyCheckpoint>& point) {
    U previous=0;
    Resources::Custody prior;
    for (U i=0;options.checkpoint_every || i<2;++i) {
      auto next=[&]{ return options.checkpoint_every ? flight.latest() : flight.cut(i); };
      while (next()<=previous && receiver.wait_for(1ms)!=std::future_status::ready) {}
      const U n=next();
      if (options.checkpoint_every && n<=previous) break;
      if (!n || n<=previous) continue;
      const auto at=elapsed_ns();
      const auto path=output/(options.checkpoint_every ? "prefix-"+std::to_string(n) :
                              (i ? "prefix" : "early"));
      const auto candidate=S::Source::archive_image(c,flight.image(n),path).value();
      auto custody=resources.retain(path,candidate.file);
      require(bool(custody),"checkpoint retention");
      // Release both replay graphs before reserving a new pair. Keep the
      // pinned file until a full replacement has passed verification.
      point.reset();
      auto prepared=S::prepare_daily_checkpoint(c,path,candidate,resources.readers());
      require(bool(prepared),"checkpoint preparation");
      if (prior) {
        require(runtime::verified_file_cut_v1(prefix_path)==prefix.file,"lost checkpoint");
        if (options.checkpoint_every)
          require(!::unlink(prefix_path.c_str()) && resources.release(prior),"checkpoint release");
      }
      prior=std::move(custody);
      point=std::move(prepared);
      prefix=candidate;
      prefix_path=path;
      previous=n;
      ++checkpoint_count;
      warm_ns+=elapsed_ns()-at;
    }
  }
  Path prefix_path;
  void fence() noexcept {
    // Closed venues may already have moved into the settlement worker.
    for (U k=0;k<std::min(w.channels.size(),w.venues.size());++k)
      if (w.venues[k]) (void)w.venues[k]->revoke(w.channels[k]);
    w.channels.clear();
  }
  // Fork only from the single-threaded supervisor with no active grant.
  pid_t lose(U end,bool warm,std::unique_ptr<S::DailyCheckpoint>& point) {
    const auto output=!count?root:root/("cut-"+std::to_string(term+1));
    if (count) require(std::filesystem::create_directory(output),"cut directory");
    if (warm && fault=="checkpoint")
      require(std::filesystem::create_directory(output/"early"),"checkpoint conflict");
    Flight flight(s.count()*(s.mixed ? 6 : 3)+s.routes()*s.depth);
    int orders[2],reports[2];
    require(!::pipe(orders) && !::pipe(reports),"daily pipes");
    for (int fd:{orders[0],orders[1],reports[0],reports[1]}) nonblocking(fd);
    const auto pid=::fork();
    require(pid>=0,"fork");
    if (!pid) {
      if (::dup2(orders[1],1)<0 || ::dup2(reports[0],0)<0) ::_exit(126);
      for (int fd:{orders[0],orders[1],reports[0],reports[1]}) if (fd>2) ::close(fd);
      try { child(end,output,flight); }
      catch (const std::exception& e) { std::cerr<<"daily owner: "<<e.what()<<std::endl; }
      ::_exit(127);
    }
    ::close(orders[1]);
    ::close(reports[0]);
    OwnerProcess peer{pid,orders[0],reports[1]};
    try {
      std::atomic<bool> blocked{};
      auto receive=[&] {
        try { receive_owner(peer,output,end,flight,blocked); }
        catch (...) { fence();throw; }
      };
      if (warm) {
        auto receiver=std::async(std::launch::async,receive);
        try { checkpoints(flight,output,receiver,point); }
        catch (...) { blocked.store(true); receiver.wait(); throw; }
        receiver.get();
        // An unexpected loss can predate the first checkpoint or leave no
        // suffix. Revert to full, independently verified replay in that case.
        if (point && prefix.cut.attempted>=origin.cut.attempted) {
          point.reset();
          prefix={};
        }
      } else receive();
      if (fault=="lost-prior" && crashes && !pins.empty())
        std::filesystem::rename(pins.front().path,output/"withdrawn");
      // The child can die between audit ticks. Check the predecessor once
      // more after revocation and before replacing its recovery manifest.
      for (const auto& file:pins) require(file.current(),"lost predecessor evidence");
      publish();
      ready_at=elapsed_ns();
    } catch (...) {
      fence();
      std::cerr<<"daily_stopped frozen=1 orders="<<count<<" working="<<pending.size()<<std::endl;
      throw;
    }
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
  void trade(S& owner,U from,U to,Guard* existing=nullptr) {
    std::optional<Guard> watch;
    FenceOnError revoke{*this};
    if (!existing) existing=&watch.emplace(owner,root,options,pins);
    existing->check(true);
    std::deque<U> arrivals;
    const auto started=Clock::now();
    for (U i=from;i<to;++i) {
      pace(started,i-from);
      existing->check();
      const U k=i%s.routes(),t=clock_at(i);
      const auto ticket=issue(owner,i,t,*existing);
      dispatch(k,ticket.command,t);
      const auto now=elapsed_ns();
      if (elapsed && !t7) t7=now-elapsed;
      arrivals.push_back(now);
      while (now-arrivals.front()>=1000000000) arrivals.pop_front();
      post_peak=std::max<U>(post_peak,arrivals.size());
      apply(owner,k,ticket.handle,fill(k,ticket.command,lots()),t+5);
    }
    w.close();
    existing->check(true);
    count=to;
    for (const auto& end:w.venues) {
      const auto cut=end->cut().value();
      require(!cut.reserved && cut.orders==s.rounds && cut.position==std::int64_t(s.rounds*lots()),
              "complete generation");
    }
  }
  void seal(S& owner,const Path& path,bool more,Guard* guard=nullptr) {
    // The receiver has already been revoked. Keep sampling the primary,
    // standby and evidence while the cold worker builds a large archive.
    auto wait=[&](auto task) {
      if (guard) {
        while (task.wait_for(5ms)!=std::future_status::ready) guard->check();
        guard->check(true);
      }
      return task.get();
    };
    const auto tip=owner.published(c.group.generation);
    const auto src=owner.source(c.group.generation).value();
    const auto result=wait(std::async(std::launch::async,[&] {return src.copy(path);}));
    require(result && result->cut.attempted==tip && tip>origin.cut.attempted &&
            resources.retain(path,result->file),"continuation durability");
    local=*result;
    // At the cold segment boundary, credit only the progress already
    // confirmed by the session. A copied file alone cannot clear backlog.
    const auto sample=owner.sample(0,1,elapsed_ns());
    require(sample && !sample->failed_writers && !sample->state.isolated,"daily archive progress");
    // A continuation emits quote, submit and fill for each order. Only
    // replay the sealed cut if those rows could trip protection. Keep one
    // spare row because reaching the high watermark latches protection
    // before the next sample can credit confirmations from either writer.
    const auto rows=3*s.count()+1;
    if (more && !owner.admission_room(rows)) {
      const bool verified=wait(std::async(std::launch::async,[&] {
        return bool(src.verify(path,local,tip,resources.readers()));
      }));
      require(verified,"daily continuation replay");
      require(owner.sample(0,1,elapsed_ns()).has_value(),"daily continuation progress");
      require(owner.admission_room(rows),"daily continuation credit");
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
    // trade() has revoked this entire window. Do not retain channel
    // handles after their receivers move to the asynchronous receipt.
    w.channels.clear();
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
    FenceOnError revoke{*this};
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
      // Keep dead-writer storage charged. A partial journal can contradict
      // the independent evidence but can never authorize an order.
      if (recovery && !writer_pin && std::filesystem::file_size(writer)) {
        const auto file=runtime::verified_file_cut_v1(writer);
        require(file && resources.retain(writer,*file),"prior writer storage");
      }
      recovery={};
      if (point) require(prefix.cut.attempted<local.cut.attempted,"verified checkpoint");
      std::cout<<"daily_ready owner="<<old<<" orders="<<count<<" peak="<<peak
               <<" term="<<term<<" working="<<pending.size()<<" unexpected="<<crashes
               <<" carried="<<carried<<" fenced_ns="<<fenced_at-lost_at
               <<" prior_T1_ns="<<t1<<" prior_T2_ns="<<times.load<<" prior_T3_ns="<<times.replay
               <<" prior_T4_ns="<<times.rebuild<<" prior_T5_ns="<<times.reconcile
               <<" prior_T6_ns="<<times.authorize<<" prior_T7_ns="<<t7<<std::endl;
      std::string request;
      require(std::getline(std::cin,request) && request=="--resume-daily","explicit resume required");
      read_before=reads().value_or(0);
      elapsed=elapsed_ns();
      t7=0;
      recovery=resources.admit({1,point?1ULL<<20:s.budget(),s.count()*3,s.count()*2048,128,
          {s.count()*3,1<<20,s.count()}},dir,{memory_limit,64ULL<<20},sample);
      require(bool(recovery),"restart budget");
      if (last) {
        owner=recover(point.get(),false);
        if (point) require(times.prefix_rows && times.delta_rows,"empty incremental replay");
        recovered=count;
        if (auto io=reads(); io && read_before && *io>=read_before) read_bytes=*io-read_before;
      } else {
        require(current(),"stale restart");
      }
    }
    Guard guard(*owner,root,options,pins);
    trade(*owner,begin,s.count(),&guard);
    verify(*owner,1);
    seal(*owner,root/"continuation",s.segments>1,&guard);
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
        FenceOnError revoke_window{*this};
        w.open();
        sources.assign(s.routes(),1);
        origin={};
        trade(*owner,0,s.count(),&guard);
        if (closing.valid()) install(*owner,closing);
        verify(*owner,segment);
        seal(*owner,root/("continuation-"+std::to_string(segment)),segment<s.segments,&guard);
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
             <<" early_fenced="<<early_fenced<<" detect_ns="<<detected_at-lost_at<<" revoke_ns="<<fenced_at-detected_at
             <<" evidence_ns="<<ready_at-fenced_at<<" approval_wait_ns="<<elapsed-ready_at
             <<" interruption_ns="<<(elapsed ? elapsed-lost_at+t7 : 0)
             <<" unexpected="<<crashes<<" carried="<<carried<<" late="<<late
             <<" checkpoints="<<checkpoint_count
             <<" checkpoint_ns="<<warm_ns<<" prefix_rows="<<times.prefix_rows
             <<" delta_rows="<<times.delta_rows<<" losses="<<options.losses
             <<" post_peak="<<post_peak<<" recovery_read_bytes="<<read_bytes
             <<" read_sample="<<(read_bytes!=0)
             <<" working_peak="<<peak_working<<" segments="<<s.segments<<" day="<<s.next_day
             <<" orders="<<s.count()*s.segments<<" lots="<<lots()*s.count()*s.segments
             <<" settled="<<(s.segments>1?s.count():0)<<std::endl;
  }
};
int execute(const Path& root,Scenario s,DailyOptions options,U memory,std::string_view fault={}) {
  require(!::mkdir(root.c_str(),0700),"new private directory required");
  std::signal(SIGPIPE,SIG_IGN);
  Controller controller(root,s,options,memory);
  controller.fault=fault;
  if (fault=="writer") require(std::filesystem::create_directory(root/"primary"),"writer fault");
  try { controller.run(); }
  catch (...) {
    controller.fence();
    std::cerr<<"daily_fenced frozen=1 working="<<controller.pending.size()<<std::endl;
    throw;
  }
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
