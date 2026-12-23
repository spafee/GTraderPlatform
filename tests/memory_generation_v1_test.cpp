#ifdef NDEBUG
#undef NDEBUG
#endif
#include "in_memory_execution_fixture.hpp"
#include <gtrader/execution_projection/memory_generation_v1.hpp>
#include <gtrader/execution_projection/memory_sidecar_v1.hpp>
#include <gtrader/execution_projection/simulated_counter_v1.hpp>
#include <gtrader/execution_projection/generation_issuer_v1.hpp>
#include <sys/resource.h>
#include <fcntl.h>
#include <cerrno>
#include <algorithm>
#include <array>
#include <ctime>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <semaphore>
#include <thread>
#include <string_view>
#include <sys/wait.h>
#include <unistd.h>

namespace {
using namespace gtrader;
using namespace execution_projection;
using Word=std::uint64_t;
using Fact=MemoryRouteFactV1;
using Kind=MemoryRouteKindV1;
using Mode=MemorySidecarOpenModeV1;
using Status=InMemoryExecutionStatusV1;
using Clock=std::chrono::steady_clock;
constexpr auto buy=contracts::Side::Buy;
Word now() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
}

using Supervisor=MemoryGenerationV1;
using Window=Supervisor::Window;
using Cut=Supervisor::Cut;
struct Sample {
  Word first{},pause_start{},pause_end{},while_paused{},blocked{},peak{},position{},held{};
};
void transfer(int fd,void* data,std::size_t bytes,bool send) {
  auto p=static_cast<char*>(data);
  while (bytes) {
    auto n=send ? ::write(fd,p,bytes) : ::read(fd,p,bytes);
    assert(n>0);
    p+=n;
    bytes-=n;
  }
}

InMemoryExecutionV1 window_owner(Window w,test::MemoryFixture& f) {
  const auto n=w.count;
  f.stream.epoch=w.scope.epoch;
  f.strategy.source.epoch=w.scope.feed_epoch;
  f.strategy.lots=1;
  f.strategy.max_sequence=n+1;
  f.strategy.intent_id_base+=w.base;
  std::vector<oms::Order> orders(n);
  std::vector<InMemoryExecutionSlotV1> slots(n);
  for (Word i=0;i<n;++i) {
    const auto k=w.base+i;
    orders[i]={1,902+k,1,10,7,99,8,buy};
    slots[i]={301+k,0,0,902+k,1,802+k,86+k};
  }
  return InMemoryExecutionV1(f.scope,n,f.stream,31,f.initial,orders,slots,4099,
      f.strategy,f.reference,MemoryProtectionV1{20241128,4095,1024,5});
}

[[noreturn]] void trade(Window w,int fd,const std::filesystem::path& path,bool stall) {
  ::alarm(30);
  const auto n=w.count;
  test::MemoryFixture f;
  auto owner=window_owner(w,f);
  SimulatedCounterV1 empty(w.scope,n,1,1),gateway(w.scope,n,n,n*5);
  assert(empty.fence_and_close({0,0,1,0,{1,10,7,99,20241128,31,90,7,w.scope.epoch}}));
  assert(owner.start_empty(empty,99)==MemoryRecoveryV1::Ready);
  auto permit=owner.bind_gateway(gateway);
  assert(permit);
  std::binary_semaphore ready{0},saved{0};
  std::atomic<Word> sent{},received{};
  Sample sample;
  Fact request{},fill{};
  std::thread writer([&] {
    MemorySidecarV1 out(path,w.scope,Mode::CreateNew);
    assert(out.healthy());
    sample.pause_start=now();
    ready.release();
    if (stall) std::this_thread::sleep_for(std::chrono::milliseconds(150));
    sample.pause_end=now();
    sample.while_paused=received.load();
    const auto target=2*n-2;
    while (owner.delivered()<target) {
      const auto step=out.consume_batch(owner,std::min<Word>(32,target-owner.delivered()));
      assert(step==MemorySidecarStepV1::Stored || step==MemorySidecarStepV1::Empty);
    }
    saved.release();
    for (;;) ::pause();
  });
  std::thread receiver([&] {
    assert(gateway.bind_receiver(permit));
    for (Word i=1;i<=n;++i) {
      while (sent.load()!=i) {}
      Fact item{};
      assert(gateway.try_receive(105+i,item)==SimulatedCounterV1::Receive::Accepted && item==request);
      if (i==1) sample.first=now();
      fill={0,Kind::Fill,item.plan,i,1+i,999999+w.base+i,w.base+i,0,1,99};
      assert(gateway.record(w.scope,fill));
      received.store(i);
    }
  });
  ready.acquire();
  for (Word i=1;i<=n;++i) {
    assert(owner.try_route(f.quote(i),104+i,request)==Status::HandedOff);
    assert(!owner.throttled());
    sent.store(i);
    while (received.load()!=i) {}
    assert(owner.try_report(w.scope,fill)==Status::ReportApplied);
    sample.peak=std::max<Word>(sample.peak,owner.pending());
  }
  receiver.join();
  saved.acquire();
  assert(owner.remaining_order_slots()==0 && owner.pending()==2);
  assert(owner.try_route(f.quote(n+1),105+n,request)==Status::SlotsExhausted);
  assert(owner.position_lots()==gateway.position_lots() && owner.reserved_lots()==0);
  sample.position=gateway.position_lots();
  sample.held=gateway.reserved_lots();
  transfer(fd,&sample,sizeof sample,true);
  auto facts=gateway.facts();
  assert(facts.size()==2*n);
  for (auto fact:facts) transfer(fd,&fact,sizeof fact,true);
  for (;;) ::pause();
}

