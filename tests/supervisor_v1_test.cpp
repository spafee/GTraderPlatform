#ifdef NDEBUG
#undef NDEBUG
#endif
#include "in_memory_execution_fixture.hpp"
#include <gtrader/execution_projection/continuous_trading_v1.hpp>
#include <future>
#include <semaphore>
using namespace gtrader;
using Path=std::filesystem::path;
using namespace execution_projection;
using S=ContinuousTradingV1;
using B=BusinessStepV1;
using U=std::uint64_t;
using Fact=MemoryRouteFactV1;
using Config=BusinessGroupConfigV1;
#include "../applications/continuous_sim/supervisor_v1.hpp"
int main() {
  using Cause=SupervisorV1::Cause;
  SupervisorV1::Measurement measurement;
  measurement.sample(2,10);
  measurement.sample(5,14);
  measurement.sample(0,20);
  measurement.sample(1,25);
  assert(measurement.samples==3 && measurement.events==2 && measurement.duration_ns==10 &&
         measurement.peak==5 && measurement.last_recovery_ns==10 && measurement.active);
  char tmp[]="/tmp/supervisor-XXXXXX";
  const Path dir=mkdtemp(tmp);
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
  S::Limits limits{3,1<<25,18,10};
  S::Permit grant{c.group,p.scope.trading_day,1,90};
  S::Handle h{};
  {
    auto s=S::start(c,grant,limits,{&funding,1},dir/"low");
    SupervisorV1 watch(*s,dir,{1,100,100,1,UINT64_MAX});
    assert(watch.poll(true) && watch.blocked() && watch.warnings());
    assert(watch.reason(Cause::Disk).events==1 && !watch.reason(Cause::Writer).samples);
    watch.telemetry_drops(3);
    assert(watch.poll(true) && watch.poll(true) && watch.reason(Cause::Telemetry).peak==3 &&
           watch.reason(Cause::Telemetry).samples==1 && watch.reason(Cause::Disk).events==1);
    assert(s->quote(0,f.quote(1),105,105,h)!=B::Reserved);
  }
  {
    // Launch failure must not end the observed primary stall. A retry is a
    // second attempt within one event until the writer actually progresses.
    using namespace std::chrono_literals;
    struct Pause {
      std::binary_semaphore entered{0},resume{0};
      bool first=true;
    } pause;
    auto s=S::start(c,grant,limits,{&funding,1},dir/"stalled",
        {&pause,nullptr,[](void* p,int fd) noexcept {
          auto& hold=*static_cast<Pause*>(p);
          if (hold.first) {
            hold.first=false;
            hold.entered.release();
            assert(hold.resume.try_acquire_for(10s));
          }
          return ::fsync(fd);
        }});
    SupervisorV1 watch(*s,dir,{1,5000,30,2,1});
    assert(s->quote(0,f.quote(1),105,105,h)==B::Reserved && pause.entered.try_acquire_for(5s));
    auto retry=[](U,const Path&) {return false;};
    assert(watch.poll(true,retry));
    std::this_thread::sleep_for(40ms);
    assert(watch.poll(true,retry) && watch.failures()==1 && watch.reason(Cause::Stalled).active);
    assert(watch.poll(true,retry) && watch.reason(Cause::Stalled).active);
    std::this_thread::sleep_for(40ms);
    assert(watch.poll(true,retry) && watch.failures()==2 && watch.reason(Cause::Stalled).events==1);
    pause.resume.release();
    for (int i=0;i<5000 && s->window(h.segment)->primary_gap;++i) std::this_thread::sleep_for(1ms);
    assert(watch.poll(true,retry) && !watch.reason(Cause::Stalled).active &&
           watch.reason(Cause::Stalled).last_recovery_ns>=30000000);
  }
  FencedCounterV1 venue(p.scope,p.limit,4,16);
  auto channel=venue.activate(*venue.cut(),1,0,1);
  R::BudgetPool pool(1<<22);
  runtime::ReplaySealV1 seal{},owner_tip{};
  {
    c.active_slots=1;
    auto s=S::start(c,grant,limits,{&funding,1},dir/"primary",
        {nullptr,nullptr,[](void*,int) noexcept {return -1;}});
    SupervisorV1 watch(*s,dir,{1,200,20,2,1});
    assert(s->quote(0,f.quote(1),105,105,h)==B::Reserved);
    auto until=[&](auto predicate) {
      for (int i=0;i<5000;++i) {
        if (predicate()) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      assert(false);
    };
    until([&]{return watch.blocked();});
    Fact command{};
    assert(s->submit(h,106,command)!=B::Submitted);
    until([&]{assert(watch.poll(true));return watch.switches() && !watch.blocked();});
    assert(watch.reason(Cause::Writer).active && watch.reason(Cause::Capacity).active &&
           s->monitor(0,1)->fits_next);
    assert(s->submit(h,107,command)==B::Submitted);
    assert(venue.try_command(*channel,1,p.scope,command,{100,101,105,10},107)==CounterDispatchV1::Applied);
    Fact fill{0,MemoryRouteKindV1::Fill,command.plan,1,2,701,501,0,4,99};
    assert(venue.try_report(p.scope,fill)==CounterDispatchV1::Applied);
    assert(s->report(h,p.scope,fill,108)==B::Reported);
    auto pin=s->source(h.segment).value();
    std::async(std::launch::async,[&]{
      auto first=pin.copy(dir/"transient").value();
      assert(pin.verify(dir/"transient",first,first.cut.attempted,pool));
      owner_tip=pin.copy(dir/"independent").value();
      seal=pin.copy(dir/"retained").value();
    }).get();
    assert(watch.poll(true) && s->window(h.segment)->verified_copy);
    std::filesystem::remove(dir/"transient");
    until([&]{auto w=s->window(h.segment).value();
      return w.copy_lost && !w.verified_copy && w.backup_confirmed==w.published;});
    assert(watch.switches()==1 && watch.reason(Cause::Writer).events &&
           watch.reason(Cause::Standby).events && !watch.reason(Cause::Disk).events);
  }
  R::AccountCut account{funding,{seal.cut.attempted,4,0,1992,1592,400,0,8,0},8};
  R::OrderCut order{10,7,99,902,802,100,{0,4,0,396,0,4,true,false,false,false,false,0}};
  R::PositionCut pos{10,7,99,4};
  R::Reconciliation proof{seal,c.group.generation,p.scope.trading_day,
      {&account,1},{&pos,1},{&order,1},{}};
  std::array receivers{&venue};
  std::vector<FencedCounterV1::Channel> next;
  S::Restart plan{{c.group,p.scope.trading_day,2,110},limits,c.group,dir/"new",65536};
  std::optional<runtime::ReplaySealV1> tip;
  auto recover=[&]{return SupervisorV1::recover(c,dir/"retained",seal,proof,receivers,
        {&*channel,1},[&]{return tip;},pool,plan,next);};
  assert(!recover() && venue.cut() && next.empty());
  tip=seal;
  assert(!recover() && venue.cut() && next.empty());
  proof.origin=owner_tip;
  assert(!recover() && venue.cut() && next.empty());
  tip=owner_tip;
  ++account.cash.available;
  assert(!recover() && venue.cut() && next.empty());
  --account.cash.available;
  auto restored=recover();
  assert(restored && next.size()==1 && restored->position(10,7,99)==4 &&
         restored->exposure(10)->available==1592);
  auto q=f.quote(2);
  q.exchange_time_ns=111;
  q.receive_time_ns=112;
  assert(restored->quote(0,q,113,113,h)==B::Reserved);
  Fact command{};
  assert(restored->submit(h,114,command)==B::Submitted);
  assert(venue.try_command(next[0],2,p.scope,command,{111,112,113,10},114)==CounterDispatchV1::Applied);
  restored.reset();
  std::filesystem::remove_all(dir);
}
