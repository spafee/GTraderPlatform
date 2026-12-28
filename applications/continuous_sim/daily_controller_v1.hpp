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
struct Baseline {
  Scenario s;
  Config c;
  std::vector<R::Funding> funds;
  std::vector<S::Tariff> rates;
  S::Limits limits;
  U count,barrier;
  explicit Baseline(Scenario scenario):s(scenario),c(layout(s)),funds(balances(c,s)),
      limits{2,s.budget(),18,s.count()},count(s.count()-s.routes()),barrier(120+10*count) {
    for (auto& p:c.partitions) p.strategy.threshold_ticks=99;
    for (U a=0;a<s.accounts;++a) for (U k=0;k<s.contracts;++k)
      rates.push_back({41,10+a,s.day,99,100,2,1,2,7,99+k});
  }
  Window::Ticket issue(S& owner,U i,U t) const {
    const U k=i%s.routes();
    const auto& p=c.partitions[k];
    Quote tick{p.strategy.source,i/s.routes()+1,7,p.scope.instrument_id,t+1,t+2,
               {2,1,std::uint32_t(s.day)},98,99,2,4};
    Window::Ticket ticket;
    runtime::HotPathIoScopeV1 hot;
    require(owner.quote(k,tick,t+3,t+3,ticket.handle)==B::Reserved,"daily reserve");
    require(owner.submit(ticket.handle,t+4,ticket.command)==B::Submitted,"daily submit");
    return ticket;
  }
};
Fact complete(const Fact& order) {
  return {0,Kind::Fill,order.plan,order.quote_sequence,order.quote_sequence+1,
          order.plan.order_id,order.plan.order_id,0,1,99};
}
// Same-build offline IPC only. No counter capability or pointer crosses the pipe.
void primary(const Path& dir,const Baseline& b) {
  const auto& c=b.c;
  auto owner=S::start_daily(c,{c.group,b.s.day,1,100},b.limits,b.funds,b.rates,dir/"primary");
  require(bool(owner),"start daily");
  const auto begin=Clock::now();
  for (U i=0;i<b.count;++i) {
    if (b.s.interval_us)
      std::this_thread::sleep_until(begin+std::chrono::microseconds(i*b.s.interval_us));
    const U t=100+10*i;
    const auto ticket=b.issue(*owner,i,t);
    send_packet(1,memory_route_words_v1(ticket.command));
    if (i+1==b.count) break;
    const auto fill=memory_route_from_words_v1(receive_packet<MemoryRouteWordsV1>(0));
    runtime::HotPathIoScopeV1 hot;
    require(owner->report(ticket.handle,c.partitions[i%b.s.routes()].scope,fill,t+5)
            ==B::Reported,"daily fill");
  }
  std::async(std::launch::async,[&,src=owner->source(c.group.generation).value()] {
    send_packet(1,src.copy(dir/"copy").value());
    send_packet(1,src.copy(dir/"origin").value());
  }).get();
  require(receive_packet<char>(0)=='X',"cut not received");
  ::_exit(73);
}