void run(Word count,Word generations,bool paced,bool interrupt=false) {
  const Supervisor::Policy policy{{1,10,7,99,31,90,7,42,20241128,300,20,3,7},
      count*generations,count,11*count*generations,10,1,86,100,902,802,301,1000000,100,99};
  Supervisor supervisor(policy);
  char root[]="/tmp/gt-generations-XXXXXX";
  assert(::mkdtemp(root));
  const auto start=Clock::now();
  Word previous=0;
  for (Word g=0;g<generations;++g) {
    const auto grant=supervisor.issue();
    assert(grant && !supervisor.issue() && grant->base==g*count);
    const auto path=std::filesystem::path(root)/std::to_string(g);
    int channel[2];
    assert(::pipe(channel)==0);
    const auto pid=::fork();
    assert(pid>=0);
    if (!pid) {
      ::close(channel[0]);
      trade(*grant,channel[1],path,paced && g%2);
    }
    ::close(channel[1]);
    Sample sample;
    transfer(channel[0],&sample,sizeof sample,false);
    std::vector<Fact> rows(2*count);
    transfer(channel[0],rows.data(),rows.size()*sizeof(Fact),false);
    ::close(channel[0]);
    for (Word i=0;i<rows.size();++i) rows[i].delivery_sequence=i+1;
    if (previous) assert(sample.first>previous);
    if (paced && g%2)
      assert(sample.pause_end-sample.pause_start>=150000000 && !sample.blocked &&
             sample.while_paused && sample.while_paused<=count);
    if (paced) std::this_thread::sleep_until(start+std::chrono::seconds(8*(g+1)));
    const auto fault=now();
    assert(::kill(pid,SIGKILL)==0);
    int status{};
    assert(::waitpid(pid,&status,0)==pid && WIFSIGNALED(status) && WTERMSIG(status)==SIGKILL);
    Cut cut{*grant,supervisor.position()+sample.position,
            supervisor.available()-11*sample.position,sample.held,true,true};
    assert(supervisor.matches(cut,rows));
    if (interrupt) {
      // A helper dies after restoring only the submit. The surviving issuer
      // must not infer a fill from a durable submit or release a second grant.
      const auto helper=::fork();
      assert(helper>=0);
      if (!helper) {
        assert(!supervisor.matches(cut,rows));
        MemorySidecarV1 partial(path,grant->scope,Mode::RecoverExisting);
        const auto before=partial.facts();
        assert(before.size()==rows.size()-2 && std::equal(before.begin(),before.end(),rows.begin()));
        assert(partial.append(rows[before.size()]));
        ::kill(::getpid(),SIGKILL);
        ::_exit(2);
      }
      assert(::waitpid(helper,&status,0)==helper && WIFSIGNALED(status) && WTERMSIG(status)==SIGKILL);
    }
    if (interrupt || !g)
      assert(!supervisor.seal(cut,rows,path) && !supervisor.issue());
    {
      MemorySidecarV1 out(path,grant->scope,Mode::RecoverExisting);
      const auto prefix=out.facts();
      assert(out.healthy() && prefix.size()==rows.size()-(interrupt ? 1 : 2) &&
             std::equal(prefix.begin(),prefix.end(),rows.begin()));
      for (auto i=prefix.size();i<rows.size();++i) assert(out.append(rows[i]));
    }
    if (g && interrupt)
      assert(!supervisor.seal(cut,rows,std::filesystem::path(root)/std::to_string(g-1)));
    for (int i=0;i<7;++i) {
      auto bad=cut;
      if (i==0) bad.isolated=false;
      if (i==1) bad.final=false;
      if (i==2) ++bad.reserved;
      if (i==3) ++bad.available;
      if (i==4) --bad.position;
      if (i==5) --bad.window.scope.epoch;
      if (i==6) --bad.window.scope.feed_epoch;
      assert(!supervisor.seal(bad,rows,path) && !supervisor.issue());
    }
    const auto last=rows.back();
    rows.back().execution_id=rows[1].execution_id;
    assert(!supervisor.matches(cut,rows));
    rows.back()=last;
    assert(supervisor.seal(cut,rows,path) && !supervisor.seal(cut,rows,path));
    assert(supervisor.position()==(g+1)*count && supervisor.available()==11*(generations-g-1)*count);
    std::printf("generation=%llu first=%llu fault=%llu sealed=%llu position=%llu paused=%llu begin=%llu end=%llu progress=%llu peak=%llu retries=%llu\n",
        (unsigned long long)g,(unsigned long long)sample.first,(unsigned long long)fault,
        (unsigned long long)now(),(unsigned long long)supervisor.position(),
        (unsigned long long)(paced && g%2),(unsigned long long)sample.pause_start,
        (unsigned long long)sample.pause_end,(unsigned long long)sample.while_paused,
        (unsigned long long)sample.peak,(unsigned long long)sample.blocked);
    std::fflush(stdout);
    previous=fault;
  }
  assert(!supervisor.issue() && supervisor.available()==0);
  std::filesystem::remove_all(root);
}
using Issuer=GenerationIssuerV1;
using Open=Issuer::Open;
using Path=std::filesystem::path;

