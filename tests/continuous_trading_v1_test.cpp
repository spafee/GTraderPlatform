#ifdef NDEBUG
#undef NDEBUG
#endif
#include "in_memory_execution_fixture.hpp"
#include <gtrader/execution_projection/continuous_trading_v1.hpp>
#include <future>
#include <semaphore>
#include <unistd.h>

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
static void exercise(const Path& path) {
  test::MemoryFixture f;
  Config a{{1,99,7,11},{},{5,{}},{7,99,99,11,5},95,12,32};
  BusinessPartitionV1 p{{1,10,7,99,31,90,7,42,20241128,300,20,3,7},
      f.strategy,f.reference,902,1,802,602,8,91,43,1,{}};
  p.order_capacity=p.strategy.max_sequence=1;
  a.partitions.push_back(p);
  a.active_slots=2;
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
  arm(b,2,110);
  assert(!s->advance(109) && !s->disarm(110));
  auto q=quote(b,114);
  test::owner_allocations=test::owner_deallocations=0;
  test::count_owner_allocations=true;
  {
    runtime::HotPathIoScopeV1 hot;
    assert(s->quote(0,q,114,114,second)==B::Reserved);
    assert(s->submit(first,115,z)==B::Refused);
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
  assert(!s->window(h.segment)->verified_copy);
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
  assert(w.published==snapshot.cut.attempted && w.primary_gap && !w.unverified_rows &&
         w.unacknowledged_rows==w.published && !w.receiver_ack);
  assert(!s->sample(0,10,500)->protecting);
  assert(s->quote(0,f.quote(4),111,111,other)==B::Reserved);
  assert(s->window(h.segment)->unverified_rows==1);
  gate.resume.release();
  for (int i=0;i<5000 && s->window(h.segment)->primary_gap;++i) usleep(1000);
  assert(!s->window(h.segment)->primary_gap);
}
int main() {
  char tmp[]="/tmp/continuous-XXXXXX";
  const Path path=mkdtemp(tmp);
  exercise(path);
  pressure(path);
  backlog(path);
  std::filesystem::remove_all(path);
}
