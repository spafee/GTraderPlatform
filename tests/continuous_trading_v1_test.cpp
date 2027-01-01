#ifdef NDEBUG
#undef NDEBUG
#endif
#include "in_memory_execution_fixture.hpp"
#include <gtrader/execution_projection/continuous_trading_v1.hpp>
#include <array>
#include <fstream>
#include <future>
#include <semaphore>
#include <string>
#include <unistd.h>
#include <signal.h>
#include <sys/wait.h>

namespace gtrader::test {
extern thread_local bool count_owner_allocations;
extern thread_local std::size_t owner_allocations,owner_deallocations;
}
using namespace gtrader;
using namespace execution_projection;
using S=ContinuousTradingV1;
using B=BusinessStepV1;
using U=std::uint64_t;
using Fact=MemoryRouteFactV1;
using Config=BusinessGroupConfigV1;
using Path=std::filesystem::path;
static auto quote(const Config& c,U now) {
  auto q=test::MemoryFixture{}.quote(1);
  const auto& p=c.partitions.front();
  q.source=p.strategy.source;
  q.trading_day={2,1,std::uint32_t(p.scope.trading_day)};
  q.exchange_time_ns=now-2;
  q.receive_time_ns=now-1;
  return q;
}
static S::Permit grant(const Config& c,U term,U time) {
  return {c.group,c.partitions.front().scope.trading_day,term,time};
}
static auto exercise(const Path& path,U prefault_rows) {
  test::MemoryFixture f;
  Config a{{1,99,7,11},{},{5,{}},{7,99,99,11,5},95,12,32};
  BusinessPartitionV1 p{{1,10,7,99,31,90,7,42,20241128,300,20,3,7},
      f.strategy,f.reference,902,1,802,602,8,91,43,1,{}};
  p.order_capacity=p.strategy.max_sequence=1;
  a.partitions.push_back(p);
  a.active_slots=2;
  a.prefault_rows=prefault_rows;
  MemoryBusinessGroupV1::Replay::Funding terms{a.group,10,p.reference.currency,900,100,2};
  S::Limits limits{4,1ULL<<30,18,100};
  auto s=S::start(a,grant(a,1,90),limits,{&terms,1},path/"failed",
      {nullptr,nullptr,[](void*,int) noexcept {return -1;}});
  assert(s && !S::successor(a,20241127));
  auto shared=a;
  shared.partitions[0].correction_producer=p.scope.producer_id;
  auto fresh=S::successor(shared,20241129).value().partitions.front();
  assert(fresh.scope.epoch>p.correction_epoch && fresh.correction_epoch>fresh.scope.epoch);
  auto b=S::successor(a,20241129).value();
  auto c=S::successor(b,20241129).value();
  auto d=S::successor(c,20241202).value();
  auto arm=[&](const Config& cfg,U term,U now){
    auto prepared=std::async(std::launch::async,[&]{
      return S::prepare(cfg,grant(cfg,term,now),path/std::to_string(term));}).get();
    assert(prepared && s->arm(*prepared) && !s->arm(*prepared));
  };
  S::Handle first{},second{},third{};
  Fact x{},y{},z{};
  assert(s->quote(0,quote(a,105),105,105,first)==B::Reserved);
  assert(s->submit(first,106,x)==B::Submitted);
  auto source=s->source(first.segment);
  auto prefix=std::async(std::launch::async,[&]{return source->copy(path/"prefix");}).get();
  assert(prefix);
  source.reset();
  for (int i=0;i<5000 && !s->monitor(0,1)->failed_writers;++i) usleep(1000);
  assert(s->monitor(0,1)->alarm==S::Alarm::Failed);
  const auto failed=s->window(first.segment).value();
  assert(failed.failed && failed.primary_gap==failed.published &&
         failed.primary_confirmed+failed.in_flight+failed.queued==failed.published);
  arm(b,2,110);
  assert(!s->advance(109) && !s->disarm(110));
  auto q=quote(b,114);
  test::owner_allocations=test::owner_deallocations=0;
  test::count_owner_allocations=true;
  {
    runtime::HotPathIoScopeV1 hot;
    assert(s->quote(0,q,114,114,second)==B::Reserved);
    assert(s->submit(first,115,z)==B::Refused);
    // Even a valid active order number cannot be submitted on an old permit.
    assert(s->submit({first.segment,second.order},115,z)==B::Refused && z==Fact{});
    assert(s->submit({0,second.order},115,z)==B::Refused && z==Fact{});
    assert(s->submit(second,115,y)==B::Submitted);
    assert(s->exposure(10)->held==8 && !s->status(0)->available_slots);
  }
  test::count_owner_allocations=false;
  assert(!test::owner_allocations && !test::owner_deallocations);
  assert(first.order!=second.order && first.segment!=second.segment);
  arm(c,3,120);
  assert(s->quote(0,quote(c,124),124,124,third)==B::Observed);
  Fact late{0,MemoryRouteKindV1::Fill,x.plan,1,2,701,501,0,4,99};
  Fact current{0,MemoryRouteKindV1::Fill,y.plan,1,2,702,502,0,4,99};
  assert(s->report(first,b.partitions.front().scope,late,125)==B::Refused);
  assert(s->report(second,b.partitions.front().scope,current,126)==B::Reported);
  assert(s->report(first,p.scope,late,127)==B::Reported);
  assert(s->report(first,p.scope,late,128)==B::Replay);
  assert(s->position(10,7,99)==8 && s->exposure(10)->available==84);
  assert(s->quote(0,quote(c,124),130,130,third)==B::Replay);
  auto tip=s->source(first.segment)->progress().published;
  assert(tip>prefix->cut.attempted);
  assert(!s->rebuild(first.segment,path/"prefix",*prefix,tip-1,path/"bad"));
  assert(s->rebuild(first.segment,path/"prefix",*prefix,tip,path/"repaired"));
  assert(s->position(10,7,99)==8 && s->exposure(10)->filled==8);
  arm(d,4,140);
  assert(s->advance(140) && s->status(0)->day==20241202);
  assert(s->quote(0,quote(d,144),144,144,third)==B::Observed);
  const auto m=s->monitor(0,0).value();
  assert(!m.failed_writers && !m.free_segments && !m.draining && m.free_bytes &&
         m.alarm==S::Alarm::Exhausted);
  return std::pair{m.free_bytes,m.next_bytes};
}
// Daily terms switch without heap work or storage access. A late fill
// still consumes its own original reservation after the cutoff.
static void versioned(const Path& path) {
  test::MemoryFixture fixture;
  Config c{{1,99,7,11},{},{5,{}},{7,99,99,11,5},95,12,32};
  BusinessPartitionV1 p{{1,10,7,99,31,90,7,42,20241128,300,20,3,7},
      fixture.strategy,fixture.reference,902,1,802,602,4,91,43,1,{}};
  p.order_capacity=p.strategy.max_sequence=2;
  p.strategy.threshold_ticks=99;
  p.strategy.lots=1;
  c.active_slots=4;
  c.partitions.push_back(p);
  MemoryBusinessGroupV1::Replay::Funding terms{c.group,10,p.reference.currency,250,100,5};
  S::Tariff first{301,10,20241128,99,100,2,5,3};
  S::Tariff second{302,10,20241129,98,130,4,7,6};
  auto session=S::start_daily(c,grant(c,1,90),{3,1<<25,18,10},terms,first,path/"versioned");
  S::Handle a{},b{},denied{};
  Fact x{},y{};
  assert(session && session->quote(0,quote(c,105),105,105,a)==B::Reserved);
  assert(session->submit(a,106,x)==B::Submitted);
  auto tail=S::successor(c,20241128).value();
  tail.price.price_ticks=tail.partitions.front().strategy.threshold_ticks=98;
  auto prepared=S::prepare(tail,grant(tail,2,110),path/"versioned-next");
  assert(prepared && session->arm(*prepared,&second));
  auto q=quote(tail,114);
  --q.ask_ticks;
  --q.bid_ticks;
  Fact old_fill{0,MemoryRouteKindV1::Fill,x.plan,1,2,701,501,0,1,99};
  test::owner_allocations=test::owner_deallocations=0;
  test::count_owner_allocations=true;
  {
    runtime::HotPathIoScopeV1 hot;
    assert(session->quote(0,q,114,114,b)==B::Reserved);
    assert(session->submit(b,115,y)==B::Submitted);
    assert(session->exposure(10)->available==8 && session->exposure(10)->held==2);
    assert(session->report(a,p.scope,old_fill,116)==B::Reported);
    assert(session->report(a,p.scope,old_fill,117)==B::Replay);
    const auto risk=session->exposure(10).value();
    assert(risk.filled==1 && risk.held==1 && risk.commission==5 && risk.used_margin==100 &&
           risk.frozen_fees==7 && risk.frozen_margin==130 && risk.available==8);
    ++q.sequence;
    q.exchange_time_ns+=5;
    q.receive_time_ns+=5;
    assert(session->quote(0,q,119,119,denied)==B::Observed && !denied.order);
    assert(!session->status(0)->isolated);
  }
  test::count_owner_allocations=false;
  assert(!test::owner_allocations && !test::owner_deallocations);
}
static void pressure(const Path& dir) {
  test::MemoryFixture f;
  Config c{{1,99,7,11},{},{5,{}},{7,99,99,11,5},95,12,32};
  BusinessPartitionV1 p{{1,10,7,99,31,90,7,42,20241128,300,20,3,7},
      f.strategy,f.reference,902,1,802,602,8,91,43,1,{}};
  p.order_capacity=p.strategy.max_sequence=3;
  c.partitions.push_back(p);
  c.active_slots=1;
  MemoryBusinessGroupV1::Replay::Funding terms{c.group,10,p.reference.currency,900,100,2};
  auto s=S::start(c,grant(c,1,90),{3,1ULL<<30,18,100},{&terms,1},dir/"busy");
  S::Handle first{},second{};
  assert(s && s->quote(0,f.quote(1),105,105,first)==B::Reserved);
  assert(s->quote(0,f.quote(2),106,106,second)==B::Observed && !second.order);
  assert(s->withdraw(first,107)==B::Withdrawn);
  assert(s->quote(0,f.quote(3),108,108,second)==B::Reserved);
  auto next=S::successor(c,20241129).value();
  auto prepared=S::prepare(next,grant(next,2,110),dir/"ready");
  assert(prepared && s->arm(*prepared) && s->advance(110));
  auto pin=s->source(first.segment);
  auto seal=std::async(std::launch::async,[&]{return pin->copy(dir/"unsent");}).get();
  pin.reset();
  assert(seal && !s->rebuild(first.segment,dir/"unsent",*seal,seal->cut.attempted,dir/"copy"));
  assert(s->withdraw(second,111)==B::Withdrawn && !s->exposure(10)->held);
}
struct Stall {
  std::binary_semaphore reached{0},resume{0};
  bool first=true;
  static int sync(void* ctx,int fd) noexcept {
    auto& gate=*static_cast<Stall*>(ctx);
    if (gate.first) {
      gate.first=false;
      gate.reached.release();
      assert(gate.resume.try_acquire_for(std::chrono::seconds(20)));
    }
    return fsync(fd);
  }
};
static void backlog(const Path& dir) {
  test::MemoryFixture f;
  Config c{{1,99,7,11},{},{5,{}},{7,99,99,11,5},95,12,32};
  BusinessPartitionV1 p{{1,10,7,99,31,90,7,42,20241128,300,20,3,7},
      f.strategy,f.reference,902,1,802,602,16,91,43,1,{}};
  p.order_capacity=p.strategy.max_sequence=6;
  c.partitions.push_back(p);
  c.active_slots=4;
  c.memory_budget_bytes=1<<20;
  using R=MemoryBusinessGroupV1::Replay;
  R::Funding terms{c.group,10,p.reference.currency,2000,100,2};
  auto start=[&](const char* name,S::Limits limits,runtime::JournalCommitIoV1 io={}) {
    return S::start(c,grant(c,1,90),limits,{&terms,1},dir/name,io);
  };
  assert(!start("invalid",{3,1<<25,18,10,3,3}));
  auto budget=start("measure",{3,1<<25,18,10});
  const auto bytes=budget->monitor(0,10)->next_bytes;
  budget.reset();
  auto limited=start("tight",{3,2*bytes-1,18,10});
  auto low=limited->monitor(0,10).value();
  assert(low.free_bytes && !low.fits_next && low.alarm==S::Alarm::Exhausted);
  limited.reset();
  // Same number of valid rows and identical scope, different owner timestamps.
  S::Handle h{},held{},other{};
  Fact order{},unused{};
  auto foreign=start("foreign",{3,1<<25,18,10});
  assert(foreign->quote(0,f.quote(1),103,103,h)==B::Reserved);
  assert(foreign->submit(h,104,order)==B::Submitted);
  auto wrong=std::async(std::launch::async,[&dir,src=foreign->source(h.segment).value()]{
    return src.copy(dir/"other");
  }).get();
  assert(wrong);
  foreign.reset();
  {
    c.memory_budget_bytes=0;
    Stall blocked;
    auto session=start("hysteresis",{3,1<<25,18,10,3,1},{&blocked,nullptr,Stall::sync});
    assert(session && session->quote(0,f.quote(1),105,105,h)==B::Reserved);
    assert(blocked.reached.try_acquire_for(std::chrono::seconds(10)));
    auto pin=session->source(h.segment).value();
    std::async(std::launch::async,[&] {
      auto seal=pin.copy(dir/"one-row").value();
      R::BudgetPool pool(1<<20);
      assert(!pin.verify(dir/"one-row",seal,seal.cut.attempted,pool));
      assert(pin.verify(dir/"one-row",seal,seal.cut.attempted,pool,1<<20));
    }).get();
    assert(session->submit(h,106,order)==B::Submitted);
    assert(session->quote(0,f.quote(2),107,107,held)==B::Reserved);
    auto sample=session->sample(0,10,200).value();
    assert(sample.pending_business==2 && sample.protecting);
    assert(session->submit(held,108,unused)==B::Refused);
    blocked.resume.release();
    for (int i=0;i<5000 && session->window(h.segment)->primary_gap;++i) usleep(1000);
    assert(!session->sample(0,10,300)->protecting);
    assert(session->submit(held,109,unused)==B::Submitted);
    c.memory_budget_bytes=1<<20;
  }
  Stall gate;
  auto s=start("paused",{3,1<<25,18,10,3,1,150},{&gate,nullptr,Stall::sync});
  assert(s && !s->sample(0,10,100)->protecting);
  assert(s->quote(0,f.quote(1),105,105,h)==B::Reserved);
  assert(s->submit(h,106,order)==B::Submitted);
  assert(gate.reached.try_acquire_for(std::chrono::seconds(10)));
  auto src=s->source(h.segment).value();
  auto forecast=s->sample(0,UINT64_MAX,300).value();
  assert(forecast.pending_business==2 && forecast.estimated_ns_to_high==100 &&
         forecast.alarm==S::Alarm::Lagging && !s->sample(0,0,299));
  auto saved=std::async(std::launch::async,[&]{
    R::BudgetPool pool(c.memory_budget_bytes);
    auto seal=src.copy(dir/"earlier").value();
    assert(!src.verify(dir/"other",*wrong,seal.cut.attempted,pool));
    return seal;
  }).get();
  // The primary is still blocked in its first sync. A cold copy set is
  // neither a primary confirmation nor a verified replay.
  const auto tip=src.progress().published;
  const std::array<Path,3> files{dir/"set-local",dir/"set-origin",dir/"set-owner"};
  assert(!src.copy_set(files,tip));
  S::Source::CopyTimings stats{};
  stats.back().bytes=1;
  assert(!src.copy_set_timed(files,tip,stats) && !stats.back().bytes);
  std::async(std::launch::async,[&] {
    // The reservation alone is a valid older prefix, not the submitted tip.
    assert(!src.copy_set({dir/"prior-a",dir/"prior-b",dir/"prior-c"},tip-1));
    assert(!src.copy_set({dir/"ahead-a",dir/"ahead-b",dir/"ahead-c"},tip+1));
    // The existing foreign file has the same scope and row count but
    // different timestamps. Failure must preserve its bytes and inode.
    assert(!src.copy_set({dir/"partial-a",dir/"other",dir/"partial-c"},tip));
    assert(runtime::verified_file_cut_v1(dir/"other")==wrong->file);
    const auto read=[](const Path& path,const runtime::VerifiedFileCutV1& pin) {
      assert(runtime::verified_file_cut_v1(path)==pin && pin.length==pin.file_size);
      std::string data(pin.length,'\0');
      assert(std::ifstream(path,std::ios::binary).read(data.data(),data.size()));
      return data;
    };
    const auto original=read(dir/"earlier",saved.file);
    const auto copies=src.copy_set(files,tip).value();
    const std::array<Path,3> measured{dir/"m-local",dir/"m-origin",dir/"m-owner"};
    const auto timed=src.copy_set_timed(measured,tip,stats).value();
    for (U i=0;i<stats.size();++i) {
      const auto& t=stats[i];
      assert(t.bytes==original.size() && t.commits && t.commits==stats.front().commits);
      assert(t.elapsed>=t.write+t.sync+t.readback && read(measured[i],timed[i].file)==original);
    }
    assert(!src.copy_set_timed({dir/"m-a",dir/"other",dir/"m-c"},tip,stats));
    for (const auto& t:stats)
      assert(!t.elapsed && !t.write && !t.sync && !t.readback && !t.bytes && !t.commits);
    assert(runtime::verified_file_cut_v1(dir/"other")==wrong->file);
    for (U i=0;i<copies.size();++i) {
      const auto& copy=copies[i];
      assert(copy.manifest==saved.manifest && copy.cut.scope==saved.cut.scope &&
             copy.cut.attempted==tip && tip==saved.cut.attempted && !copy.cut.first_loss);
      assert(copy.file.device==saved.file.device && copy.file.inode!=saved.file.inode &&
             read(files[i],copy.file)==original);
      for (U j=0;j<i;++j) assert(copy.file.inode!=copies[j].file.inode);
    }
  }).get();
  const auto paused=s->window(h.segment).value();
  assert(paused.published==tip && !paused.verified_copy && !paused.primary_confirmed &&
         paused.primary_gap==tip && !paused.receiver_ack);
  assert(paused.in_flight && paused.in_flight+paused.queued==tip);
  assert(forecast.in_flight==paused.in_flight && forecast.queued==paused.queued);
  test::owner_allocations=test::owner_deallocations=0;
  test::count_owner_allocations=true;
  {
    runtime::HotPathIoScopeV1 hot;
    assert(!s->sample(0,10,400) && !s->window(h.segment));
    assert(s->quote(0,f.quote(2),107,107,held)==B::Reserved);
    assert(s->submit(held,108,unused)==B::Refused && unused==Fact{});
    assert(s->quote(0,f.quote(3),108,108,other)==B::Observed);
    assert(s->withdraw(held,109)==B::Withdrawn);
    Fact fill{0,MemoryRouteKindV1::Fill,order.plan,1,2,701,501,0,4,99};
    assert(s->report(h,p.scope,fill,110)==B::Reported);
  }
  test::count_owner_allocations=false;
  assert(!test::owner_allocations && !test::owner_deallocations);
  assert(s->sample(0,10,400)->alarm==S::Alarm::Protecting && s->position(10,7,99)==4);
  const U through=s->window(h.segment)->published;
  auto snapshot=std::async(std::launch::async,[&] {
    R::BudgetPool pool(c.memory_budget_bytes),small(1);
    assert(!src.verify(dir/"earlier",saved,through,pool));
    assert(!src.verify(dir/"earlier",saved,saved.cut.attempted,pool));
    auto seal=src.copy(dir/"complete").value();
    auto lost=seal;
    lost.cut.first_loss=1;
    assert(!src.verify(dir/"complete",lost,through,pool));
    assert(!src.verify(dir/"complete",seal,through,small));
    auto truncated=src.copy(dir/"truncated").value();
    std::filesystem::resize_file(dir/"truncated",truncated.file.length-1);
    assert(!src.verify(dir/"truncated",truncated,through,pool));
    auto valid=src.verify(dir/"complete",seal,through,pool);
    assert(valid && valid->complete() && !pool.available());
    return seal;
  }).get();
  auto w=s->window(h.segment).value();
  // A verified copy cannot credit a stalled primary or change its staged batch.
  assert(w.in_flight==paused.in_flight && w.queued==paused.queued+w.published-tip &&
         w.queued>paused.queued && w.primary_gap==w.in_flight+w.queued);
  assert(w.published==snapshot.cut.attempted && w.primary_gap && !w.unverified_rows &&
         w.unacknowledged_rows==w.published && !w.receiver_ack);
  assert(!s->sample(0,10,500)->protecting);
  assert(s->quote(0,f.quote(4),111,111,other)==B::Reserved);
  assert(s->window(h.segment)->unverified_rows==1);
  gate.resume.release();
  for (int i=0;i<5000 && s->window(h.segment)->primary_gap;++i) usleep(1000);
  const auto drained=s->window(h.segment).value();
  assert(!drained.primary_gap && !drained.in_flight && !drained.queued);
}
// The controller and simulated counter outlive the owner process. The owner
// exits without closing its primary archive. No real endpoint is involved.
static void owner_loss(const Path& dir) {
  using R=MemoryBusinessGroupV1::Replay;
  test::MemoryFixture f;
  Config c{{1,99,7,11},{},{5,{}},{7,99,99,11,5},95,12,32};
  BusinessPartitionV1 p{{1,10,7,99,31,90,7,42,20241128,300,20,3,7},
      f.strategy,f.reference,902,1,802,602,8,91,43,1,{}};
  p.strategy.max_sequence=p.order_capacity=2;
  c.partitions.push_back(p);
  c.active_slots=2;
  c.memory_budget_bytes=1<<20;
  R::Funding funding{c.group,10,p.reference.currency,2000,100,2};
  struct Evidence { Fact command; runtime::ReplaySealV1 earlier,final; };
  static_assert(std::is_trivially_copyable_v<Evidence>);
  int pipefd[2],hold[2];
  assert(pipe(pipefd)==0 && pipe(hold)==0);
  auto child=fork();
  assert(child>=0);
  if (!child) {
    close(pipefd[0]);
    close(hold[1]);
    Stall gate;
    auto owner=S::start(c,grant(c,1,90),{3,1<<25,18,10},{&funding,1},
                        dir/"abandoned",{&gate,nullptr,Stall::sync});
    S::Handle h{};
    Evidence evidence{};
    assert(owner && owner->quote(0,f.quote(1),105,105,h)==B::Reserved);
    auto source=owner->source(h.segment).value();
    auto save=[&](const char* file) {
      return std::async(std::launch::async,[&]{return source.copy(dir/file);}).get().value();
    };
    evidence.earlier=save("before-dispatch");
    assert(owner->submit(h,106,evidence.command)==B::Submitted);
    evidence.final=save("after-dispatch");
    assert(evidence.final.cut.attempted==source.progress().published);
    assert(write(pipefd[1],&evidence,sizeof evidence)==ssize_t(sizeof evidence));
    char ch;
    // EOF means the controller exited before injecting the planned fault.
    _exit(read(hold[0],&ch,1)==0 ? 1 : 2);
  }
  close(pipefd[1]);
  close(hold[0]);
  Evidence e{};
  assert(read(pipefd[0],&e,sizeof e)==ssize_t(sizeof e));
  close(pipefd[0]);
  FencedCounterV1 venue(p.scope,p.limit,2,8);
  auto channel=venue.activate(*venue.cut(),1,0,1);
  assert(channel && venue.try_command(*channel,1,p.scope,e.command,{100,101,105,10},106)
                    ==CounterDispatchV1::Applied);
  assert(kill(child,SIGKILL)==0);
  int status{};
  assert(waitpid(child,&status,0)==child && WIFSIGNALED(status) && WTERMSIG(status)==SIGKILL);
  close(hold[1]);
  assert(venue.revoke(*channel));
  auto facts=venue.history().value();
  R::AccountCut account{funding,{e.final.cut.attempted,0,4,2000,1592,0,400,0,8},4};
  R::OrderCut order{10,7,99,902,802,100,{0,0,4,0,0,0,true,false,false,false,false,0}};
  R::PositionCut pos{10,7,99,0};
  R::Reconciliation proof{e.final,c.group.generation,p.scope.trading_day,
      {&account,1},{&pos,1},{&order,1},{&facts,1}};
  std::array receivers{&venue};
  R::BudgetPool pool(1<<22);
  std::optional<runtime::ReplaySealV1> tip;
  auto inspect=[&](const char* name,const auto& seal) {
    return S::inspect_after_loss(c,dir/name,seal,proof,receivers,[&]{return tip;},pool,18,65536);
  };
  assert(!inspect("after-dispatch",e.final));
  tip=e.final;
  assert(!inspect("before-dispatch",e.earlier));
  ++account.cash.available;
  assert(!inspect("after-dispatch",e.final));
  --account.cash.available;
  auto view=inspect("after-dispatch",e.final);
  assert(view && view->cut->external_facts==1 && view->cut->accounts[0].cash.working_lots==4);
  Fact late{0,MemoryRouteKindV1::Fill,e.command.plan,1,2,701,501,0,4,99};
  assert(venue.try_report(p.scope,late)==CounterDispatchV1::Applied);
  assert(!inspect("after-dispatch",e.final));
  assert(venue.cut()->orders==1);
}
int main() {
  char tmp[]="/tmp/continuous-XXXXXX";
  const Path path=mkdtemp(tmp);
  owner_loss(path);
  const auto cold=exercise(path,0);
  // Warm more than this segment's fill capacity. Both the initial and
  // prepared segments must still accept their first fill, including a late one.
  assert(std::filesystem::create_directory(path/"warm"));
  assert(exercise(path/"warm",96)==cold);
  versioned(path);
  pressure(path);
  backlog(path);
  std::filesystem::remove_all(path);
}