void killed(pid_t pid) {
  int status{};
  assert(pid>0 && ::waitpid(pid,&status,0)==pid && WIFSIGNALED(status) && WTERMSIG(status)==SIGKILL);
}
template<class F> void interrupt_manager(F fn) {
  const auto pid=::fork();
  assert(pid>=0);
  if (!pid) {
    ::alarm(10);
    fn();
    ::kill(::getpid(),SIGKILL);
    ::_exit(2);
  }
  killed(pid);
}

std::vector<Fact> observed(Window w) {
  std::vector<Fact> rows;
  for (Word i=0;i<w.count;++i) {
    const auto k=w.base+i;
    const ems::RoutePlanV1 plan{86+k,100+k,1,10,902+k,1,802+k,7,99,1,i+1,buy,100,31};
    rows.push_back({2*i+1,Kind::Submit,plan,i+1,0,301+k,0,0,1});
    rows.push_back({2*i+2,Kind::Fill,plan,i+1,i+2,1000000+k,k+1,0,1,99});
  }
  return rows;
}

// A real OS file-size ceiling in this child only. No change to the host
// or the peer processes. Check that no undurable record is acknowledged.
void quota(const Path& file,const MemoryScopeV1& scope,bool limited=true) {
  const auto pid=::fork();
  assert(pid>=0);
  if (!pid) {
    ::alarm(10);
    assert(::signal(SIGXFSZ,SIG_IGN)!=SIG_ERR);
    test::MemoryFixture f;
    f.strategy.lots=1;
    InMemoryExecutionV1 owner(f.scope,64,f.stream,31,f.initial,f.orders,f.slots,64,
        f.strategy,f.reference,MemoryProtectionV1{20241128,0,0,5});
    SimulatedCounterV1 empty(scope,64,1,1);
    assert(empty.fence_and_close({0,0,1,0,{1,10,7,99,20241128,31,90,7,42}}));
    assert(owner.start_empty(empty,99)==MemoryRecoveryV1::Ready);
    Fact item{};
    assert(owner.try_route(f.quote(1),105,item)==Status::HandedOff);
    std::thread writer([&] {
      MemorySidecarV1 log(file,scope,Mode::CreateNew);
      assert(log.healthy());
      const auto bytes=std::filesystem::file_size(file);
      if (!limited) {
        assert(log.consume_one(owner)==MemorySidecarStepV1::Stored);
        assert(std::filesystem::file_size(file)>bytes && owner.delivered()==1);
        return;
      }
      rlimit cap{bytes,bytes};
      assert(bytes && ::setrlimit(RLIMIT_FSIZE,&cap)==0);
      rlimit effective{};
      assert(::getrlimit(RLIMIT_FSIZE,&effective)==0 && effective.rlim_max==bytes);
      assert(log.consume_one(owner)==MemorySidecarStepV1::Failed);
      assert(std::filesystem::file_size(file)==bytes);
    });
    writer.join();
    assert(limited ? owner.sidecar_failed() : owner.sidecar_stopped());
    for (Word i=2;i<=64;++i)
      assert(owner.try_route(f.quote(i),104+i,item)==Status::HandedOff);
    assert(!owner.throttled() && owner.delivered()==(limited ? 0 : 1) &&
           owner.pending()==(limited ? 64 : 63));
    ::_exit(0);
  }
  int status{};
  assert(::waitpid(pid,&status,0)==pid && WIFEXITED(status) && !WEXITSTATUS(status));
}

