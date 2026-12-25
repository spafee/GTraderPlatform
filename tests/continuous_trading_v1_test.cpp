#ifdef NDEBUG
#undef NDEBUG
#endif
#include "in_memory_execution_fixture.hpp"
#include <gtrader/execution_projection/continuous_trading_v1.hpp>
#include <future>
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
int main() {
  char tmp[]="/tmp/continuous-XXXXXX";
  const Path path=mkdtemp(tmp);
  exercise(path);
  pressure(path);
  std::filesystem::remove_all(path);
}
