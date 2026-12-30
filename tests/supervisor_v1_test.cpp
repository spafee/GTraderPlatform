#ifdef NDEBUG
#undef NDEBUG
#endif
#include "in_memory_execution_fixture.hpp"
#include "daily_restart_fixture_v1.hpp"
#include <semaphore>

namespace {
void mirrored_owner(const Path& dir) {
  auto c=initial();
  c.partitions[0].strategy.threshold_ticks=99;
  c.partitions[0].order_capacity=c.partitions[0].strategy.max_sequence=2;
  Segment part(c,1,first,dir);
  using Source=S::Source;
  std::array<Source::Image,3> image{};
  {
    auto owner=S::start_daily(c,part.permit,limits,part.account.terms,first,part.dir/"primary");
    assert(owner);
    const auto source=owner->source(c.group.generation).value();
    assert(source.mirror(image,0)==0);
    part.submit(*owner,part.channel,1,1,100);
    const auto untouched=image;
    assert(!std::async(std::launch::async,[&]{return source.mirror(image,0);}).get());
    assert(!source.mirror(std::span{image}.first(1),0) && !source.mirror(image,3));
    assert(image==untouched);
    {
      runtime::HotPathIoScopeV1 hot;
      assert(source.mirror(image,0)==2 && image[2]==untouched[2]);
      // A suffix update neither re-reads nor overwrites the published prefix.
      const auto saved=image;
      image[0].back()^=1;
      const auto prefix=image[0];
      image[1]={};
      assert(source.mirror(image,1)==2 && image[0]==prefix && image[1]==saved[1]);
      image[0]=saved[0];
      assert(!Source::archive_image(c,std::span{image}.first(2),part.dir/"hot"));
    }
    assert(!std::filesystem::exists(part.dir/"hot"));
    part.snapshot(*owner);
  }
  const auto original=part.local;
  part.account.cash={original.cut.attempted,0,1,opening,opening-102,0,100,0,2};
  part.account.available_lots=part.p.limit-1;
  part.position.lots=0;
  part.closed.balance={0,0,1,0,0,0,true,false,false,false,false,0};
  S::DailyCash cash{10,{1,0,0,0,100,2,opening-102}};
  S::DailyRestart plan{{c.group,day,2,200},limits,c.group,65536,{},{},0,
                       {&cash,1},{&part.position,1}};
  S::WorkingOrder query{part.order,1,0,S::QueryTerms::Original};
  plan.working={&query,1};
  R::BudgetPool pool(1<<27);
  std::vector<Venue::Channel> channels;
  const auto fresh=part.dir/"new";
  auto recover=[&](const Path& path) {
    assert(std::filesystem::create_directory(path));
    auto rows=std::span{image}.first(2);
    part.local=Source::archive_image(c,rows,path/"copy").value();
    part.origin=Source::archive_image(c,rows,path/"origin").value();
    assert(part.local.file.inode!=part.origin.file.inode &&
           part.local.file.crc32==part.origin.file.crc32 &&
           part.local.cut.attempted==original.cut.attempted);
    auto archive=part.archive();
    archive.local=path/"copy";
    archive.origin_path=path/"origin";
    archive.fresh=fresh;
    return SupervisorV1::recover_daily({&archive,1},plan,pool,[](auto,const auto&){return true;},channels);
  };
  // A changed result is sealed twice with matching checksums. Replaying
  // the original input must still reject it and preserve the actual hold.
  image[1].back()^=1;
  assert(!recover(part.dir/"altered") && channels.empty() && !std::filesystem::exists(fresh));
  assert(part.venue.cut()->reserved==1 && !part.venue.active_reserved(part.channel));
  image[1].back()^=1;
  auto restored=recover(part.dir/"intact");
  assert(restored && channels.size()==1 && part.local.file.crc32==original.file.crc32 &&
         restored->exposure(10)==cash.risk && part.venue.active_reserved(channels[0])==1);
  part.fill(*restored,210);
  assert(restored->position(10,7,99)==1 && restored->exposure(10)->held==0);
}
void independent_groups(const Path& dir) {
  // The controller declares two separately funded sessions. Both carry
  // the same instrument. A pending amendment belongs to the first only.
  auto a=initial();
  a.partitions[0].strategy.threshold_ticks=99;
  a.partitions[0].order_capacity=a.partitions[0].strategy.max_sequence=2;
  auto b=a;
  ++b.group.partition;
  auto& p=b.partitions[0];
  p.reference.book.account_id=p.strategy.account=p.scope.account_id=11;
  p.scope.venue_session_id=33;
  ++p.scope.partition_key;
  auto terms=first;
  terms.account=11;
  assert(std::filesystem::create_directory(dir/"a") && std::filesystem::create_directory(dir/"b"));
  Segment held(a,1,first,dir/"a"),clear(b,1,terms,dir/"b");
  clear.account.terms.account=clear.position.account=11;
  for (auto* part:{&held,&clear}) {
    auto owner=S::start_daily(part->config,part->permit,limits,part->account.terms,
                              part->rate,part->dir/"primary");
    assert(owner);
    part->submit(*owner,part->channel,1,1,100);
    if (part==&clear) part->fill(*owner,105);
    part->snapshot(*owner);
  }
  clear.closed.account=11;
  held.account.cash={held.origin.cut.attempted,0,1,opening,opening-102,0,100,0,2};
  held.account.available_lots=held.p.limit-1;
  held.position.lots=0;
  held.closed.balance={0,0,1,0,0,0,true,false,false,false,false,0};
  auto x=held.archive(),y=clear.archive();
  x.fresh=held.dir/"new";
  y.fresh=clear.dir/"new";
  S::DailyCash frozen{10,{1,0,0,0,100,2,opening-102}},filled{11,{0,1,2,100,0,0,opening-102}};
  S::DailyRestart left{{a.group,day,2,200},limits,a.group,65536,{},{},0,
                       {&frozen,1},{&held.position,1}};
  S::DailyRestart right{{b.group,day,2,200},limits,b.group,65536,{},{},0,
                        {&filled,1},{&clear.position,1}};
  S::WorkingOrder query{held.order,1,0,S::QueryTerms::PendingAmend};
  left.working={&query,1};
  using Group=SupervisorV1::DailyGroup;
  R::BudgetPool pool(1<<27);
  auto approved=[](auto,const auto&){return true;};
  const std::array groups{Group{{&x,1},left,approved},Group{{&y,1},right,approved}};
  auto recover=[&](bool independent=true) {
    return SupervisorV1::recover_independent(groups,pool,[&](auto items){
      return independent && items.size()==2 && items.data()==groups.data();
    });
  };
  {
    runtime::HotPathIoScopeV1 hot;
    assert(recover().empty());
  }
  assert(!held.venue.cut() && !clear.venue.cut());
  assert(recover(false).empty() && held.venue.cut() && clear.venue.cut());
  filled.account=10;
  assert(recover().empty());
  filled.account=11;
  held.closed.account=11;
  assert(recover().empty());
  held.closed.account=10;
  right.grant.scope.partition=left.grant.scope.partition;
  assert(recover().empty());
  right.grant.scope=b.group;
  y.receivers=x.receivers;
  assert(recover().empty());
  y.receivers=clear.endpoints;
  y.fresh=x.fresh;
  assert(recover().empty() && !std::filesystem::exists(x.fresh));
  y.fresh=clear.dir/"new";

  auto result=recover();
  assert(result.size()==2 && !result[0].owner && result[0].channels.empty() &&
         !std::filesystem::exists(x.fresh) && held.venue.cut()->reserved==1 &&
         result[1].owner && result[1].channels.size()==1);
  assert(held.venue.try_command(held.channel,1,held.p.scope,held.command,{},201)
         ==CounterDispatchV1::Fenced);
  // Stale credentials cannot take a second turn or revoke the new one.
  assert(recover().empty());
  clear.submit(*result[1].owner,result[1].channels.front(),2,2,210);
  clear.fill(*result[1].owner,215);
  assert(result[1].owner->position(11,7,99)==2 && held.venue.cut()->reserved==1);

  // The old authority remains dead. A fresh query permits an ordinary
  // daily recovery of just this group, preserving the original hold.
  query.terms=S::QueryTerms::Original;
  auto& retry=result[0];
  retry.owner=SupervisorV1::recover_daily({&x,1},left,pool,approved,retry.channels);
  assert(retry.owner && retry.channels.size()==1 && retry.owner->exposure(10)==frozen.risk);
  held.fill(*retry.owner,220);
  assert(retry.owner->exposure(10)->held==0 && retry.owner->position(10,7,99)==1 &&
         result[1].owner->position(11,7,99)==2);
}
}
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
  mirrored_owner(dir);
  independent_groups(dir);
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
    assert(!watch.sampled_drops());
    assert(watch.poll(true) && watch.sampled_drops()==3 && watch.poll(true) && watch.reason(Cause::Telemetry).peak==3 &&
           watch.reason(Cause::Telemetry).samples==1 && watch.reason(Cause::Disk).events==1);
    watch.telemetry_drops(4);
    assert(watch.sampled_drops()==3 && !watch.reason(Cause::Telemetry).active);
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