void managers(Word n,bool paced) {
  char dir[]="/tmp/gt-issuer-case-XXXXXX";
  assert(::mkdtemp(dir));
  Path root(dir),log=root/"manager";
  const Supervisor::Policy p{{1,10,7,99,31,90,7,42,20241128,300,20,3,7},
      4*n,4,44*n,10,1,86,100,902,802,301,1000000,100,99};
  interrupt_manager([&] {
    Issuer initial(log,p,Open::Bootstrap,0,1);
    assert(initial.ready() && initial.revision()==1);
  });
  assert(!Issuer(log,p,Open::Bootstrap,0,2).ready());
  assert(!Issuer(root/"missing",p,Open::Takeover,1,2).ready());
  auto wrong=p;
  ++wrong.scope.account_id;
  assert(!Issuer(log,wrong,Open::Takeover,1,3).ready());
  Word revision=1;
  const auto start=Clock::now();
  for (Word g=0;g<n;++g) {
    if (paced) std::this_thread::sleep_until(start+std::chrono::seconds(2*g));
    const auto begin=now();
    const auto file=root/std::to_string(g);
    quota(root/("limited"+std::to_string(g)),p.scope);
    auto scope=p.scope;
    scope.epoch+=g;
    scope.feed_epoch+=g;
    Window expected{scope,4*g,4};
    Issuer stale(log,p,Open::Takeover,revision,4);
    assert(stale.ready());
    interrupt_manager([&] {
      Issuer manager(log,p,Open::Takeover,revision,5);
      assert(manager.ready() && manager.issue()==expected && !manager.issue());
      assert(manager.available()==44*(n-g-1));
      // No return channel to the parent. A lost grant response cannot
      // authorize another allocation.
    });
    assert(!stale.issue() && !stale.ready());
    assert(!Issuer(log,p,Open::Takeover,revision,6).ready());
    ++revision;
    auto rows=observed(expected);
    const bool hold=g%2==0;
    const auto prefix=std::span<const Fact>(rows).first(rows.size()-hold);
    {
      MemorySidecarV1 out(file,scope,Mode::CreateNew);
      for (const auto& r:prefix) assert(out.append(r));
    }
    // Even generations leave one order open. Odd generations retain it
    // across their own completed cut until a late fill is independently seen.
    Cut cut{expected,4*(g+1)-1,44*(n-g-1),1,true,true};
    interrupt_manager([&] {
      Issuer next(log,p,Open::Takeover,revision,7);
      assert(next.ready() && !next.issue() && next.available()==cut.available);
      auto bad=cut;
      bad.reserved=0;
      assert(!next.reconcile(bad,hold,prefix,file));
      assert(!next.reconcile(cut,!hold,prefix,file));
      assert(!next.reconcile(cut,hold,prefix.first(prefix.size()-1),file));
      assert(next.reconcile(cut,hold,prefix,file));
      assert(!next.reconcile(cut,hold,prefix,file));
    });
    ++revision;
    Issuer restored(log,p,Open::Takeover,revision,8);
    assert(restored.ready() && restored.position()==cut.position && restored.reserved()==1 &&
           restored.available()==cut.available);
    if (!hold) {
      auto old=expected;
      --old.scope.epoch;
      --old.scope.feed_epoch;
      old.base-=4;
      auto late=observed(old);
      const auto original=root/std::to_string(g-1);
      Cut done{old,4*(g+1),cut.available,0,true,true};
      assert(!restored.close_working(done,late,original));
      {
        MemorySidecarV1 out(original,old.scope,Mode::RecoverExisting);
        assert(out.append(late.back()));
      }
      assert(!restored.close_working(done,late,file));
      interrupt_manager([&] {
        Issuer closer(log,p,Open::Takeover,revision,9);
        assert(closer.close_working(done,late,original));
      });
      ++revision;
      Issuer final(log,p,Open::Takeover,revision,10);
      assert(final.ready() && !final.close_working(done,late,original));
      assert(final.position()==4*(g+1) && final.reserved()==0 && final.available()==cut.available);
      if (g+1==n) assert(!final.issue());
    }
    std::printf("round=%llu begin=%llu end=%llu revision=%llu\n",
      (unsigned long long)g,(unsigned long long)begin,(unsigned long long)now(),
      (unsigned long long)revision);
    std::fflush(stdout);
  }
  std::filesystem::remove_all(dir);
}
// Unlike the scripted working-order cuts, submit the actual issued allocation
// through the memory owner and gateway before the next manager reconciles it.
void delivered_windows() {
  char directory[]="/tmp/gt-issued-XXXXXX";
  assert(::mkdtemp(directory));
  const Path root(directory),log=root/"issuer";
  const Supervisor::Policy policy{{1,10,7,99,31,90,7,42,20241128,300,20,3,7},
      192,64,2112,10,1,86,100,902,802,301,1000000,100,99};
  for (Word g=0;g<3;++g) {
    int grants[2];
    assert(::pipe(grants)==0);
    interrupt_manager([&] {
      Issuer initial(log,policy,g ? Open::Takeover : Open::Bootstrap,g ? 1+2*g : 0,1);
      auto w=initial.issue();
      assert(w && w->base==64*g);
      transfer(grants[1],&*w,sizeof(Window),true);
    });
    ::close(grants[1]);
    Window grant{};
    transfer(grants[0],&grant,sizeof grant,false);
    ::close(grants[0]);
    int channel[2];
    assert(::pipe(channel)==0);
    const Path path=root/std::to_string(g);
    const auto pid=::fork();
    assert(pid>=0);
    if (!pid) {
      ::close(channel[0]);
      trade(grant,channel[1],path,false);
    }
    ::close(channel[1]);
    Sample sample;
    transfer(channel[0],&sample,sizeof sample,false);
    std::vector<Fact> rows(128);
    transfer(channel[0],rows.data(),rows.size()*sizeof(Fact),false);
    ::close(channel[0]);
    assert(::kill(pid,SIGKILL)==0);
    killed(pid);
    for (Word i=0;i<rows.size();++i) rows[i].delivery_sequence=i+1;
    assert(sample.position==64 && !sample.held && rows==observed(grant));
    interrupt_manager([&] {
      Issuer recovering(log,policy,Open::Takeover,2+2*g,2);
      assert(recovering.ready() && !recovering.issue());
      Cut cut{grant,64*(g+1),704*(2-g),0,true,true};
      assert(!recovering.reconcile(cut,false,rows,path));
      {
        MemorySidecarV1 partial(path,grant.scope,Mode::RecoverExisting);
        const auto prior=partial.facts();
        assert(prior.size()==126 && std::equal(prior.begin(),prior.end(),rows.begin()));
        assert(partial.append(rows[126]));
      }
    });
    Issuer recovered(log,policy,Open::Takeover,2+2*g,3);
    assert(recovered.ready() && !recovered.issue());
    {
      MemorySidecarV1 partial(path,grant.scope,Mode::RecoverExisting);
      assert(partial.facts().size()==127 && partial.append(rows.back()));
    }
    Cut cut{grant,64*(g+1),704*(2-g),0,true,true};
    assert(recovered.reconcile(cut,false,rows,path));
    assert(recovered.position()==cut.position && recovered.available()==cut.available);
  }
  Issuer done(log,policy,Open::Takeover,7,4);
  assert(done.ready() && !done.issue() && done.position()==192 && done.available()==0);
  // This disposable log ends in a torn frame. No retry may initialize it.
  std::filesystem::resize_file(log,std::filesystem::file_size(log)-1);
  const auto damaged=std::filesystem::file_size(log);
  assert(!Issuer(log,policy,Open::Takeover,7,5).ready());
  assert(std::filesystem::file_size(log)==damaged);
  std::filesystem::remove_all(root);
}
// The ninth working order cannot force the live table to grow. Closing a
// non-head entry restores exactly one free slot, without refunding its cost.
void working_limit() {
  char directory[]="/tmp/gt-issuer-limit-XXXXXX";
  assert(::mkdtemp(directory));
  const Path root(directory),log=root/"issuer";
  const Supervisor::Policy policy{{1,10,7,99,31,90,7,42,20241128,300,20,3,7},
      9,1,99,10,1,86,100,902,802,301,1000000,100,99};
  quota(root/"uncapped",policy.scope,false);
  Issuer issuer(log,policy,Open::Bootstrap,0,7);
  std::vector<Window> windows;
  for (Word i=0;i<Issuer::max_working;++i) {
    const auto w=issuer.issue();
    assert(w);
    windows.push_back(*w);
    auto rows=observed(*w);
    rows.pop_back();
    const auto file=root/std::to_string(i);
    {
      MemorySidecarV1 out(file,w->scope,Mode::CreateNew);
      assert(out.append(rows.front()));
    }
    assert(issuer.reconcile({*w,0,99-11*(i+1),i+1,true,true},true,rows,file));
  }
  const auto revision=issuer.revision();
  const auto earlier_size=std::filesystem::file_size(log);
  Issuer next(log,policy,Open::Takeover,revision,8);
  assert(next.ready() && next.available()==11 && next.reserved()==8 && !next.issue());
  const auto& w=windows[4];
  auto rows=observed(w);
  {
    MemorySidecarV1 out(root/"4",w.scope,Mode::RecoverExisting);
    assert(out.append(rows.back()));
  }
  assert(next.close_working({w,1,11,7,true,true},rows,root/"4"));
  const auto last=next.issue();
  assert(last && last->base==8 && !next.available());
  Issuer recovered(log,policy,Open::Takeover,revision+2,9);
  assert(recovered.ready() && !recovered.issue() && recovered.reserved()==7 &&
         recovered.position()==1 && recovered.available()==0);
  // Even a correctly framed older local prefix conflicts with a surviving
  // independent revision. The log is disposable and never used for trading.
  std::filesystem::resize_file(log,earlier_size);
  assert(!Issuer(log,policy,Open::Takeover,revision+2,10).ready());
  std::filesystem::remove_all(root);
}
// Keep original order identity and a working order across two rotations.
// No timing gate in the correctness suite.
void rotate(Word count,bool measure) {
  char directory[]="/tmp/gt-cutover-XXXXXX";
  assert(::mkdtemp(directory));
  const Path root(directory),log=root/"issuer";
  const Supervisor::Policy policy{{1,10,7,99,31,90,7,42,20241128,300,20,3,7},
      count+2,1,11*(count+2),10,1,86,100,902,802,301,1000000,100,99};
  Issuer active(log,policy,Open::Bootstrap,0,1);
  Window first{};
  const auto book=[&](Issuer& owner,Word i) {
    auto w=owner.issue();
    assert(w && w->base==i && !owner.checkpoint());
    const auto file=root/std::to_string(i);
    auto rows=observed(*w);
    if (!i) {
      first=*w;
      rows.pop_back();
    }
    {
      MemorySidecarV1 store(file,w->scope,Mode::CreateNew);
      for (const auto& row:rows) assert(store.append(row));
    }
    assert(owner.reconcile({*w,i,11*(count+1-i),1,true,true},!i,rows,file));
  };
  for (Word i=0;i<count;++i) book(active,i);
  const auto cp=active.checkpoint();
  assert(cp && cp->working==std::vector<Word>{0} && cp->position==count-1);
  assert(!Issuer(log,policy,Open::Continue,0,2,&*cp).ready());
  auto bad=*cp;
  ++bad.available;
  assert(!active.retire(bad));
  auto sample=[&](const Issuer::Checkpoint* anchor,Word revision) {
    std::vector<Word> times;
    for (int i=0;i<9;++i) {
      const auto begin=now();
      Issuer restored(log,policy,Open::Takeover,revision,11+i,anchor);
      const auto end=now();
      assert(restored.ready() && restored.position()==count-1 && restored.reserved()==1 &&
             restored.available()==22 && restored.revision()==revision);
      times.push_back(end-begin);
    }
    std::sort(times.begin(),times.end());
    return times[4];
  };
  const auto before=measure ? sample(nullptr,cp->previous_revision) : 0;
  const auto start=now();
  interrupt_manager([&] {
    Issuer closing(log,policy,Open::Takeover,cp->previous_revision,3);
    assert(closing.retire(*cp) && !closing.issue());
  });
  assert(!active.issue());
  assert(!Issuer(log,policy,Open::Takeover,cp->previous_revision+1,4).ready());
  bad=*cp;
  bad.working.front()=1;
  assert(!Issuer(log,policy,Open::Continue,0,5,&bad).ready());
  interrupt_manager([&] {
    Issuer next(log,policy,Open::Continue,0,6,&*cp);
    assert(next.ready() && next.revision()==1);
  });
  const auto rotated=now();
  assert(!Issuer(log,policy,Open::Continue,0,7,&*cp).ready());
  assert(!Issuer(log,policy,Open::Takeover,1,8,&bad).ready());
  const auto after=measure ? sample(&*cp,1) : 0;
  if (measure) std::printf("windows=%llu old_ns=%llu new_ns=%llu rotation_ns=%llu old_bytes=%llu new_bytes=%llu\n",
      (unsigned long long)count,(unsigned long long)before,(unsigned long long)after,
      (unsigned long long)(rotated-start),(unsigned long long)std::filesystem::file_size(log),
      (unsigned long long)std::filesystem::file_size(root/"issuer.segment.1"));
  Issuer next(log,policy,Open::Takeover,1,20,&*cp);
  book(next,count);
  const auto cp2=next.checkpoint();
  assert(cp2 && cp2->segment==2 && cp2->position==count && next.retire(*cp2));
  Issuer last(log,policy,Open::Continue,0,21,&*cp2);
  assert(last.ready() && last.reserved()==1);
  book(last,count+1);
  const auto late=observed(first);
  {
    MemorySidecarV1 archive(root/"0",first.scope,Mode::RecoverExisting);
    assert(archive.append(late.back()));
  }
  const Cut done{first,count+2,0,0,true,true};
  assert(last.close_working(done,late,root/"0"));
  Issuer end(log,policy,Open::Takeover,last.revision(),22,&*cp2);
  assert(end.ready() && end.position()==count+2 && !end.available() && !end.reserved());
  assert(!end.issue() && !end.close_working(done,late,root/"0"));
  std::filesystem::remove_all(root);
}
constexpr Word soak_offset(Word index) {
  constexpr Word period=4320000000000ULL,step=250000,burst=5000*step;
  const auto slot=index%10000;
  return index/10000*period+(slot<5000 ? slot*step :
      burst+(slot-5000)*((period-burst)/5000));
}
static_assert(soak_offset(5000)==1250000000 && soak_offset(10000)==4320000000000ULL &&
              soak_offset(199999)<86400000000000ULL && soak_offset(200000)==86400000000000ULL);