struct Controller:Baseline {
  Path dir;
  Resources resources;
  Resources::Lease lease;
  Resources::Observation sample;
  Window w;
  Seal local{},origin{};
  Fact last{};
  U peak{};
  Controller(const Path& root,Scenario scenario,U memory)
      :Baseline(scenario),dir(root),resources(memory,memory),
       lease(resources.admit({1,s.budget(),s.count()*3,s.count()*2048,128,
             {s.count()*6,1<<20,s.count()}},root,{memory,64ULL<<20},sample)),
       w(admitted(),1,s) {}
  const Config& admitted() const {
    require(bool(lease),"daily resource admission");
    return c;
  }
  void dispatch(U k,const Fact& order,U t,U term,const End::Channel& channel) {
    const auto& p=c.partitions[k];
    runtime::HotPathIoScopeV1 hot;
    require(w.venues[k]->try_command(channel,term,p.scope,order,
        {t+1,t+2,t+3,p.strategy.max_age_ns},t+4)==Dispatch::Applied,"receiver submit");
  }
  Fact fill(U k,const Fact& order) {
    const auto trade=complete(order);
    runtime::HotPathIoScopeV1 hot;
    require(w.venues[k]->try_report(c.partitions[k].scope,trade)==Dispatch::Applied,"receiver fill");
    return trade;
  }
  pid_t lose(const char* self,const char* mode) {
    int orders[2],reports[2];
    require(!::pipe(orders) && !::pipe(reports),"daily pipes");
    const auto pid=::fork();
    require(pid>=0,"fork");
    if (!pid) {
      if (::dup2(orders[1],1)<0 || ::dup2(reports[0],0)<0) ::_exit(126);
      for (int fd:{orders[0],orders[1],reports[0],reports[1]}) if (fd>2) ::close(fd);
      ::execlp(self,self,"--daily-owner",dir.c_str(),mode,static_cast<char*>(nullptr));
      ::_exit(127);
    }
    ::close(orders[1]);
    ::close(reports[0]);
    try {
      w.open();
      std::deque<U> arrivals;
      for (U i=0;i<count;++i) {
        const U k=i%s.routes();
        last=memory_route_from_words_v1(receive_packet<MemoryRouteWordsV1>(orders[0]));
        dispatch(k,last,100+i*10,1,w.channels[k]);
        const U now=elapsed_ns();
        arrivals.push_back(now);
        while (now-arrivals.front()>=1000000000) arrivals.pop_front();
        peak=std::max<U>(peak,arrivals.size());
        if (i+1<count) send_packet(reports[1],memory_route_words_v1(fill(k,last)));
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
    return pid;
  }
  // The surviving controller owns the baseline and the receiver objects.
  // A file or an operator request alone cannot confer a grant.
  std::string manifest() const {
    std::ostringstream out;
    out<<"daily-v1 "<<c.group.tenant<<' '<<c.group.partition<<' '<<c.group.generation
       <<' '<<c.group.revision<<' '<<s.day<<" 1 100 2 "<<barrier<<' '<<count<<' '
       <<s.capacity()<<' '<<s.routes()<<' '<<capital<<' '<<last.plan.order_id<<'\n';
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
    return out.str();
  }
  void resume(pid_t old) {
    const auto text=manifest();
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
    const auto pin=runtime::verified_file_cut_v1(path).value();
    require(bool(resources.retain(path,pin)),"manifest retention");
    std::cout<<"daily_ready owner="<<old<<" orders="<<count<<" peak="<<peak<<std::endl;
    std::string request;
    require(std::getline(std::cin,request) && request=="--resume-daily","explicit resume required");
    const auto start=elapsed_ns();
    auto current=[&] {
      if (runtime::verified_file_cut_v1(path)!=pin || manifest()!=text) return false;
      std::ifstream file(path);
      std::string data(text.size(),' ');
      return file.read(data.data(),data.size()) && data==text && file.peek()==EOF;
    };
    require(current(),"manifest mismatch");
    auto recovery=resources.admit({1,s.budget(),s.count()*3,s.count()*2048,128,
        {s.count()*3,1<<20,s.count()}},dir,{s.memory(),64ULL<<20},sample);
    require(bool(recovery),"restart budget");
    std::vector<R::OrderCut> orders;
    std::vector<R::PositionCut> positions;
    std::vector<R::AccountCut> accounts;
    std::vector<S::DailyCash> cash;
    std::vector<End*> ends;
    std::map<std::array<U,3>,std::int64_t> holdings;
    orders.reserve(count);
    for (U k=0;k<s.routes();++k) {
      ends.push_back(w.venues[k].get());
      const auto history=ends.back()->history().value();
      const auto& cut=history.cut;
      const auto& p=c.partitions[k];
      const U held=k+1==s.routes();
      require(cut.scope==p.scope && cut.term==1 && !cut.isolated && !cut.inspection_only &&
              cut.reserved==held && cut.orders==s.rounds-1 && cut.facts==2*cut.orders-held &&
              cut.position==std::int64_t(cut.orders-held),"receiver cut");
      holdings[{cut.scope.account_id,7,cut.scope.instrument_id}]+=cut.position;
      U n=0;
      for (const auto& row:history.facts()) {
        if (n++%2) {
          require(row.kind==Kind::Fill && row.plan.order_id==orders.back().order &&
                  row.lots==1 && row.price_ticks==99,"receiver fill identity");
          continue;
        }
        const auto& plan=row.plan;
        require(row.kind==Kind::Submit && row.quote_sequence==n/2+1 &&
                plan.intent_id==p.strategy.intent_id_base+row.quote_sequence &&
                plan.lots==1 && plan.limit_price_ticks==99,"receiver identity");
        const U done=n<cut.facts;
        orders.push_back({cut.scope.account_id,7,cut.scope.instrument_id,plan.order_id,
            plan.reservation_id,plan.intent_id,{0,done,1-done,99*done,0,std::int64_t(done),
                                                true,false,false,false,false,0}});
      }
    }
    for (const auto& [key,lots]:holdings) positions.push_back({key[0],key[1],key[2],lots});
    for (const auto& f:funds) {
      const U held=f.account==funds.back().account,n=count/s.accounts-held;
      const U available=capital-102*(n+held);
      accounts.push_back({f,{origin.cut.attempted,n,held,capital-2*n,available,100*n,100*held,
                            2*n,2*held},c.partitions.front().limit-held});
      cash.push_back({f.account,{held,n,2*n,100*n,100*held,2*held,available}});
    }
    R::Reconciliation proof{origin,c.group.generation,s.day,accounts,positions,orders,{}};
    S::DailyArchive archive{c,{c.group,s.day,1,100},rates,dir/"copy",dir/"new",local,proof,
        ends,w.channels,[&]() -> std::optional<Seal> {
          if (runtime::verified_file_cut_v1(dir/"origin")!=origin.file) return {};
          return origin;
        }};
    S::DailyRestart plan{{c.group,s.day,2,barrier},limits,c.group,s.budget()/8,{},{},0,cash,positions};
    S::Handle working{c.group.generation,last.plan.order_id};
    const S::WorkingOrder query{working,1,0,S::QueryTerms::Original};
    plan.working={&query,1};
    S::DailyTimings times;
    plan.timings=&times;
    std::vector<End::Channel> fresh;
    auto trusted=[&](auto items,const auto& approval) {
      return items.size()==1 && items.data()==&archive && &approval==&plan &&
          approval.grant.scope==c.group && approval.grant.day==s.day &&
          approval.grant.term==2 && approval.grant.valid_from_ns==barrier &&
          approval.working.size()==1 && approval.working.front().handle.order==orders.back().order &&
          current();
    };
    const U t1=elapsed_ns()-start;
    auto owner=SupervisorV1::recover_daily({&archive,1},plan,resources.readers(),trusted,fresh);
    require(owner && fresh.size()==s.routes(),"daily recovery");
    for (const auto& row:cash) require(owner->exposure(row.account)==row.risk,"cash mismatch");
    const auto& scope=c.partitions.back().scope;
    Fact duplicate{};
    require(ends.back()->try_command(w.channels.back(),1,scope,last,{},barrier)==Dispatch::Fenced &&
            owner->submit(working,barrier+1,duplicate)==B::Replay,"old order cannot resend");
    const auto late=fill(s.routes()-1,last);
    require(owner->report(working,scope,late,barrier+2)==B::Reported,"late fill");
    U t7=0;
    for (U k=0;k<s.routes();++k) {
      const U t=barrier+10*(k+1);
      const auto ticket=issue(*owner,count+k,t);
      dispatch(k,ticket.command,t,2,fresh[k]);
      if (!k) t7=elapsed_ns()-start;
      const auto trade=fill(k,ticket.command);
      require(owner->report(ticket.handle,c.partitions[k].scope,trade,t+5)==B::Reported &&
              ends[k]->revoke(fresh[k]) && ends[k]->cut()->orders==s.rounds &&
              ends[k]->cut()->position==std::int64_t(s.rounds),"new order");
    }
    for (const auto& f:funds) {
      const U n=s.count()/s.accounts;
      require(owner->exposure(f.account)==S::Exposure{0,n,2*n,100*n,0,0,capital-102*n},"final cash");
    }
    // Seal the continuation off owner before measuring retained disk use.
    const auto continuation=std::async(std::launch::async,
        [&,src=owner->source(c.group.generation).value()] {
          return src.copy(dir/"continuation");
        }).get();
    require(continuation && continuation->cut.attempted>origin.cut.attempted &&
            resources.retain(dir/"continuation",continuation->file),"continuation durability");
    struct rusage usage{};
    require(!getrusage(RUSAGE_SELF,&usage),"peak memory");
    U rss=usage.ru_maxrss;
#ifdef __linux__
    rss*=1024;
#endif
    U bytes=0;
    for (const auto& file:std::filesystem::directory_iterator(dir))
      if (file.is_regular_file()) bytes+=file.file_size();
    std::cout<<"daily_resumed owner="<<::getpid()<<" slots="<<s.capacity()<<" new="<<s.routes()
             <<" T1_ns="<<t1<<" T2_ns="<<times.load<<" T3_ns="<<times.replay
             <<" T4_ns="<<times.rebuild<<" T5_ns="<<times.reconcile<<" T6_ns="<<times.authorize
             <<" T7_ns="<<t7<<" peak_rss_bytes="<<rss<<" files_bytes="<<bytes
             <<" archive_bytes="<<local.file.length<<" disk_available="<<sample.disk_available<<std::endl;
  }
};
int run_daily(int argc,char** argv) {
  require(argc==4 || argc==5,"--daily-controller DIR smoke|capacity [memory MiB]");
  std::signal(SIGPIPE,SIG_IGN);
  const auto s=profile(argv[3]);
  if (std::string_view(argv[1])=="--daily-owner") primary(argv[2],Baseline(s));
  U memory=s.budget_mib;
  if (argc==5) {
    const auto end=argv[4]+std::strlen(argv[4]);
    auto r=std::from_chars(argv[4],end,memory);
    require(r.ec==std::errc{} && r.ptr==end && memory && memory<=s.budget_mib,"memory MiB");
  }
  require(!::mkdir(argv[2],0700),"new private directory required");
  Controller controller(argv[2],s,memory<<20);
  controller.resume(controller.lose(argv[0],argv[3]));
  return 0;
}
}
}
