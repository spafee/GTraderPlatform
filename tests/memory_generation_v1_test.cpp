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
#include <condition_variable>
#include <mutex>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <semaphore>
#include <thread>
#include <string_view>
#include <sys/wait.h>
#include <unistd.h>

#ifdef __APPLE__
#include <pthread/qos.h>
#include <dispatch/dispatch.h>
#include <mach/mach_time.h>
#include <mach/mach.h>
#include <libproc.h>
#endif
#ifdef __linux__
#include <sys/prctl.h>
#include <sched.h>
#include <charconv>
#endif

namespace gtrader::execution_projection {
// Dedicated receiver. It never retires a queue slot or issues an ACK.
// Only synthetic little-endian records are exported by this offline test.
class OfflineMirrorProbeV1 {
public:
  // Offline, no archive prefix. Exercise the same private cold replay
  // used by the sidecar without issuing storage ACKs.
  static MemoryRecoveryV1 restore(InMemoryExecutionV1& owner,SimulatedCounterV1& venue,
                                  std::uint64_t barrier,std::uint64_t sequence) {
    return owner.recover(venue,{},barrier,sequence);
  }
  static void stream(InMemoryExecutionV1& owner,std::size_t count,std::uint64_t& failure) {
#ifdef __linux__
    // The limits lab excludes this CPU from the trading process before
    // exec. Move only the exporter, before it reads its first fact.
    if (const char* raw=std::getenv("GTRADER_TEST_MIRROR_CPU")) {
      unsigned cpu{};
      const std::string_view value(raw);
      const auto parsed=std::from_chars(raw,raw+value.size(),cpu);
      assert(parsed.ec==std::errc{} && parsed.ptr==raw+value.size() && cpu<CPU_SETSIZE);
      cpu_set_t mask{};
      assert(!::sched_getaffinity(0,sizeof(mask),&mask) && !CPU_ISSET(cpu,&mask));
      CPU_ZERO(&mask);
      CPU_SET(cpu,&mask);
      assert(!::sched_setaffinity(0,sizeof(mask),&mask));
      assert(!::sched_getaffinity(0,sizeof(mask),&mask) && CPU_COUNT(&mask)==1 && CPU_ISSET(cpu,&mask));
      std::fprintf(stderr,"mirror_cpu=%u\n",cpu);
    }
#endif
    assert(owner.bind_sidecar());
    emit(owner,count,failure);
  }
  static void replay(InMemoryExecutionV1& owner,std::size_t count,std::uint64_t& failure) {
    stream(owner,count,failure);
    // Same retained slots, no ACK or reopening a retired queue.
    if (!failure) emit(owner,count,failure);
  }
private:
  static void emit(InMemoryExecutionV1& owner,std::size_t count,std::uint64_t& failure) {
    using Clock=std::chrono::steady_clock;
    const auto flags=::fcntl(STDOUT_FILENO,F_GETFL);
    assert(flags>=0 && ::fcntl(STDOUT_FILENO,F_SETFL,flags|O_NONBLOCK)==0);
    std::array<MemoryRouteWordsV1,32> batch{};
    for (std::size_t i=0;i<count;) {
      const auto size=std::min(batch.size(),count-i);
      for (std::size_t j=0;j<size;++j) {
        MemoryRouteFactV1 scratch{};
        const MemoryRouteFactV1* row=nullptr;
        while (!(row=owner.sidecar_front(i+j,scratch)))
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
        assert(row->delivery_sequence==i+j+1);
        batch[j]=memory_route_words_v1(*row);
      }
      const auto bytes=std::as_bytes(std::span(batch).first(size));
      auto deadline=Clock::now()+std::chrono::seconds(2);
      for (std::size_t sent=0;sent<bytes.size();) {
        const auto written=::write(STDOUT_FILENO,bytes.data()+sent,bytes.size()-sent);
        if (written>0) {
          sent+=static_cast<std::size_t>(written);
          deadline=Clock::now()+std::chrono::seconds(2);
        } else if (written<0 && (errno==EINTR || errno==EAGAIN || errno==EWOULDBLOCK) &&
                   Clock::now()<deadline) {
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
        } else {
          failure=std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
          std::fprintf(stderr,"mirror_failed_batch=%zu errno=%d\n",i+1,errno);
          return;
        }
      }
      i+=size;
    }
  }
};
}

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
void large_checkpoint() {
  char directory[]="/tmp/gt-large-cut-XXXXXX";
  assert(::mkdtemp(directory));
  const Path root(directory),log=root/"issuer";
  const Supervisor::Policy policy{{1,10,7,99,31,90,7,42,20241128,300,20,3,7},
      301,1,3311,10,1,86,100,902,802,301,1000000,100,99};
  Issuer issuer(log,policy,Open::Bootstrap,0,1);
  for (Word i=0;i<300;++i) {
    auto w=issuer.issue();
    assert(w);
    auto rows=observed(*w);
    rows.pop_back();
    const auto file=root/std::to_string(i);
    {
      MemorySidecarV1 store(file,w->scope,Mode::CreateNew);
      assert(store.append(rows.front()));
    }
    assert(issuer.reconcile({*w,0,3300-11*i,i+1,true,true},true,rows,file));
  }
  auto cp=issuer.checkpoint();
  assert(cp && cp->working.size()==300);
  std::array<std::uint8_t,32> digest{};
  const std::array<std::uint8_t,1> sample{1};
  if (!gtrader::runtime::plugin_sha256_bytes_v1(sample,digest)) {
    assert(!issuer.retire(*cp) && issuer.ready() && issuer.checkpoint()==cp);
    std::filesystem::remove_all(root);
    return;
  }
  assert(issuer.retire(*cp));
  auto wrong=*cp;
  ++wrong.available;
  assert(!Issuer(log,policy,Open::Continue,0,2,&wrong).ready());
  Issuer next(log,policy,Open::Continue,0,3,&*cp);
  assert(next.ready() && next.reserved()==300);
  Issuer takeover(log,policy,Open::Takeover,next.revision(),4,&*cp);
  assert(takeover.ready() && takeover.reserved()==300 && takeover.issue());
  std::filesystem::remove_all(root);
}
// The seventeenth working order cannot force the live table to grow. Closing a
// non-head entry restores exactly one free slot, without refunding its cost.
void working_limit() {
  char directory[]="/tmp/gt-issuer-limit-XXXXXX";
  assert(::mkdtemp(directory));
  const Path root(directory),log=root/"issuer";
  Supervisor::Policy policy{{1,10,7,99,31,90,7,42,20241128,300,20,3,7},
      17,1,187,10,1,86,100,902,802,301,1000000,100,99};
  policy.working_capacity=16;
  quota(root/"uncapped",policy.scope,false);
  Issuer issuer(log,policy,Open::Bootstrap,0,7);
  std::vector<Window> windows;
  for (Word i=0;i<policy.working_capacity;++i) {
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
    assert(issuer.reconcile({*w,0,187-11*(i+1),i+1,true,true},true,rows,file));
  }
  const auto revision=issuer.revision();
  const auto earlier_size=std::filesystem::file_size(log);
  Issuer next(log,policy,Open::Takeover,revision,8);
  assert(next.ready() && next.available()==11 && next.reserved()==16 && !next.issue());
  const auto& w=windows[4];
  auto rows=observed(w);
  {
    MemorySidecarV1 out(root/"4",w.scope,Mode::RecoverExisting);
    assert(out.append(rows.back()));
  }
  assert(next.close_working({w,1,11,15,true,true},rows,root/"4"));
  const auto last=next.issue();
  assert(last && last->base==16 && !next.available());
  Issuer recovered(log,policy,Open::Takeover,revision+2,9);
  assert(recovered.ready() && !recovered.issue() && recovered.reserved()==15 &&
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
// The writer has no admission channel. Keep the limit tests in its process
// and consume the result only after the last order of the day.
pid_t limited_writer(const Path& file,MemoryScopeV1 scope,Fact first,int& result) {
  int channel[2];
  assert(!::pipe(channel));
  const auto pid=::fork();
  assert(pid>=0);
  if (pid) {
    ::close(channel[1]);
    result=channel[0];
    return pid;
  }
  ::close(channel[0]);
  ::alarm(12);
  assert(::signal(SIGXFSZ,SIG_IGN)!=SIG_ERR);
  assert(::signal(SIGXCPU,SIG_DFL)!=SIG_ERR);
  const auto cap=[](int resource,rlim_t value) {
    rlimit limit{value,value},actual{};
    assert(!::setrlimit(resource,&limit) && !::getrlimit(resource,&actual));
    assert(actual.rlim_cur==value && actual.rlim_max==value);
    rlimit raised{value+1,value+1};
    assert(::setrlimit(resource,&raised)!=0);
  };
  MemorySidecarV1 out(file,scope,Mode::CreateNew);
  assert(out.healthy());
  const auto bytes=std::filesystem::file_size(file);
  cap(RLIMIT_FSIZE,bytes);
  first.delivery_sequence=1;
  assert(!out.append(first) && !out.healthy() && std::filesystem::file_size(file)==bytes);
  cap(RLIMIT_NOFILE,64);
  int fd;
  do {fd=::open("/dev/null",O_RDONLY);} while (fd>=0);
  assert(errno==EMFILE);
  cap(RLIMIT_CPU,1);
  Word message=now();
  transfer(channel[1],&message,sizeof message,true);
  // Simulate a worker that spins after the write error.
  volatile Word spinning=0;
  for (;;) spinning=spinning+1;
}

// Cold experiment, not a gateway permit. Three fixed independent logs guard
// one pre-reserved account window. No missing member is ever re-created.
// Only two NEW effects in this invocation may return a grant. Neither
// uncertain writes nor a majority discovered during replay are a grant.
void witness_failures() {
  using Fence=runtime::SimulatedEpochFenceV1;
  using Mode=runtime::SimulatedFenceOpenV1;
  using Submit=runtime::SimulatedFenceSubmitV1;
  const runtime::SimulatedFenceScopeV1 scope{1,90,7};
  char dir[]="/tmp/gt-witness-XXXXXX";
  assert(::mkdtemp(dir));
  const Path root(dir);
  const std::array<Path,3> paths{root/"one",root/"two",root/"three"};
  for (const auto& path:paths) {
    Fence node(path,scope,Mode::CreateNewStrict);
    assert(node.healthy());
  }
  // The policy and membership are fixed by a surviving coordinator.
  // Competing managers cannot choose different operation IDs for a window.
  const auto vote=[&](Word slot,Word manager,unsigned mask) {
    unsigned fresh=0;
    for (unsigned i=0;i<paths.size();++i) {
      if (!(mask & (1U<<i))) continue;
      Fence node(paths[i],scope,Mode::RecoverExistingStrict);
      const auto cut=node.exact_snapshot();
      if (!cut) continue;
      auto grant=node.compare_and_grant(cut->term,manager);
      auto token=std::get_if<runtime::SimulatedFenceTokenV1>(&grant);
      if (token && node.submit(*token,slot,"account=10 quantity=4000 manager="+
          std::to_string(manager))==Submit::Applied) ++fresh;
    }
    return fresh>=2;
  };
  // Two independent processes contend for the same logical slot. A split
  // vote may strand capacity, but it must never produce two grants.
  for (Word slot=5;slot<21;++slot) {
    int go[2];
    assert(!::pipe(go));
    const auto pid=::fork();
    assert(pid>=0);
    if (!pid) {
      ::close(go[1]);
      Word start{};
      transfer(go[0],&start,sizeof start,false);
      ::_exit(vote(slot,61,7) ? 1 : 0);
    }
    ::close(go[0]);
    transfer(go[1],&slot,sizeof slot,true);
    ::close(go[1]);
    const bool won=vote(slot,62,7);
    int status{};
    assert(::waitpid(pid,&status,0)==pid && WIFEXITED(status));
    assert(WEXITSTATUS(status)+int(won)<=1);
    if (won || WEXITSTATUS(status)) assert(!vote(slot,63,7));
  }
  // With one inaccessible member the original manager dies after commit,
  // before returning any evidence. A different pair must not grant again.
  std::filesystem::rename(paths[2],root/"away");
  interrupt_manager([&] { assert(vote(1,11,7)); });
  std::filesystem::rename(root/"away",paths[2]);
  std::filesystem::rename(paths[0],root/"away");
  assert(!vote(1,12,7));
  std::filesystem::rename(root/"away",paths[0]);
  assert(!vote(1,11,7));
  // A lost minority reservation cannot count as a new vote on retry.
  assert(!vote(2,21,1) && !vote(2,21,3) && !vote(2,22,7));
  // A corrupt member stays unavailable. No solo grants or stale retries.
  std::filesystem::resize_file(paths[1],1);
  assert(!vote(3,31,3) && !vote(3,32,6));
  assert(vote(4,41,7) && !vote(4,41,7) && !vote(4,42,7));
  assert(std::filesystem::file_size(paths[1])==1);
  std::filesystem::remove_all(root);
}

Word thread_cpu() {
  timespec t{};
  assert(!::clock_gettime(CLOCK_THREAD_CPUTIME_ID,&t));
  return Word(t.tv_sec)*1000000000+t.tv_nsec;
}

// Measure an absolute schedule. A late predecessor contributes backlog,
// not additional service time. Defer all trace output until the day ends.
struct Latency {
  Word peak{},sum{},count{};
  void add(Word ns) {
    peak=std::max(peak,ns);
    sum+=ns;
    ++count;
  }
  void show(const char* name) const {
    std::printf("phase=%s count=%llu sum_ns=%llu peak_ns=%llu\n",name,
        (unsigned long long)count,(unsigned long long)sum,(unsigned long long)peak);
  }
};
struct DelayChain {
  Word begin{},end{},late{},boundary{},schedule{},route{},gateway{},apply{};
  Word outgoing{},work{},incoming{},owner_cpu{},receiver_cpu{};
  void show() const {
    std::printf("outgoing_ns=%llu receiver_work_ns=%llu incoming_ns=%llu owner_cpu_ns=%llu receiver_cpu_ns=%llu\n",
        (unsigned long long)outgoing,(unsigned long long)work,(unsigned long long)incoming,
        (unsigned long long)owner_cpu,(unsigned long long)receiver_cpu);
    std::printf("start_tick=%llu end_tick=%llu late_ns=%llu boundary_ns=%llu schedule_ns=%llu route_ns=%llu gateway_ns=%llu apply_ns=%llu\n",
        (unsigned long long)begin,(unsigned long long)end,(unsigned long long)late,
        (unsigned long long)boundary,(unsigned long long)schedule,(unsigned long long)route,
        (unsigned long long)gateway,(unsigned long long)apply);
  }
};
struct DayTrace {
  Latency issue,setup,close,rotate,dispose,schedule,route,receiver,apply,backlog,first;
  void show() const {
    issue.show("grant_restart");
    setup.show("owner_setup");
    close.show("settle");
    rotate.show("rotate");
    dispose.show("destroy");
    schedule.show("schedule");
    route.show("route");
    receiver.show("gateway_roundtrip");
    apply.show("apply");
    backlog.show("prior_lag");
    first.show("first_order");
  }
};

// Single account, no archive writer. One outstanding order survives every
// manager restart and segment rotation until a separate late execution.
void offline_day(Word n,Word generations,Word interval,bool limit_writer=false,bool spin=false) {
  pid_t worker=-1;
  int result=-1;
  char dir[]="/tmp/gt-noarchive-XXXXXX";
  assert(::mkdtemp(dir));
  const Path root(dir),log=root/"issuer";
  const Word total=n*generations;
  const Supervisor::Policy p{{1,10,7,99,31,90,7,42,20241128,300,20,3,7},
      total,n,11*total,10,1,86,100,902,802,301,1000000,100,99};
  constexpr auto source=Issuer::Evidence::FencedCounter;
  Issuer initial(log,p,Open::Bootstrap,0,1,nullptr,source);
  assert(initial.ready() && !Issuer(log,p,Open::Takeover,1,2).ready());
  std::optional<Issuer::Checkpoint> checkpoint;
  const auto anchor=[&]() {return checkpoint ? &*checkpoint : nullptr;};
  std::vector<Word> delay;
  delay.reserve(total);
  std::vector<Fact> held;
  Word revision=1,previous=0,gap=0,inside=0;
  DayTrace trace;
  DelayChain chain{},worst{};
  Word released=0;
  const auto start=now();
  for (Word g=0;g<generations;++g) {
    const auto begin=now();
    if (released) trace.dispose.add(begin-released);
    const Word base=g*n;
    auto scope=p.scope;
    scope.epoch+=g;
    scope.feed_epoch+=g;
    const Window w{scope,base,n};
    Issuer stale(log,p,Open::Takeover,revision,3,anchor(),source);
    assert(stale.ready() && stale.available()==11*(total-base));
    int pipefd[2];
    assert(!::pipe(pipefd));
    interrupt_manager([&] {
      Issuer next(log,p,Open::Takeover,revision,4,anchor(),source);
      auto grant=next.issue();
      assert(grant && *grant==w && !next.issue());
      transfer(pipefd[1],&*grant,sizeof(Window),true);
    });
    ::close(pipefd[1]);
    Window actual{};
    transfer(pipefd[0],&actual,sizeof actual,false);
    ::close(pipefd[0]);
    assert(actual==w && !stale.issue() && !stale.ready());
    Issuer recovered(log,p,Open::Takeover,++revision,5,anchor(),source);
    assert(recovered.ready() && !recovered.issue() && !recovered.checkpoint());
    assert(recovered.available()==11*(total-base-n) && recovered.reserved()==Word(g!=0));
    const auto granted=now();
    trace.issue.add(granted-begin);
    const bool hold=!g;
    const CounterQueryScopeV1 account{1,10,7,99,20241128,31,90,7,scope.epoch};
    SimulatedCounterV1 empty(scope,n,1,1),gateway(scope,n,n,n*5);
    assert(empty.fence_and_close({0,0,1,0,account}));
    test::MemoryFixture f;
    auto owner=window_owner(actual,f);
    assert(owner.start_empty(empty,99)==MemoryRecoveryV1::Ready);
    auto permit=owner.bind_gateway(gateway);
    assert(permit);
    std::binary_semaphore sent{0},received{0};
    Fact order{},report{};
    Word accepted_at{},completed_at{},cpu{};
    std::thread receiver([&] {
      assert(gateway.bind_receiver(permit));
      for (Word i=1;i<=n;++i) {
        sent.acquire();
        accepted_at=now();
        const auto busy=thread_cpu();
        Fact item{};
        assert(gateway.try_receive(105+i,item)==SimulatedCounterV1::Receive::Accepted && item==order);
        report=hold && i==n ? Fact{0,Kind::Accepted,item.plan,i,i+1,999999+total+base+i}
                            : Fact{0,Kind::Fill,item.plan,i,i+1,999999+base+i,base+i,0,1,99};
        assert(gateway.record(scope,report));
        cpu=thread_cpu()-busy;
        completed_at=now();
        received.release();
      }
    });
    trace.setup.add(now()-granted);
    for (Word i=1;i<=n;++i) {
      const auto due=start+(base+i-1)*interval;
      const auto ready=now();
      if (interval && ready<due) std::this_thread::sleep_until(Clock::time_point(std::chrono::nanoseconds(due)));
      const auto wake=now();
      const auto active=thread_cpu();
      assert(owner.try_route(f.quote(i),104+i,order)==Status::HandedOff);
      const auto routed=now();
      sent.release();
      if (spin) {
        // A bounded poll can avoid putting the sender to sleep for a very
        // short response. The receiver still sleeps between offers.
        while (!received.try_acquire()) {
          if (now()-routed>=12000) { received.acquire(); break; }
        }
      } else received.acquire();
      const auto returned=now();
      assert(owner.try_report(scope,report)==Status::ReportApplied);
      const auto end=now();
      assert(wake>=due);
      // Follow an uninterrupted backlog back to its first late wakeup.
      // Account for the gap from the previous completion, including a cut.
      if (previous<=due) chain={base+i};
      const auto last=std::max(due,previous);
      if (ready>last) chain.boundary+=ready-last;
      chain.schedule+=wake-std::max(ready,due);
      chain.route+=routed-wake;
      chain.gateway+=returned-routed;
      chain.outgoing+=accepted_at-routed;
      chain.work+=completed_at-accepted_at;
      chain.incoming+=returned-completed_at;
      chain.owner_cpu+=thread_cpu()-active;
      chain.receiver_cpu+=cpu;
      assert(chain.gateway==chain.outgoing+chain.work+chain.incoming);
      chain.apply+=end-returned;
      chain.end=base+i;
      chain.late=end-due;
      assert(chain.boundary+chain.schedule+chain.route+chain.gateway+chain.apply==
             chain.late+(chain.end-chain.begin)*interval);
      if (chain.late>worst.late) worst=chain;
      if (i==1) trace.first.add(end-due);
      else trace.backlog.add(ready>due ? ready-due : 0);
      trace.schedule.add(wake-std::max(ready,due));
      trace.route.add(routed-wake);
      trace.receiver.add(returned-routed);
      trace.apply.add(end-returned);
      if (i>1) inside=std::max(inside,end-previous);
      else if (previous) gap=std::max(gap,end-previous);
      previous=end;
      delay.push_back(end-due);
    }
    receiver.join();
    assert(owner.retire_gateway() && !owner.delivered() && owner.pending()==2*n &&
           !owner.throttled() && owner.reserved_lots()==Word(hold));
    Cut c{w,base+n-1,11*(total-base-n),1,true,true};
    assert(!recovered.reconcile(c,hold,gateway));
    std::vector<CounterOrderQueryV1> query;
    for (Word i=0;i<n;++i) {
      const bool pending=hold && i+1==n;
      query.push_back({902+base+i,buy,100,1,Word(!pending),Word(pending),
          pending ? CounterOrderStatusV1::Working : CounterOrderStatusV1::Filled});
    }
    assert(gateway.fence_and_close({n,2*n,n+1,static_cast<std::int64_t>(n-hold),account},query));
    if (hold) {
      held.assign(gateway.facts().begin(),gateway.facts().end());
      if (limit_writer) worker=limited_writer(root/"capped",scope,held.front(),result);
    }
    auto bad=c;
    bad.isolated=false;
    assert(!recovered.reconcile(bad,hold,gateway));
    assert(!recovered.reconcile(c,!hold,gateway));
    assert(!recovered.reconcile(c,hold,{},root/"absent"));
    assert(recovered.reconcile(c,hold,gateway) && !gateway.claim_recovery());
    assert(!recovered.reconcile(c,hold,gateway) && recovered.reserved()==1);
    ++revision;
    const auto sealed=now();
    trace.close.add(sealed-previous);
    if ((g+1)%5==0) {
      auto next=recovered.checkpoint();
      assert(next && next->working==std::vector<Word>{0} && recovered.retire(*next));
      checkpoint=next;
      Issuer rotated(log,p,Open::Continue,0,6,anchor(),source);
      assert(rotated.ready() && rotated.reserved()==1);
      revision=1;
      trace.rotate.add(now()-sealed);
    }
    released=now();
  }
  Issuer end(log,p,Open::Takeover,revision,7,anchor(),source);
  assert(end.ready() && !end.issue() && end.position()==total-1 && end.reserved()==1);
  const Cut done{{p.scope,0,n},total,0,0,true,true};
  // The independently retained original query is required for late fills.
  // No current window can silently become its replacement.
  const auto last=held.back();
  held.push_back({0,Kind::Fill,last.plan,n,n+2,999999+n,n,0,1,99});
  std::vector<CounterOrderQueryV1> filled;
  for (Word i=0;i<n;++i) filled.push_back({902+i,buy,100,1,1,0,CounterOrderStatusV1::Filled});
  for (int fault=0;fault<4;++fault) {
    SimulatedCounterV1 late(p.scope,n,n,5*n);
    for (auto fact:held) {
      if (!fault && fact.kind==Kind::Accepted) ++fact.event_id;
      assert(late.record(p.scope,fact));
    }
    assert(late.fence_and_close({n,2*n+1,n+2,static_cast<std::int64_t>(n),
        {1,10,7,99,20241128,31,90,7,42}},filled));
    if (fault==1) assert(late.claim_recovery());
    if (fault==2) {
      auto disputed=filled;
      ++disputed.back().lots;
      assert(!late.fence_and_close({n,2*n+1,n+2,static_cast<std::int64_t>(n),
          {1,10,7,99,20241128,31,90,7,42}},disputed));
    }
    assert(end.close_working(done,late)==(fault==3) && !end.close_working(done,late));
    if (fault!=3) assert(end.reserved()==1 && end.revision()==revision);
  }
  Issuer final(log,p,Open::Takeover,revision+1,8,anchor(),source);
  assert(final.ready() && !final.issue() && final.position()==total && !final.available() &&
         !final.reserved() && !std::filesystem::exists(root/"absent"));
  if (limit_writer) {
    Word hit{};
    transfer(result,&hit,sizeof hit,false);
    ::close(result);
    int status{};
    assert(::waitpid(worker,&status,0)==worker && WIFSIGNALED(status));
    std::printf("writer_signal=%d limit_at_ns=%llu last_order_ns=%llu\n",
        WTERMSIG(status),(unsigned long long)(hit-start),(unsigned long long)(previous-start));
    assert(WTERMSIG(status)==SIGXCPU || WTERMSIG(status)==SIGKILL);
    assert(hit<previous);
  }
  trace.show();
  worst.show();
  std::ranges::sort(delay);
  std::printf("orders=%llu generations=%llu elapsed_ns=%llu handoff_gap_ns=%llu inside_gap_ns=%llu p99_delay_ns=%llu max_delay_ns=%llu\n",
      (unsigned long long)total,(unsigned long long)generations,(unsigned long long)(previous-start),
      (unsigned long long)gap,(unsigned long long)inside,
      (unsigned long long)delay[total*99/100],(unsigned long long)delay.back());
  std::filesystem::remove_all(root);
}
void configuration() {
  char tmp[]="/tmp/gt-config-XXXXXX";
  assert(::mkdtemp(tmp));
  const Path file=Path(tmp)/"system.conf";
  assert(!SystemConfigV1::load(file));
  const auto parse=[&](const char* value) {
    std::ofstream(file)<<value;
    return SystemConfigV1::load(file);
  };
  assert(parse("# defaults")->daily_order_slots==500000);
  assert(parse(" daily_order_slots = 750000 # custom\r\n")->daily_order_slots==750000);
  assert(parse("daily_order_slots=1")->daily_order_slots==1);
  assert(parse("daily_order_slots=1000001")->daily_order_slots==1000001);
  for (auto text:{"daily_order_slots=0","daily_order_slots=-1","daily_order_slots=18446744073709551615",
                  "daily_order_slots=18446744073709551616","daily_order_slots=42x","daily_order_slots=",
                  "daily_order_slots=1\ndaily_order_slots=2","daily_order_slot=10"})
    assert(!parse(text));
  std::filesystem::remove_all(tmp);
}

// Physical capacity and the observed prefix length are independent.
enum class Run { Normal,Mirror,Soak,MixedSoak,MixedPreview,MixedInteractive,Trace,Adaptive,Inject,Interactive,Sequence,MinimalSequence,Dispatch,MinimalDispatch,Deadline,Host,Feed,Early,FeedMirror,ReplayMirror,Stall,Drain,Mixed,CancelRetry,Sleep32,Sleep32Mirror,Sleep32Overload,Poll32,ReceiverPoll32,Overload,Poll32Overload,MixedMirror,Sealed,SealedMirror };
constexpr bool mixed_persistence(Run run) {
  return run==Run::MixedSoak || run==Run::MixedPreview || run==Run::MixedInteractive;
}
// One producer, one consumer, one outstanding request. A sequence cannot
// be recycled while the preceding reply is still in use.
struct alignas(64) Completion {
  std::atomic<Word> value{};
  void publish(Word i) {
    value.store(i,std::memory_order_release);
    value.notify_one();
  }
  void await(Word i) {
    value.wait(i-1,std::memory_order_acquire);
    assert(value.load(std::memory_order_relaxed)==i);
  }
};
void select_latency_class(Run run) {
#ifdef __APPLE__
  if (run==Run::Interactive || run==Run::MixedInteractive)
    assert(::pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED,0)==0);
#else
  (void)run;
#endif
}
#ifdef __APPLE__
// Diagnostic only. Bracket service with process counters, never infer IRQ
// execution time from a task wakeup count. No allocations in the loop.
struct HostSample {
  using Values=std::array<Word,8>;
  static Values read() {
    rusage_info_v2 info{};
    rusage usage{};
    assert(!proc_pid_rusage(getpid(),RUSAGE_INFO_V2,reinterpret_cast<rusage_info_t*>(&info)));
    assert(!getrusage(RUSAGE_SELF,&usage));
    static const auto host=mach_host_self();
    vm_statistics64_data_t vm{};
    mach_msg_type_number_t size=HOST_VM_INFO64_COUNT;
    assert(host_statistics64(host,HOST_VM_INFO64,reinterpret_cast<host_info64_t>(&vm),
                             &size)==KERN_SUCCESS && size==HOST_VM_INFO64_COUNT);
    return {Word(usage.ru_minflt),Word(usage.ru_majflt),info.ri_pageins,info.ri_interrupt_wkups,
            Word(usage.ru_nvcsw),Word(usage.ru_nivcsw),vm.swapins,vm.swapouts};
  }
  struct Group { Word count{}; Values changed{},total{}; };
  std::array<Group,3> groups{};
  void add(const Values& before,Word ns) {
    const auto after=read();
    auto& g=groups[ns>=5000000 ? 2 : ns>=1000000 ? 1 : 0];
    ++g.count;
    for (size_t i=0;i<after.size();++i) {
      assert(after[i]>=before[i]);
      g.changed[i]+=after[i]!=before[i];
      g.total[i]+=after[i]-before[i];
    }
  }
  void show() const {
    for (auto& g:groups) {
      std::fprintf(stderr,"host_samples=%llu",(unsigned long long)g.count);
      constexpr std::array names{"minor","major","pagein","irq_wake","vol","invol","swapin","swapout"};
      for (size_t i=0;i<names.size();++i)
        std::fprintf(stderr," %s=%llu/%llu",names[i],(unsigned long long)g.changed[i],
                     (unsigned long long)g.total[i]);
      std::fputc('\n',stderr);
    }
  }
};
#endif
struct ServiceTrace {
  // Route, wake receiver, process, return to owner, apply report.
  std::array<Word,5> peak{},over_ms{};
  struct Slow { Word begin,end,owner,receiver; };
  std::array<Slow,256> gaps{};
  Word worst{},peak_at{},owner_cpu{},receiver_cpu{},slow{},sample{},owner_sum{},receiver_sum{};
  void add(Word i,Word start,Word sent,Word received,Word done,Word resumed,Word end,
           Word owner,Word receiver) {
    assert(start<=sent && sent<=received && received<=done && done<=resumed && resumed<=end);
    const std::array<Word,5> split{sent-start,received-sent,done-received,resumed-done,end-resumed};
    owner_sum+=owner;
    receiver_sum+=receiver;
    if (end-start>=1000000) {
      if (slow<gaps.size()) gaps[slow]={start,end,owner,receiver};
      ++slow;
      ++over_ms[std::max_element(split.begin(),split.end())-split.begin()];
    }
    if (end-start>worst) {
      worst=end-start;
      sample=i;
      peak_at=start;
      peak=split;
      owner_cpu=owner;
      receiver_cpu=receiver;
    }
  }
  void show() const {
    const auto n=[](Word x){return static_cast<unsigned long long>(x);};
    for (Word i=0;i<std::min<Word>(slow,gaps.size());++i) {
      const auto& g=gaps[i];
      std::fprintf(stderr,"slow_ns=%llu,%llu,%llu,%llu\n",
                   n(g.begin),n(g.end),n(g.owner),n(g.receiver));
    }
    std::fprintf(stderr,"sample=%llu ms_count=%llu owner_cpu_ns=%llu receiver_cpu_ns=%llu "
        "owner_sum=%llu receiver_sum=%llu",n(sample),n(slow),n(owner_cpu),n(receiver_cpu),
        n(owner_sum),n(receiver_sum));
    constexpr std::array names{"route","send","receive","return","apply"};
    for (std::size_t j=0;j<peak.size();++j)
      std::fprintf(stderr," %s_ns=%llu %s_slow=%llu",names[j],n(peak[j]),names[j],n(over_ms[j]));
    std::fputc('\n',stderr);
  }
};
// Each 72-minute period starts with 5,000 peak orders followed by
// 5,000 evenly spaced orders. No compressed wall clock or long idle gap.
constexpr Word soak_offset(Word index) {
  constexpr Word period=4320000000000ULL,step=250000,burst=5000*step;
  const auto slot=index%10000;
  return index/10000*period+(slot<5000 ? slot*step :
      burst+(slot-5000)*((period-burst)/5000));
}
static_assert(soak_offset(5000)==1250000000 && soak_offset(10000)==4320000000000ULL &&
              soak_offset(199999)<86400000000000ULL && soak_offset(200000)==86400000000000ULL);

// Preview preserves 5,000 offers at 4,000/s, then uses a 500 us step
// for the other half-cycle. Neither preview clock can qualify as a soak.
constexpr Word preview_offset(Word index) {
  constexpr Word burst=5000, step=250000;
  const Word slot=index%(2*burst);
  return index/(2*burst)*(3*burst*step)+(slot<=burst ? slot : 2*slot-burst)*step;
}
static_assert(preview_offset(5000)==1250000000 && preview_offset(5001)==1250500000 &&
              preview_offset(10000)==3750000000ULL && preview_offset(200000)==75000000000ULL);

enum class Feedback { Inline, Worker, Dynamic };
// The no-argument suite exercises ordering and accounting under real thread
// interleavings. Only explicit workloads measure freshness against wall time.
enum class QuoteClock { Measured, Scheduled };

// A temporary burst can expand the window. A prolonged feedback gap
// freezes growth. Existing holds are released only by actual reports.
constexpr Word next_window(Word window,Word outstanding,Word oldest_ns) {
  if (!outstanding || oldest_ns>=4000000) return 2;
  return outstanding==window ? std::min<Word>(16,window*2) : window;
}
static_assert(next_window(2,2,1)==4 && next_window(16,16,1)==16 &&
              next_window(16,14,4000000)==2 && next_window(8,0,0)==2);

// Offline comparison with the standard library's atomic wait. Each signal
// has exactly one waiter. Publish under the predicate mutex so a notification
// between observing the sequence and parking cannot be lost.
class PipelineWake {
  std::mutex mutex_;
  std::condition_variable changed_;
public:
  void publish(std::atomic<Word>& sequence) {
    {
      std::lock_guard lock(mutex_);
      sequence.fetch_add(1,std::memory_order_release);
    }
    changed_.notify_one();
  }
  void wait(std::atomic<Word>& sequence,Word seen) {
    std::unique_lock lock(mutex_);
    changed_.wait(lock,[&]{return sequence.load(std::memory_order_acquire)!=seen;});
  }
};

// Same market schedule and single owner for all windows. The receiver
// retains busy reports and first drains commands already in history.
void pipeline_day(InMemoryExecutionV1& owner,SimulatedCounterV1& venue,
    MemoryReceiverPermitV1 permit,const test::MemoryFixture& f,const MemoryScopeV1& scope,
    Word first_fill,Word limit,Word n,Word interval,Word depth,bool stall,Run run,Feedback feedback,
    QuoteClock clock) {
  const bool scheduled=clock==QuoteClock::Scheduled;
  using Counter=SimulatedCounterV1;
  assert(n && depth && interval);
  const auto slots=owner.remaining_order_slots().value();
  struct Input { decltype(f.quote(1)) quote; Word published; };
  std::vector<Input> rows(n);
  std::vector<Fact> commands(n);
  std::vector<Word> late(n),wait(n),handoff(n),complete(n),after_publish(n);
  const bool sealed=run==Run::Sealed || run==Run::SealedMirror;
  const bool daily=mixed_persistence(run);
  const auto offset=[&](Word j) {
    if (run==Run::MixedSoak) return soak_offset(j);
    return daily ? preview_offset(j) : j*interval;
  };
  select_latency_class(run);
  const bool poll=run==Run::Poll32 || run==Run::Poll32Overload;
  const bool park=run==Run::Sleep32 || run==Run::Sleep32Mirror || run==Run::Sleep32Overload;
  const bool overload=run==Run::Overload || run==Run::Poll32Overload || run==Run::Sleep32Overload;
  const bool mixed=daily || sealed || park || poll || overload || run==Run::ReceiverPoll32 ||
                   run==Run::Mixed || run==Run::MixedMirror || run==Run::CancelRetry;
  const auto facts=mixed ? 3*n+n/2 : 2*n;
  const auto cancel=[&](Word index){return mixed && index%4>=2;};
  const auto cancel_id=[](Word index){return 10000000+index;};
  const bool worker=feedback!=Feedback::Inline;
  std::vector<Word> received(n);
  // A ring slot cannot be reused until the owner has applied its prior
  // report and released the next command through issued -> accepted.
  std::vector<Fact> reports(depth),initial(mixed ? depth : 0);
  // Offline A/B only. Poll for just over one 250 us arrival interval.
  // Preserve release/acquire, the original wait value and all wake-ups.
  PipelineWake for_owner,for_receiver,for_generator;
  const auto await_change=[&](PipelineWake& wake,std::atomic<Word>& signal,Word seen,bool spin) {
    if (park) return wake.wait(signal,seen);
    if (spin) {
      const auto begin=now();
      do {
        if (signal.load(std::memory_order_acquire)!=seen) return;
      } while (now()-begin<300000);
    }
    signal.wait(seen,std::memory_order_acquire);
  };
  std::atomic<Word> ready{},issued{},activity{},offers{},accepted{},generated{};
  const auto offer_done=[&] {
    if (park) return for_receiver.publish(offers);
    offers.fetch_add(1,std::memory_order_release);
    offers.notify_one();
  };
  const auto notify=[&] {
    if (park) return for_owner.publish(activity);
    activity.fetch_add(1,std::memory_order_release);
    activity.notify_one();
  };
  std::binary_semaphore bound{0};
  const Word period=n<1000 ? 32 : 1000;
  std::vector<std::pair<Word,Word>> pauses(stall ? n/period : 0);
  Word failure=0,busy=0;
  std::thread sink;
  std::atomic<Word> terminal{};
  constexpr Word batch=128;
  if (run==Run::FeedMirror || run==Run::ReplayMirror || run==Run::MixedMirror ||
      run==Run::Sleep32Mirror || run==Run::SealedMirror)
    sink=std::thread(run==Run::ReplayMirror ? OfflineMirrorProbeV1::replay : OfflineMirrorProbeV1::stream,
                     std::ref(owner),facts,std::ref(failure));
  const auto generate=[&](Word index) {
    const auto i=index+1;
    if (stall && i%period==0 && i+8<=n) {
      auto& pause=pauses[i/period-1];
      pause.first=now();
      const auto ms=overload && (i/period)%4==0 ? 12 :
                    mixed && (i/period)%2==0 ? 6 : 3;
      std::this_thread::sleep_for(std::chrono::milliseconds(ms));
      pause.second=now();
    }
    const auto& plan=commands[index].plan;
    if (mixed) {
      const bool partial=index%4==1 || index%4==2;
      const Word seq=2*i,event=first_fill+seq,left=partial ? 1 : 2;
      initial[index%depth]=partial ? Fact{0,Kind::Fill,plan,i,seq,event,seq,0,1,99}
                                   : Fact{0,Kind::Accepted,plan,i,seq,event};
      return cancel(index) ? Fact{0,Kind::Cancelled,plan,i,seq+1,event+1,0,cancel_id(index),left}
                           : Fact{0,Kind::Fill,plan,i,seq+1,event+1,seq+1,0,left,99};
    }
    return i==n ? Fact{0,Kind::Accepted,plan,i,i+1,first_fill+limit+i-1}
                : Fact{0,Kind::Fill,plan,i,i+1,first_fill+i-1,i,0,1,99};
  };
#ifdef __linux__
  // Label only the opt-in parked workload for external schedstat sampling.
  const auto label=[park](const char* role) {
    if (park) assert(::prctl(PR_SET_NAME,role,0UL,0UL,0UL)==0);
  };
#else
  const auto label=[](const char*) {};
#endif
  // One-way publication. The worker cannot touch the venue or owner.
  std::thread generator;
  if (worker) generator=std::thread([&] {
    label("mem-generator");
    select_latency_class(run);
    for (Word i=0;i<n;++i) {
      await_change(for_generator,accepted,i,false);
      reports[i%depth]=generate(i);
      generated.store(i+1,std::memory_order_release);
      offer_done();
    }
  });
  std::thread receiver([&] {
    label("mem-receiver");
    select_latency_class(run);
    assert(venue.bind_receiver(permit));
    bound.release();
    Word taken=0,replied=0;
    bool first=mixed;
    while (replied<n) {
      const auto turn=offers.load(std::memory_order_acquire);
      const auto available=issued.load(std::memory_order_acquire);
      if (taken<available) {
        Fact request{};
        const auto receive=[&] {
          const auto exchange=rows[taken].quote.exchange_time_ns;
          const auto at=scheduled ? exchange : now();
          const auto result=venue.try_receive(at,request);
          if (result!=Counter::Receive::Accepted)
            std::fprintf(stderr,"receive=%d index=%llu age_ns=%llu\n",int(result),
                         (unsigned long long)taken,(unsigned long long)(at-exchange));
          assert(result==Counter::Receive::Accepted);
        };
        receive();
        assert(request==commands[taken]);
        received[taken]=now();
        if (cancel(taken)) {
          receive();
          assert(request.kind==Kind::CancelRequest && request.plan==commands[taken].plan &&
                 request.cancel_request_id==cancel_id(taken));
        }
        if (worker) {
          if (park) for_generator.publish(accepted);
          else {
            accepted.store(taken+1,std::memory_order_release);
            accepted.notify_one();
          }
        } else reports[taken%depth]=generate(taken);
        ++taken;
        continue;
      }
      if (taken==replied || (worker && generated.load(std::memory_order_acquire)==replied)) {
        await_change(for_receiver,offers,turn,poll || run==Run::ReceiverPoll32);
        continue;
      }
      const auto result=venue.try_record(scope,first ? initial[replied%depth] : reports[replied%depth]);
      if (result==Counter::Record::Busy) {
        ++busy;
        // Only this owner can be offering. Wait for its completion even
        // if it failed, without spinning while the owner is descheduled.
        await_change(for_receiver,offers,turn,poll || run==Run::ReceiverPoll32);
        continue;
      }
      assert(result==Counter::Record::Recorded);
      if (first) first=false;
      else {
        ++replied;
        if (sealed && (replied%batch==0 || replied==n)) {
          // The offline venue closes this batch to future fills, using
          // a deterministic query independent of the owner's balances.
          for (Word j=terminal.load(std::memory_order_relaxed);j<replied;++j) {
            if (!cancel(j)) continue;
            const CounterOrderQueryV1 row{902+j,buy,100,2,Word(j%4==2),0,
                                          CounterOrderStatusV1::Cancelled};
            assert(venue.seal_cancel(scope,row,cancel_id(j),2*replied+1));
          }
          terminal.store(replied,std::memory_order_release);
        }
        first=mixed;
      }
      notify();
    }
  });
  bound.acquire();
  const auto start=now()+20000000;
  std::thread source([&] {
    label("mem-source");
    select_latency_class(run);
    for (Word j=0;j<n;++j) {
      const auto due=start+offset(j);
      std::this_thread::sleep_until(Clock::time_point(std::chrono::nanoseconds(due)));
      while (now()<due) std::this_thread::yield();
      rows[j].quote=f.quote(j+1);
      rows[j].published=now();
      rows[j].quote.exchange_time_ns=due;
      rows[j].quote.receive_time_ns=scheduled ? due : rows[j].published;
      ready.store(j+1,std::memory_order_release);
      notify();
    }
  });
  Word routed=0,applied=0,high=0,retries=0;
  Word window=feedback==Feedback::Dynamic ? 2 : depth,expansions=0;
  Word pending_cancel=0,backlog=0;
  bool injected_cancel_retry=false;
  bool first=mixed;
  Word filled=0,protected_cancel=0,peak_open=0,peak_reserved=0;
  Word released=0,checked=0,peak_cancel=0;
  const auto check_risk=[&] {
    if (!mixed) return;
    // Each submit locks two lots. Terminal cancellations leave a
    // separate late-fill reserve until independent reconciliation.
    const Word reserved=2*routed-filled-released;
    assert(reserved>=protected_cancel && owner.reserved_lots()==reserved &&
           owner.position_lots()==static_cast<std::int64_t>(filled));
    const auto open=reserved-protected_cancel;
    assert(open<=2*(routed-applied) && routed-applied<=depth);
    peak_cancel=std::max(peak_cancel,protected_cancel);
    peak_open=std::max(peak_open,open);
    peak_reserved=std::max(peak_reserved,reserved);
  };
  while (applied<n || (sealed && checked<n)) {
    const auto seen=activity.load(std::memory_order_acquire);
    if (sealed) {
      const auto through=std::min(terminal.load(std::memory_order_acquire),
                                  applied==n ? n : applied/batch*batch);
      while (checked<through) {
        const auto j=checked++;
        if (!cancel(j)) continue;
        assert(owner.release_sealed_cancel(86+j));
        const Word left=j%4==2 ? 1 : 2;
        protected_cancel-=left;
        released+=left;
        check_risk();
      }
      if (applied==n && checked==n) break;
    }
    if (applied<routed) {
      const auto result=owner.try_apply_gateway_report();
      if (result==Status::ReportApplied) {
        const bool partial=applied%4==1 || applied%4==2;
        if (first) {
          filled+=Word(partial);
          check_risk();
          first=false;
          continue;
        }
        first=mixed;
        const auto finish=now();
        complete[applied]=finish-(start+offset(applied));
        after_publish[applied]=finish-rows[applied].published;
        if (mixed) {
          const Word left=partial ? 1 : 2;
          (cancel(applied) ? protected_cancel : filled)+=left;
        }
        ++applied;
        if (daily && applied%5000==0)
          std::fprintf(stderr,"completed=%llu pending=%llu\n",
                       (unsigned long long)applied,(unsigned long long)owner.pending());
        check_risk();
        if (!mixed) assert(owner.reserved_lots()==routed-applied+Word(applied==n));
        continue;
      }
      assert(result==Status::Unavailable);
    }
    // A paired cancel consumes no new order slot. Publish the pair to
    // the receiver together so a fill cannot race ahead of the request.
    if (pending_cancel) {
      Fact out{};
      // At depth one no earlier report can rescue a lost notification.
      // Model one transient Reporting turn after the final input has stopped.
      const bool inject=run==Run::CancelRetry && routed==n && !injected_cancel_retry;
      if (inject) {
        assert(depth==1 && applied+1==routed);
        source.join();
        injected_cancel_retry=true;
      }
      const auto status=inject ? Status::Backpressure :
          owner.try_cancel(commands[routed-1].plan.plan_id,pending_cancel,out);
      if (status==Status::Backpressure) {
        // The submit is queued but issued still hides the pair. A concurrent
        // report can see this request and return Busy without publishing any
        // activity. Waiting here would leave both sides asleep. Retry the
        // same cancel after checking reports, without releasing another order.
        std::this_thread::yield();
        continue;
      }
      assert(status==Status::CancelRequested);
      check_risk();
      pending_cancel=0;
      issued.store(routed,std::memory_order_release);
      offer_done();
      continue;
    }
    const auto available=ready.load(std::memory_order_acquire);
    backlog=std::max(backlog,available-routed);
    const bool queued=routed<available;
    if (queued && feedback==Feedback::Dynamic) {
      const auto age=routed==applied ? 0 : now()-rows[applied].published;
      const auto next=next_window(window,routed-applied,age);
      expansions+=next>window;
      window=next;
    }
    if (queued && routed-applied<window) {
      const auto j=routed;
      const auto begin=now();
      const auto evaluated=scheduled ? rows[j].quote.exchange_time_ns : begin;
      const auto result=owner.try_route(rows[j].quote,evaluated,commands[j]);
      if (result==Status::Backpressure) {
        ++retries;
        offer_done();
        // The queue is provisioned for this entire day. Only a pending
        // report or its publication turn can block the next offer here.
        await_change(for_owner,activity,seen,poll);
        continue;
      }
      if (result!=Status::HandedOff)
        std::fprintf(stderr,"route=%d index=%llu age_ns=%llu wait_ns=%llu\n",int(result),
                     (unsigned long long)j,(unsigned long long)(begin-rows[j].quote.exchange_time_ns),
                     (unsigned long long)(begin-rows[j].published));
      assert(result==Status::HandedOff && commands[j].plan.order_id==902+j);
      late[j]=rows[j].published-(start+offset(j));
      wait[j]=begin-rows[j].published;
      handoff[j]=now()-rows[j].published;
      ++routed;
      check_risk();
      high=std::max(high,routed-applied);
      if (cancel(j)) {
        pending_cancel=cancel_id(j);
        continue;
      }
      issued.store(routed,std::memory_order_release);
      offer_done();
      continue;
    }
    await_change(for_owner,activity,seen,poll);
  }
  if (daily) {
    std::this_thread::sleep_until(Clock::time_point(std::chrono::nanoseconds(start+offset(n))));
    const auto duration=now()-start;
    assert(duration>=offset(n));
    std::fprintf(stderr,"full_day=%d workload_ns=%llu\n",run==Run::MixedSoak,(unsigned long long)duration);
  }
  assert(injected_cancel_retry==(run==Run::CancelRetry));
  if (source.joinable()) source.join();
  receiver.join();
  if (generator.joinable()) generator.join();
  if (sink.joinable()) sink.join();
  // Cancelled residuals remain protected against late fills on the
  // live owner. Only cold reconciliation may release this quantity.
  const auto position=static_cast<std::int64_t>(mixed ? 5*(n/4) : n-1);
  if (mixed) std::fprintf(stderr,"count=%zu pending=%zu reserved=%llu position=%lld\n",
      venue.facts().size(),static_cast<std::size_t>(owner.pending()),
      (unsigned long long)owner.reserved_lots().value(),(long long)owner.position_lots().value());
  assert(routed==n && high<=depth && venue.facts().size()==facts &&
         owner.pending()==facts && owner.reserved_lots()==(sealed ? 0 : mixed ? 3*(n/4) : 1) && owner.position_lots()==position &&
         !owner.delivered() && !owner.throttled() && owner.retire_gateway());
  const auto u=[](Word v){return static_cast<unsigned long long>(v);};
  rusage usage{};
  assert(!::getrusage(RUSAGE_SELF,&usage));
  if (scheduled) std::fputs("functional_only=1 ",stderr);
  std::fprintf(stderr,"slots=%llu orders=%llu rss=%ld depth=%llu high=%llu retries=%llu busy=%llu failure=%llu",
               u(slots),u(n),usage.ru_maxrss,
               u(depth),u(high),u(retries),u(busy),u(failure));
  std::fprintf(stderr," backlog=%llu facts=%llu",u(backlog),u(facts));
  Word during=0,advanced=0,arrived=0;
  for (Word k=0;k<pauses.size();++k) {
    const auto [begin,end]=pauses[k];
    for (Word j=(k+1)*period;j<n && rows[j].published<end;++j) {
      if (rows[j].published<begin) continue;
      ++during;
      if (received[j]<end) ++arrived;
      if (rows[j].published+handoff[j]<end) ++advanced;
    }
  }
  assert(depth!=1 || !advanced);
  std::fprintf(stderr," during=%llu advanced=%llu",u(during),u(advanced));
  const auto show=[&](const char* name,auto& values) {
    std::ranges::sort(values);
    std::fprintf(stderr," %s_p50=%llu",name,u(values[n/2]));
    std::fprintf(stderr," %s=%llu,%llu,%llu,%llu",name,u(values[n*99/100]),
        u(values[n*999/1000]),u(values.back()),u(std::count_if(values.begin(),values.end(),
        [](Word v){return v>=1000000;})));
  };
  assert(worker || !arrived);
  std::fprintf(stderr," arrived=%llu expansions=%llu",u(arrived),u(expansions));
  for (Word j=0;j<n;++j) received[j]-=start+offset(j);
  if (mixed) {
    assert(!sealed || (released==3*(n/4) && !owner.protected_slots()));
    std::fprintf(stderr," peak_cancel=%llu online_release=%llu",u(peak_cancel),u(released));
    std::fprintf(stderr," peak_open=%llu peak_reserved=%llu",u(peak_open),u(peak_reserved));
    for (Word part=0;part<4;++part) {
      const auto left=received.begin()+part*(n/4),right=left+n/4;
      std::fprintf(stderr," q%llu=%llu,%llu",u(part+1),u(*std::max_element(left,right)),
                   u(std::count_if(left,right,[](Word v){return v>=1000000;})));
    }
    // Attribute each millisecond receipt to its largest non-overlapping
    // interval. The last interval includes paired cancel and receiver work.
    Word dominant[4]{};
    const auto peak=std::max_element(received.begin(),received.end())-received.begin();
    for (Word j=0;j<n;++j) {
      assert(received[j]>=late[j]+handoff[j] && handoff[j]>=wait[j]);
      const Word phases[]{late[j],wait[j],handoff[j]-wait[j],received[j]-late[j]-handoff[j]};
      if (received[j]>=1000000)
        ++dominant[std::max_element(phases,phases+4)-phases];
      if (j==static_cast<Word>(peak))
        std::fprintf(stderr," worst_index=%llu worst_ns=%llu,%llu,%llu,%llu",u(j),
                     u(phases[0]),u(phases[1]),u(phases[2]),u(phases[3]));
    }
    std::fprintf(stderr," dominant_ms=%llu,%llu,%llu,%llu",u(dominant[0]),u(dominant[1]),
                 u(dominant[2]),u(dominant[3]));
    Word longest=0,streak=0;
    for (auto latency:received) {
      streak=latency>=1000000 ? streak+1 : 0;
      longest=std::max(longest,streak);
    }
    std::fprintf(stderr," streak=%llu final_ns=%llu",u(longest),u(received.back()));
  }
  // Offsets are relative to each scheduled arrival. Count only events
  // strictly inside the offer window, before sorting destroys order.
  const auto window_counts=[&](const char* name,const auto& offsets) {
    Word inside=0;
    for (Word j=0;j<n;++j) inside+=offsets[j]<offset(n)-offset(j);
    std::fprintf(stderr," %s_in_window=%llu",name,u(inside));
  };
  window_counts("source",late);
  window_counts("venue",received);
  window_counts("report",complete);
  const auto tail=offset(n)-offset(n-1);
  std::fprintf(stderr," drain_ns=%llu minor=%ld major=%ld",
               u(complete.back()>tail ? complete.back()-tail : 0),
               usage.ru_minflt,usage.ru_majflt);
  show("venue",received);
  show("source",late);
  show("wait",wait);
  show("handoff",handoff);
  show("report",after_publish);
  show("total",complete);
  std::fputc('\n',stderr);
}


// Separate from the one-lot issuer fixture. Require full query agreement
// for each order instead of weakening the original day-end verifier.
void mixed_window(Word capacity,Word n,Feedback feedback,Word depth,Run run,QuoteClock clock=QuoteClock::Measured) {
  assert(n && n<=capacity && n%4==0);
  const auto setup=now();
  test::MemoryFixture f;
  f.strategy.lots=2;
  f.strategy.max_sequence=capacity+1;
  f.strategy.max_age_ns=50000000;
  const MemoryScopeV1 scope{1,10,7,99,31,90,7,42,20241128,300,20,3,7};
  const CounterQueryScopeV1 account{1,10,7,99,20241128,31,90,7,42};
  std::vector<oms::Order> orders(capacity);
  std::vector<InMemoryExecutionSlotV1> slots(capacity);
  for (Word i=0;i<capacity;++i) {
    orders[i]={1,902+i,1,10,7,99,2,buy};
    slots[i]={301+i,0,0,902+i,1,802+i,86+i};
  }
  const auto create=[&] {
    MemoryProtectionV1 policy{20241128,0,0,5};
    policy.terminal_cancels=run==Run::Sealed || run==Run::SealedMirror;
    return InMemoryExecutionV1(f.scope,2*capacity,f.stream,31,f.initial,orders,slots,6,
        f.strategy,f.reference,policy);
  };
  std::vector<CounterOrderQueryV1> query;
  SimulatedCounterV1 empty(scope,2*capacity,1,1),venue(scope,2*capacity,capacity,6*capacity);
  {
    auto owner=create();
    assert(empty.fence_and_close({0,0,1,0,account}));
    assert(owner.start_empty(empty,99)==MemoryRecoveryV1::Ready);
    const auto permit=owner.bind_gateway(venue);
    assert(permit && owner.remaining_order_slots()==capacity);
    std::fprintf(stderr,"setup_ns=%llu\n",(unsigned long long)(now()-setup));
    pipeline_day(owner,venue,permit,f,scope,3000000,2*capacity,n,250000,depth,true,run,feedback,clock);
    assert(owner.remaining_order_slots()==capacity-n);
    query.reserve(n);
    for (Word i=0;i<n;++i) {
      const Word filled=i%4<2 ? 2 : i%4==2 ? 1 : 0;
      const auto state=owner.order_progress(86+i);
      assert(state && state->filled==filled && state->cancelled==(i%4>=2) &&
             state->cancel_request_id==(i%4>=2 ? 10000000+i : 0));
      query.push_back({902+i,buy,100,2,filled,0,
          i%4>=2 ? CounterOrderStatusV1::Cancelled : CounterOrderStatusV1::Filled});
    }
  }
  char local[]="/tmp/gt-mixed-XXXXXX",isolated[]="./gt-mixed-XXXXXX";
  Path log;
  {
    auto cold=create();
    assert(OfflineMirrorProbeV1::restore(cold,venue,now(),n)==MemoryRecoveryV1::Incomplete);
    assert(venue.fence_and_close({n,3*n+n/2,2*n+1,static_cast<std::int64_t>(5*(n/4)),account},query));
    const auto start=now();
    assert(OfflineMirrorProbeV1::restore(cold,venue,start,n)==MemoryRecoveryV1::Ready);
    assert(cold.reserved_lots()==0 && cold.position_lots()==static_cast<std::int64_t>(5*(n/4)) &&
           cold.remaining_order_slots()==capacity-n && cold.pending()==3*n+n/2 && !cold.delivered());
    std::fprintf(stderr,"cold_ns=%llu confirmed_residual=%llu\n",(unsigned long long)(now()-start),
                 (unsigned long long)(3*(n/4)));
    for (Word i=0;i<n;++i) {
      const auto state=cold.order_progress(86+i);
      assert(state && state->filled==query[i].filled && state->cancelled==(i%4>=2) &&
             state->cancel_request_id==(i%4>=2 ? 10000000+i : 0));
    }
    std::fprintf(stderr,"reconciled=%llu remaining=%llu cold_reserved=0\n",
                 (unsigned long long)n,(unsigned long long)(capacity-n));
    if (!mixed_persistence(run)) return;
    // Only after the final report, fencing and reconciliation. No trading
    // admission ever depends on this writer or its acknowledgements.
    auto* root=::mkdtemp(run==Run::MixedSoak ? isolated : local);
    assert(root);
    log=std::filesystem::canonical(root)/"sidecar";
    const auto before=now();
    std::thread writer([&] {
      MemorySidecarV1 store(log,scope,Mode::CreateNew);
      assert(store.healthy());
      while (cold.pending())
        assert(store.consume_batch(cold,MemorySidecarV1::max_batch)==MemorySidecarStepV1::Stored);
      assert(store.healthy());
    });
    writer.join();
    assert(!cold.pending() && cold.delivered()==venue.facts().size());
    std::fprintf(stderr,"stored=%llu post_close_pending=0 catchup_ns=%llu\n",
                 (unsigned long long)cold.delivered(),(unsigned long long)(now()-before));
  }
  // The writer and owner are gone. Compare the reopened archive with the
  // independent simulated venue and reject its already claimed recovery cut.
  const auto before=now();
#ifdef __linux__
  const auto parent=::getpid();
#endif
  const auto reader=::fork();
  assert(reader>=0);
  if (!reader) {
#ifdef __linux__
    // The supervisor can stop the parent during recovery. Do not retain
    // the archive or allocate a new owner after a resource guard stop.
    if (::prctl(PR_SET_PDEATHSIG,SIGKILL,0UL,0UL,0UL)!=0 || ::getppid()!=parent)
      ::_exit(1);
#endif
    ::alarm(180);
    MemorySidecarV1 store(log,scope,Mode::RecoverExisting);
    const auto saved=store.facts();
    assert(store.healthy() && saved.size()==venue.facts().size());
    for (Word i=0;i<saved.size();++i) {
      auto expected=venue.facts()[i];
      expected.delivery_sequence=i+1;
      assert(saved[i]==expected);
    }
    auto duplicate=create();
    assert(store.restore_owner(duplicate,venue,now(),n)==MemoryRecoveryV1::Claimed);
    ::_exit(0);
  }
  int status{};
  pid_t reaped;
  do { reaped=::waitpid(reader,&status,0); } while (reaped<0 && errno==EINTR);
  std::filesystem::remove_all(log.parent_path());
  assert(reaped==reader && WIFEXITED(status) && WEXITSTATUS(status)==0);
  std::fprintf(stderr,"reopened_facts=%llu duplicate_claim_rejected=1 reopen_ns=%llu\n",
               (unsigned long long)venue.facts().size(),(unsigned long long)(now()-before));
}

void trading_day(SystemConfigV1 config,Word n,Word interval,bool overflow=false,Run run=Run::Normal,Word depth=0,
                 Feedback feedback=Feedback::Inline,QuoteClock clock=QuoteClock::Measured) {
  const Word capacity=config.daily_order_slots,daily=capacity;
  assert(n<=capacity && (!overflow || n==daily));
  char ordinary[]="/tmp/gt-daily-XXXXXX";
  char isolated[]="./gt-daily-XXXXXX";
  char* tmp=run==Run::Soak ? isolated : ordinary;
  assert(::mkdtemp(tmp));
  const Path root=std::filesystem::canonical(tmp),log=root/"issuer";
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
  auto prepared=manager.prepare_day(f.initial,f.reference,capacity+1,depth ? 50000000 : 10,5);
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
    if (depth) {
      pipeline_day(owner,venue,permit,f,scope,p.first_fill,p.limit,n,interval,depth,
                   run==Run::Stall,run,feedback,clock);
      return;
    }
    Fact order{},reply{};
    const bool trace=run!=Run::Normal && run!=Run::Soak && run!=Run::MinimalSequence && run!=Run::MinimalDispatch;
    const bool sequence=run==Run::Sequence || run==Run::MinimalSequence;
    ServiceTrace stats;
    Completion request_seq,reply_seq;
#ifdef __APPLE__
    HostSample host_sample;
    HostSample::Values before{};
    mach_timebase_info_data_t scale{};
    if (run==Run::Deadline) assert(mach_timebase_info(&scale)==KERN_SUCCESS);
    const bool native=run==Run::Dispatch || run==Run::MinimalDispatch;
    auto request_signal=native ? dispatch_semaphore_create(0) : nullptr;
    auto response_signal=native ? dispatch_semaphore_create(0) : nullptr;
    assert(!native || (request_signal && response_signal));
#endif
    const bool stall=run==Run::Stall || run==Run::Drain;
    const bool drain=run==Run::Drain;
    const Word period=n>=1000 ? 1000 : 32;
    std::atomic<Word> published{};
    // Poll only when the next quote is already published. Both participants
    // retain the same ordered, one-command-at-a-time semaphore protocol.
    const auto bounded=[](std::binary_semaphore& signal) {
      const auto until=now()+15000;
      do { if (signal.try_acquire()) return; } while (now()<until);
      signal.acquire();
    };
    Word received{},finished{},cpu{};
    std::binary_semaphore sent{0},done{0},ready{0};
    select_latency_class(run);
    std::thread receiver([&] {
      select_latency_class(run);
      assert(venue.bind_receiver(permit));
      ready.release();
      for (Word i=1;i<=n;++i) {
#ifdef __APPLE__
        if (native) dispatch_semaphore_wait(request_signal,DISPATCH_TIME_FOREVER);
        else
#endif
        if (sequence) request_seq.await(i);
        else if (drain && published.load(std::memory_order_acquire)>=i) bounded(sent);
        else sent.acquire();
        const auto busy=trace ? thread_cpu() : 0;
        if (trace) received=now();
        if ((run==Run::Inject && i==n/2) || (stall && i%period==0 && i+8<=n))
          std::this_thread::sleep_for(std::chrono::milliseconds(3));
        Fact item{};
        assert(venue.try_receive(105+i,item)==SimulatedCounterV1::Receive::Accepted && item==order);
        reply=i==n ? Fact{0,Kind::Accepted,item.plan,i,i+1,p.first_fill+p.limit+i-1}
                   : Fact{0,Kind::Fill,item.plan,i,i+1,p.first_fill+i-1,i,0,1,99};
        assert(venue.record(scope,reply));
        if (trace) {
          finished=now();
          cpu=thread_cpu()-busy;
        }
#ifdef __APPLE__
        if (native) dispatch_semaphore_signal(response_signal);
        else
#endif
        if (sequence) reply_seq.publish(i);
        else done.release();
      }
    });
    Word failure{};
    std::thread mirror;
    const bool independent=run==Run::Feed || run==Run::Early || run==Run::FeedMirror || stall;
    const bool mirrored=run==Run::Mirror || run==Run::FeedMirror;
    if (mirrored)
      mirror=std::thread(OfflineMirrorProbeV1::stream,std::ref(owner),2*n,std::ref(failure));
    std::vector<Word> latencies(n),wake(n),service(n);
    // One immutable slot per input. The source never waits for trading or
    // overwrites an unread quote, including during a backlog.
    struct Input { decltype(f.quote(1)) quote; Word published; };
    std::vector<Input> inputs(independent ? n : 0);
    std::vector<Word> source(inputs.size()),backlog(inputs.size()),handoff(inputs.size());
    std::vector<Word> catchup;
    if (stall) catchup.reserve(n/period);
    Word resumed_at=0;
    std::thread feed;
    Word feed_cpu=0;
    ready.acquire();
    const auto start=now()+(independent ? 20000000 : 0);
    if (independent) feed=std::thread([&] {
      const auto begin=thread_cpu();
      for (Word j=0;j<n;++j) {
        const auto due=start+j*interval;
        const auto advance=run==Run::Early ? std::min<Word>(65000,interval) : 0;
        if (now()<due-advance)
          std::this_thread::sleep_until(Clock::time_point(std::chrono::nanoseconds(due-advance)));
        while (now()<due) {}
        inputs[j].quote=f.quote(j+1);
        inputs[j].published=now();
        published.store(j+1,std::memory_order_release);
        published.notify_one();
      }
      feed_cpu=thread_cpu()-begin;
    });
    Word end=start,service_peak=0;
    for (Word i=1;i<=n;++i) {
      const auto due=start+(run==Run::Soak ? soak_offset(i-1) : (i-1)*interval);
#ifdef __APPLE__
      if (interval && run==Run::Deadline) {
        // Convert only the remaining duration. Keep the original due time
        // and the same service accounting even after a late wakeup.
        for (;;) {
          const auto tick=mach_absolute_time();
          const auto current=now();
          if (current>=due) break;
          const auto rc=mach_wait_until(tick+(due-current)*scale.denom/scale.numer);
          assert(rc==KERN_SUCCESS || rc==KERN_ABORTED);
        }
      } else
#endif
      if (independent) {
        while (true) {
          const Word seen=published.load(std::memory_order_acquire);
          if (seen>=i) break;
          published.wait(seen,std::memory_order_acquire);
        }
      } else if (interval && now()<due)
        std::this_thread::sleep_until(Clock::time_point(std::chrono::nanoseconds(due)));
#ifdef __APPLE__
      if (run==Run::Host) before=HostSample::read();
#endif
      const auto active=trace ? thread_cpu() : 0;
      const auto arrived=now();
      assert(owner.try_route(independent ? inputs[i-1].quote : f.quote(i),104+i,order)==Status::HandedOff);
      const auto routed=trace ? now() : 0;
#ifdef __APPLE__
      if (native) {
        dispatch_semaphore_signal(request_signal);
        dispatch_semaphore_wait(response_signal,DISPATCH_TIME_FOREVER);
      } else
#endif
      if (sequence) {
        request_seq.publish(i);
        reply_seq.await(i);
      } else if (drain && published.load(std::memory_order_acquire)>i) {
        sent.release();
        bounded(done);
      } else if (run==Run::Adaptive) {
        sent.release();
        // Bound the fast path. A delayed receiver always falls back to parking.
        while (!done.try_acquire()) {
          if (now()-routed>=10000) {done.acquire(); break;}
        }
      } else {
        sent.release();
        done.acquire();
      }
      const auto resumed=trace ? now() : 0;
      assert(owner.try_report(scope,reply)==Status::ReportApplied);
      const auto previous=end;
      end=now();
      if (independent) {
        if (stall && i%period==0 && i+8<=n)
          resumed_at=published.load(std::memory_order_acquire)>=i+8 ? end : 0;
        if (stall && i%period==8 && resumed_at) catchup.push_back(end-resumed_at);
        const Word t=inputs[i-1].published;
        assert(due<=t && t<=arrived && previous<=arrived);
        source[i-1]=t-due;
        backlog[i-1]=std::max(t,previous)-t;
        handoff[i-1]=arrived-std::max(t,previous);
        assert(source[i-1]+backlog[i-1]+handoff[i-1]==arrived-due);
      }
      if (trace) stats.add(i,arrived,routed,received,finished,resumed,end,thread_cpu()-active,cpu);
#ifdef __APPLE__
      if (run==Run::Host) host_sample.add(before,end-arrived);
#endif
      latencies[i-1]=end-(interval ? due : arrived);
      assert(!interval || arrived>=due);
      wake[i-1]=interval ? arrived-due : 0;
      service[i-1]=end-arrived;
      service_peak=std::max(service_peak,end-arrived);
      if (run==Run::Soak && i%5000==0) {
        assert(owner.pending()==2*i && !owner.delivered() && !owner.throttled());
        std::fprintf(stderr,"completed=%llu pending=%llu\n",
            (unsigned long long)i,(unsigned long long)owner.pending());
      }
    }
    receiver.join();
    if (feed.joinable()) {
      feed.join();
      assert(n && published.load()==n);
      const auto peak=std::max_element(wake.begin(),wake.end())-wake.begin();
      const auto u=[](Word v){return static_cast<unsigned long long>(v);};
      if (!catchup.empty()) {
        std::ranges::sort(catchup);
        std::fprintf(stderr,"catchup8=%zu,%llu,%llu,%llu\n",catchup.size(),
                     u(catchup[catchup.size()/2]),u(catchup[catchup.size()*95/100]),u(catchup.back()));
      }
      std::fprintf(stderr,"feed_cpu=%llu peak_split=%llu,%llu,%llu peak_pre=%llu",
          u(feed_cpu),u(source[peak]),u(backlog[peak]),u(handoff[peak]),u(wake[peak]));
      std::array<Word,3> largest{};
      Word episodes=0;
      for (Word j=0;j<n;++j) if (wake[j]>=1000000) {
        const std::array parts{source[j],backlog[j],handoff[j]};
        ++largest[std::max_element(parts.begin(),parts.end())-parts.begin()];
        if (!j || wake[j-1]<1000000) ++episodes;
      }
      std::fprintf(stderr," episodes=%llu dominant=%llu,%llu,%llu",u(episodes),
                   u(largest[0]),u(largest[1]),u(largest[2]));
      auto pre=wake;
      for (auto* series:{&source,&backlog,&handoff,&pre}) {
        std::ranges::sort(*series);
        std::fprintf(stderr," p99_max=%llu,%llu",u((*series)[n*99/100]),u(series->back()));
      }
      std::fputc('\n',stderr);
    }
#ifdef __APPLE__
    if (run==Run::Host) host_sample.show();
    if (native) {
      dispatch_release(request_signal);
      dispatch_release(response_signal);
    }
#endif
    if (n && !trace && run!=Run::Soak) {
      std::fprintf(stderr,"ms_count=%llu\n",(unsigned long long)std::count_if(
          service.begin(),service.end(),[](Word ns){return ns>=1000000;}));
    }
    if (trace) {
      assert(stats.worst==service_peak);
      stats.show();
      std::fprintf(stderr,"trading_done_ns=%llu peak_at_ns=%llu\n",(unsigned long long)(end-start),
                   (unsigned long long)(stats.peak_at-start));
    }
    if (mirror.joinable()) {
      mirror.join();
      if (failure) std::fprintf(stderr,"failure_ns=%llu remaining_ns=%llu\n",
          (unsigned long long)(failure-start),(unsigned long long)(failure<end ? end-failure : 0));
    }
    if (run==Run::Soak) {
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
      const auto worst=std::max_element(latencies.begin(),latencies.end())-latencies.begin();
      const auto wait_at_peak=wake[worst],work_at_peak=service[worst];
      std::ranges::sort(wake);
      std::ranges::sort(service);
      std::ranges::sort(latencies);
      std::fprintf(stderr,"wake99=%llu service99=%llu p999=%llu peak_wait=%llu peak_work=%llu ",
          (unsigned long long)wake[n*99/100],(unsigned long long)service[n*99/100],
          (unsigned long long)latencies[n*999/1000],(unsigned long long)wait_at_peak,
          (unsigned long long)work_at_peak);
      rusage usage{};
      assert(!::getrusage(RUSAGE_SELF,&usage));
      std::fprintf(mirrored ? stderr : stdout,"capacity=%llu count=%llu cold_ns=%llu input_ns=%llu p99_ns=%llu max_ns=%llu service_max_ns=%llu maxrss=%ld\n",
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
  if (depth && n==64) {
    // Same account totals, all submits before reports, but a substituted
    // final acceptance must not close the day or consume the real proof.
    SimulatedCounterV1 altered(scope,capacity,capacity,5*capacity);
    for (bool submit:{true,false}) {
      for (auto fact:venue.facts()) {
        if ((fact.kind==Kind::Submit)!=submit) continue;
        if (fact.kind==Kind::Accepted) ++fact.event_id;
        assert(altered.record(scope,fact));
      }
    }
    assert(altered.fence_and_close({n,2*n,n+1,static_cast<std::int64_t>(n-hold),account},query));
    assert(!recovered.finish_day(cut,hold,altered) && !recovered.day_end());
  }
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
    if (run==Run::Soak)
      std::fprintf(stderr,"reopened=1 position=%lld working=%zu\n",
                   static_cast<long long>(summary->position),summary->working.size());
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
  ::alarm(240);
  if (argc==2 && std::string_view(argv[1])=="--daily-scale") trading_day({80000},80000,250000);
  else if ((argc==2 || argc==3) && std::string_view(argv[1]).starts_with("--daily")) {
    if (std::string_view(argv[1])=="--daily-soak" && argc!=3) return 2;
    const auto file=argc==3 ? argv[2] : GTRADER_SYSTEM_CONFIG;
    const auto config=SystemConfigV1::load(file);
    if (!config) {
      std::fprintf(stderr,"Invalid or unreadable system configuration: %s\n",file);
      return 2;
    }
    const Word slots=config->daily_order_slots;
    const std::string_view mode=argv[1];
    ::alarm(120+slots/4000);
    const bool peak=mode=="--daily-mixed32-peak" || mode=="--daily-mixed32-peak-mirror";
    const bool interactive=mode=="--daily-mixed32-preview-interactive";
    const bool functional=mode=="--daily-mixed32-preview-functional";
    if (mode=="--daily-mixed32-soak" || mode=="--daily-mixed32-preview" || interactive || functional) {
#ifndef __APPLE__
      if (interactive) return 2;
#endif
      const bool full=mode=="--daily-mixed32-soak";
      const Word count=full || slots>=200000 ? 200000 : 20000;
      if (argc!=3 || (full ? slots!=500000 : slots<count)) return 2;
      if (full) ::alarm(87000);
#ifdef __linux__
      if (::prctl(PR_SET_TIMERSLACK,1UL,0UL,0UL,0UL)!=0) return 2;
#endif
      mixed_window(slots,count,Feedback::Worker,32,full ? Run::MixedSoak :
                   interactive ? Run::MixedInteractive : Run::MixedPreview,
                   functional ? QuoteClock::Scheduled : QuoteClock::Measured);
    }
    else if (peak || mode=="--daily-mixed32-sleep" || mode=="--daily-mixed32-overload-sleep" ||
        mode=="--daily-mixed32-poll" || mode=="--daily-mixed32-overload-poll" ||
        mode=="--daily-mixed32-receiver-poll" || mode=="--daily-mixed16" || mode=="--daily-mixed32" ||
        mode=="--daily-mixed32-sealed" || mode=="--daily-mixed32-sealed-mirror" ||
        mode=="--daily-mixed32-overload" || mode=="--daily-mixed32-mirror" ||
        mode=="--daily-mixed32-sleep-mirror" || mode=="--daily-mixed-dynamic") {
      if (mode.ends_with("-mirror")) {
        if (std::endian::native!=std::endian::little || ::isatty(STDOUT_FILENO)) return 2;
        std::signal(SIGPIPE,SIG_IGN);
      }
      if (peak ? slots<200000 : slots%4!=0) return 2;
      ::alarm(120+slots/4000);
#ifdef __linux__
      if (::prctl(PR_SET_TIMERSLACK,1UL,0UL,0UL,0UL)!=0) return 2;
#endif
      mixed_window(slots,peak ? 200000 : slots,mode=="--daily-mixed-dynamic" ? Feedback::Dynamic : Feedback::Worker,
                   mode.starts_with("--daily-mixed32") ? 32 : 16,
                   mode.ends_with("-sealed-mirror") ? Run::SealedMirror :
                   mode.ends_with("-sealed") ? Run::Sealed :
                   mode.ends_with("-sleep-mirror") ? Run::Sleep32Mirror :
                   mode.ends_with("-mirror") ? Run::MixedMirror :
                   mode.ends_with("-overload-sleep") ? Run::Sleep32Overload :
                   mode.ends_with("-sleep") ? Run::Sleep32 :
                   mode.ends_with("-receiver-poll") ? Run::ReceiverPoll32 :
                   mode.ends_with("-overload-poll") ? Run::Poll32Overload :
                   mode.ends_with("-poll") ? Run::Poll32 :
                   mode.ends_with("-overload") ? Run::Overload : Run::Mixed);
    }
    else if (mode=="--daily-soak") {
      if (slots<200000) return 2;
      ::alarm(87000);
      trading_day(*config,200000,250000,false,Run::Soak);
    }
#ifdef __linux__
    else if (mode=="--daily-tight") {
      if (::prctl(PR_SET_TIMERSLACK,1UL,0UL,0UL,0UL)!=0) return 2;
      trading_day(*config,std::min<Word>(slots,200000),250000);
    }
#endif
#ifdef __APPLE__
    else if (mode=="--daily-host")
      trading_day(*config,std::min<Word>(slots,200000),250000,false,Run::Host);
    else if (mode=="--daily-deadline")
      trading_day(*config,std::min<Word>(slots,200000),250000,false,Run::Deadline);
    else if (mode=="--daily-dispatch" || mode=="--daily-minimal-dispatch")
      trading_day(*config,std::min<Word>(slots,200000),250000,false,
                  mode=="--daily-dispatch" ? Run::Dispatch : Run::MinimalDispatch);
    else if (mode=="--daily-qos")
      trading_day(*config,std::min<Word>(slots,200000),250000,false,Run::Interactive);
#endif
    else if (mode=="--daily-pipe1" || mode=="--daily-pipe8" ||
             mode=="--daily-pipe1-stall" || mode=="--daily-pipe8-stall" ||
             mode=="--daily-pipe8-mirror" || mode=="--daily-async8" ||
             mode=="--daily-async8-stall" || mode=="--daily-async16-stall" ||
             mode=="--daily-dynamic" || mode=="--daily-dynamic-stall" ||
#ifdef __linux__
             mode=="--daily-dynamic-tight" || mode=="--daily-dynamic-tight-stall" ||
#endif
             mode=="--daily-dynamic-mirror" || mode=="--daily-dynamic-replay") {
#ifdef __linux__
      // Set before starting threads. Only this offline process is affected.
      if (mode.starts_with("--daily-dynamic-tight") &&
          ::prctl(PR_SET_TIMERSLACK,1UL,0UL,0UL,0UL)!=0) return 2;
#endif
      const auto feedback=mode.starts_with("--daily-dynamic") ? Feedback::Dynamic :
                          mode.starts_with("--daily-async") ? Feedback::Worker : Feedback::Inline;
      const bool replay=mode.ends_with("-replay");
      const bool mirror=replay || mode.ends_with("-mirror");
      if (mirror) {
        if (std::endian::native!=std::endian::little || ::isatty(STDOUT_FILENO)) return 2;
        std::signal(SIGPIPE,SIG_IGN);
      }
      trading_day(*config,std::min<Word>(slots,200000),250000,false,
                  replay ? Run::ReplayMirror : mirror ? Run::FeedMirror : mode.ends_with("-stall") ? Run::Stall : Run::Feed,
                  mode.starts_with("--daily-pipe1") ? 1 :
                  feedback==Feedback::Dynamic || mode=="--daily-async16-stall" ? 16 : 8,feedback);
    }
    else if (mode=="--daily-feed-stall" || mode=="--daily-feed-drain")
      trading_day(*config,std::min<Word>(slots,200000),250000,false,
                  mode=="--daily-feed-stall" ? Run::Stall : Run::Drain);
    else if (mode=="--daily-feed" || mode=="--daily-feed-early" || mode=="--daily-feed-mirror") {
      if (mode=="--daily-feed-mirror") {
        if (std::endian::native!=std::endian::little || ::isatty(STDOUT_FILENO)) return 2;
        std::signal(SIGPIPE,SIG_IGN);
      }
      trading_day(*config,std::min<Word>(slots,200000),250000,false,
                  mode=="--daily-feed" ? Run::Feed : mode=="--daily-feed-early" ? Run::Early : Run::FeedMirror);
    }
    else if (mode=="--daily-trace" || mode=="--daily-sequence" || mode=="--daily-adaptive" ||
             mode=="--daily-inject" || mode=="--daily-mirror") {
#ifdef __linux__
      if (::prctl(PR_SET_TIMERSLACK,1UL,0UL,0UL,0UL)!=0) return 2;
#endif
      if (mode=="--daily-mirror") {
        if (std::endian::native!=std::endian::little || ::isatty(STDOUT_FILENO)) return 2;
        std::signal(SIGPIPE,SIG_IGN);
      }
      trading_day(*config,std::min<Word>(slots,200000),250000,false,
                  mode=="--daily-mirror" ? Run::Mirror : mode=="--daily-adaptive" ?
                  Run::Adaptive : mode=="--daily-inject" ? Run::Inject :
                  mode=="--daily-sequence" ? Run::Sequence : Run::Trace);
    }
    else if (mode=="--daily-minimal-sequence")
      trading_day(*config,std::min<Word>(slots,200000),250000,false,Run::MinimalSequence);
    else if (mode=="--daily") trading_day(*config,std::min<Word>(slots,200000),250000);
    else if (mode=="--daily-full") trading_day(*config,slots,250000,true);
    else if (mode=="--daily-overrun-fast") trading_day(*config,slots,0,true);
    else if (mode=="--daily-fast") trading_day(*config,slots,0);
    else return 2;
  }
  else if (argc==2 && std::string_view(argv[1])=="--offline-day") offline_day(4000,50,250000);
  else if (argc==2 && std::string_view(argv[1])=="--offline-poll") offline_day(4000,50,250000,false,true);
  else if (argc==2 && std::string_view(argv[1])=="--offline-limits") offline_day(4000,50,250000,true);
  else if (argc==2 && std::string_view(argv[1])=="--limits-smoke") offline_day(400,25,250000,true);
  else if (argc==2 && std::string_view(argv[1])=="--offline-fast") offline_day(4000,50,0);
  else if (argc==2 && std::string_view(argv[1])=="--checkpoint") {
    for (Word n:{8,64,256,512}) rotate(n,true);
  } else if (argc==2 && std::string_view(argv[1])=="--managers") managers(30,true);
  else if (argc==2 && std::string_view(argv[1])=="--paced") run(8192,21,true);
  else if (argc==2 && std::string_view(argv[1])=="--full") run(8192,21,false,true);
  else {
    assert(argc==1);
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
    large_checkpoint();
    working_limit();
    rotate(4,false);
    offline_day(8,6,0);
    witness_failures();
    configuration();
    trading_day({64},0,0);
    trading_day({64},37,0);
    trading_day({64},64,0);
    trading_day({64},64,0,true);
    trading_day({64},64,0,false,Run::Sequence);
    trading_day({64},64,250000,false,Run::Feed);
    trading_day({64},64,250000,false,Run::Early);
    trading_day({64},64,250000,false,Run::Drain);
    trading_day({64},64,250000,false,Run::Stall,8,Feedback::Inline,QuoteClock::Scheduled);
    trading_day({64},64,250000,false,Run::Stall,16,Feedback::Dynamic,QuoteClock::Scheduled);
    mixed_window(128,64,Feedback::Worker,32,Run::Mixed,QuoteClock::Scheduled);
    mixed_window(128,64,Feedback::Worker,32,Run::MixedPreview,QuoteClock::Scheduled);
    mixed_window(64,64,Feedback::Worker,16,Run::Mixed,QuoteClock::Scheduled);
    mixed_window(64,64,Feedback::Dynamic,16,Run::Mixed,QuoteClock::Scheduled);
    mixed_window(4,4,Feedback::Worker,1,Run::CancelRetry,QuoteClock::Scheduled);
    mixed_window(128,64,Feedback::Worker,32,Run::Sleep32,QuoteClock::Scheduled);
    mixed_window(256,256,Feedback::Worker,32,Run::Sleep32Overload,QuoteClock::Scheduled);
    mixed_window(128,64,Feedback::Worker,32,Run::Poll32,QuoteClock::Scheduled);
    mixed_window(128,64,Feedback::Worker,32,Run::ReceiverPoll32,QuoteClock::Scheduled);
    mixed_window(256,256,Feedback::Worker,32,Run::Overload,QuoteClock::Scheduled);
    mixed_window(256,256,Feedback::Worker,32,Run::Poll32Overload,QuoteClock::Scheduled);
    mixed_window(260,260,Feedback::Worker,32,Run::Sealed,QuoteClock::Scheduled);
#ifdef __APPLE__
    trading_day({64},64,0,false,Run::Dispatch);
    trading_day({64},64,250000,false,Run::Deadline);
    trading_day({64},64,250000,false,Run::Host);
#endif
    trading_day({1},1,0,true);
  }
}