void trading_day(SystemConfigV1 config,Word n,Word interval,bool overflow=false,bool soak=false) {
  const Word capacity=config.daily_order_slots,daily=capacity;
  assert(n<=capacity && (!overflow || n==daily));
  char ordinary[]="/tmp/gt-daily-XXXXXX",isolated[]="./gt-daily-XXXXXX";
  char* tmp=soak ? isolated : ordinary;
  assert(::mkdtemp(tmp));
  const Path root(tmp),log=root/"issuer";
  const auto p=Issuer::daily_policy({{1,10,7,99,31,90,7,42,20241128,300,20,3,7},
      2*daily,0,22*daily,10,1,86,100,902,802,301,3000000,100,99},config);
  constexpr auto source=Issuer::Evidence::TradingDay;
  auto limited=p;
  limited.cash=55;
  const auto funded=std::min<Word>(5,daily);
  Issuer small(root/"limited",limited,Open::Bootstrap,0,1,nullptr,source);
  const auto allowance=small.issue();
  assert(allowance && allowance->count==funded && small.available()==55-11*funded);
  Issuer again(root/"limited",limited,Open::Takeover,2,2,nullptr,source);
  assert(again.outstanding()==allowance && !again.issue() && again.available()==55-11*funded);
  Issuer manager(log,p,Open::Bootstrap,0,1,nullptr,source);
  assert(manager.ready() && !manager.overflow());
  test::MemoryFixture f;
  f.strategy.lots=1;
  f.strategy.max_sequence=capacity+1;
  const auto cold=now();
  auto prepared=manager.prepare_day(f.initial,f.reference,capacity+1,10,5);
  assert(prepared && !manager.issue());
  const auto grant=manager.outstanding();
  assert(grant && grant->count==daily && !grant->base && manager.available()==11*daily);
  const auto scope=grant->scope;
  auto changed=p;
  changed.slots=capacity==1 ? 2 : capacity-1;
  assert(!Issuer(log,changed,Open::Takeover,2,2,nullptr,source).ready());
  // Restart after the full allocation, with no sidecar or local archive.
  Issuer recovered(log,p,Open::Takeover,2,2,nullptr,source);
  assert(recovered.ready() && recovered.outstanding()==grant && !recovered.issue() &&
         !recovered.overflow() && !recovered.checkpoint() && !recovered.day_end());
  const CounterQueryScopeV1 account{1,10,7,99,20241128,31,90,7,42};
  SimulatedCounterV1 empty(scope,capacity,1,1);
  auto counter=std::make_unique<SimulatedCounterV1>(scope,capacity,capacity,capacity*5);
  auto& venue=*counter;
  assert(empty.fence_and_close({0,0,1,0,account}));
  const auto drive=[&](InMemoryExecutionV1& owner) {
    assert(owner.start_empty(empty,99)==MemoryRecoveryV1::Ready);
    auto permit=owner.bind_gateway(venue);
    assert(permit && owner.remaining_order_slots()==capacity && owner.storage_capacity()>=5*capacity);
    Fact order{},reply{};
    std::binary_semaphore sent{0},done{0},ready{0};
    std::thread receiver([&] {
      assert(venue.bind_receiver(permit));
      ready.release();
      for (Word i=1;i<=n;++i) {
        sent.acquire();
        Fact item{};
        assert(venue.try_receive(105+i,item)==SimulatedCounterV1::Receive::Accepted && item==order);
        reply=i==n ? Fact{0,Kind::Accepted,item.plan,i,i+1,p.first_fill+p.limit+i-1}
                   : Fact{0,Kind::Fill,item.plan,i,i+1,p.first_fill+i-1,i,0,1,99};
        assert(venue.record(scope,reply));
        done.release();
      }
    });
    std::vector<Word> latencies(n);
    ready.acquire();
    const auto start=now();
    Word end=start,service_peak=0;
    for (Word i=1;i<=n;++i) {
      const auto due=start+(soak ? soak_offset(i-1) : (i-1)*interval);
      if (interval && now()<due)
        std::this_thread::sleep_until(Clock::time_point(std::chrono::nanoseconds(due)));
      const auto arrived=now();
      assert(owner.try_route(f.quote(i),104+i,order)==Status::HandedOff);
      sent.release();
      done.acquire();
      assert(owner.try_report(scope,reply)==Status::ReportApplied);
      end=now();
      latencies[i-1]=end-(interval ? due : arrived);
      service_peak=std::max(service_peak,end-arrived);
      if (soak && i%5000==0) {
        assert(owner.pending()==2*i && !owner.delivered() && !owner.throttled());
        std::fprintf(stderr,"completed=%llu pending=%llu\n",
            (unsigned long long)i,(unsigned long long)owner.pending());
      }
    }
    receiver.join();
    if (soak) {
      std::this_thread::sleep_until(Clock::time_point(std::chrono::nanoseconds(start+soak_offset(n))));
      assert(now()-start>=soak_offset(n));
    }
    assert(owner.remaining_order_slots()==capacity-n && owner.pending()==2*n &&
           !owner.delivered() && !owner.throttled() && owner.reserved_lots()==Word(n>0));
    if (capacity==n) {
      Fact extra{};
      assert(owner.try_route(f.quote(n+1),105+n,extra)==Status::SlotsExhausted);
    }
    assert(owner.retire_gateway());
    if (n) {
      std::ranges::sort(latencies);
      rusage usage{};
      assert(!::getrusage(RUSAGE_SELF,&usage));
      std::printf("capacity=%llu count=%llu cold_ns=%llu input_ns=%llu p99_ns=%llu max_ns=%llu service_max_ns=%llu maxrss=%ld\n",
          (unsigned long long)capacity,(unsigned long long)n,(unsigned long long)(start-cold),
          (unsigned long long)(end-start),(unsigned long long)latencies[n*99/100],
          (unsigned long long)latencies.back(),(unsigned long long)service_peak,usage.ru_maxrss);
    }
  };
  drive(*prepared);
  const Word hold=Word(n>0);
  Cut cut{{scope,0,n},n-hold,p.cash-11*n,hold,true,true};
  assert(!recovered.finish_day(cut,hold,venue));
  std::vector<CounterOrderQueryV1> query;
  query.reserve(n);
  for (Word i=0;i<n;++i) {
    const bool pending=i+1==n;
    query.push_back({902+i,buy,100,1,Word(!pending),Word(pending),
        pending ? CounterOrderStatusV1::Working : CounterOrderStatusV1::Filled});
  }
  assert(venue.fence_and_close({n,2*n,n+1,static_cast<std::int64_t>(n-hold),account},query));
  auto wrong=cut;
  ++wrong.available;
  assert(!recovered.finish_day(wrong,hold,venue));
  assert(!recovered.finish_day(cut,!hold,venue));
  if (n<daily) assert(!recovered.reconcile(cut,hold,venue));
  if (overflow) {
    assert(recovered.reconcile(cut,true,venue) && !recovered.issue());
    // Release the retired owner before allocating a second full day.
    prepared.reset();
    counter.reset();
    assert(!recovered.prepare_day(f.initial,f.reference,daily+1,10,5));
    auto successor=recovered.prepare_day(f.initial,f.reference,daily+1,10,5,true);
    assert(successor);
    auto next=recovered.outstanding();
    assert(next && next->base==daily && next->scope.epoch==scope.epoch+1 && !recovered.overflow());
    Issuer after(log,p,Open::Takeover,4,3,nullptr,source);
    assert(after.ready() && after.outstanding()==next && !after.issue() && !after.overflow() &&
           after.reserved()==1 && !after.available());
    auto new_account=account;
    ++new_account.epoch;
    const auto fresh=next->scope;
    SimulatedCounterV1 zero(fresh,daily,1,1),excess(fresh,daily,daily,5*daily);
    assert(zero.fence_and_close({0,0,1,0,new_account}));
    assert(successor->start_empty(zero,99)==MemoryRecoveryV1::Ready);
    auto permit=successor->bind_gateway(excess);
    assert(permit);
    f.strategy.source.epoch=fresh.feed_epoch;
    Fact request{},fill{};
    std::binary_semaphore offered{0},ready{0};
    std::thread receiver([&] {
      assert(excess.bind_receiver(permit));
      ready.release();
      offered.acquire();
      Fact actual{};
      assert(excess.try_receive(106,actual)==SimulatedCounterV1::Receive::Accepted &&
             actual==request && actual.plan.order_id==p.first_order+daily);
      fill={0,Kind::Fill,actual.plan,1,2,p.first_fill+daily,daily+1,0,1,99};
      assert(excess.record(fresh,fill));
    });
    ready.acquire();
    assert(successor->try_route(f.quote(1),105,request)==Status::HandedOff);
    offered.release();
    receiver.join();
    assert(successor->try_report(fresh,fill)==Status::ReportApplied && successor->retire_gateway());
    const CounterOrderQueryV1 filled{902+daily,buy,100,1,1,0,CounterOrderStatusV1::Filled};
    assert(excess.fence_and_close({1,2,2,1,new_account},std::span{&filled,1}));
    const Cut end{{fresh,daily,1},daily,cut.available-11,1,true,true};
    assert(after.finish_day(end,false,excess));
    const auto summary=after.day_end();
    assert(summary && summary->working.size()==1 && summary->working.front()==cut.window &&
           summary->position==daily && summary->available==end.available);
  } else {
    assert(recovered.finish_day(cut,hold,venue) && !recovered.finish_day(cut,hold,venue));
    const auto summary=recovered.day_end();
    assert(summary && summary->available==cut.available && summary->position==cut.position &&
           summary->working.size()==hold && (!hold || summary->working.front()==cut.window));
    Issuer after(log,p,Open::Takeover,3,3,nullptr,source);
    assert(after.ready() && after.day_end()==summary && !after.issue() &&
           !after.overflow() && !after.checkpoint() && !after.outstanding());
    assert(!Issuer(log,p,Open::Takeover,3,4,nullptr,Issuer::Evidence::FencedCounter).ready());
    if (n && n<=64) {
      SimulatedCounterV1 late(scope,capacity,capacity,5*capacity);
      for (auto fact:venue.facts()) assert(late.record(scope,fact));
      assert(late.record(scope,{0,Kind::Fill,venue.facts().back().plan,n,n+2,p.first_fill+n-1,n,0,1,99}));
      query.back()={901+n,buy,100,1,1,0,CounterOrderStatusV1::Filled};
      assert(late.fence_and_close({n,2*n+1,n+2,static_cast<std::int64_t>(n),account},query));
      const Cut final{cut.window,n,cut.available,0,true,true};
      assert(after.close_working(final,late) && !after.close_working(final,late));
      Issuer settled(log,p,Open::Takeover,4,5,nullptr,source);
      auto result=settled.day_end();
      assert(result && result->working.empty() && result->position==n &&
             result->available==cut.available && !settled.issue() && !settled.overflow());
    }
  }
  std::filesystem::remove_all(root);
}
}
int main(int argc,char** argv) {
  if (argc!=1) {
    if (argc!=3 || std::string_view(argv[1])!="--daily-soak") return 2;
    const auto config=SystemConfigV1::load(argv[2]);
    if (!config || config->daily_order_slots<200000) return 2;
    ::alarm(87000);
    trading_day(*config,200000,250000,false,true);
    return 0;
  }
  ::alarm(90);
  Supervisor::Policy p{{1,10,7,99,31,90,7,42,20241128,300,20,3,7},
      40,8,88,10,1,86,100,902,802,301,1000000,100,99};
  assert(Supervisor(p).issue());
  for (int i=0;i<8;++i) {
    auto bad=p;
    if (i==0) bad.cash=87;
    if (i==1) bad.limit=7;
    if (i==2) bad.first_order=UINT64_MAX-6;
    if (i==3) bad.margin=UINT64_MAX;
    if (i==4) bad.scope.epoch=UINT64_MAX;
    if (i==5) bad.scope.feed_epoch=UINT64_MAX;
    if (i==6) bad.scope.trading_day=20241131;
    if (i==7) bad.slots=0;
    assert(!Supervisor(bad).issue());
  }
  run(8,5,false,true);
  managers(4,false);
  delivered_windows();
  working_limit();
  rotate(4,false);
  trading_day({64},0,0);
  trading_day({64},37,0);
  trading_day({64},64,0);
  trading_day({64},64,0,true);
  trading_day({1},1,0,true);
}
