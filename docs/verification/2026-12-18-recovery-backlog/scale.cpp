#ifdef NDEBUG
#undef NDEBUG
#endif
#include "in_memory_execution_fixture.hpp"
#include <gtrader/execution_projection/counter_recovery_v1.hpp>
#include <gtrader/execution_projection/leased_counter_v1.hpp>
#include <algorithm>
#include <gtrader/execution_projection/memory_sidecar_v1.hpp>
#include <array>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <signal.h>
#include <unistd.h>
using namespace gtrader;
using namespace execution_projection;
using W=std::uint64_t;
using Clock=std::chrono::steady_clock;
using Fact=MemoryRouteFactV1;
using Kind=MemoryRouteKindV1;
using Status=InMemoryExecutionStatusV1;
using D=CounterDispatchV1;
using Entry=CounterStrategyInstanceV1;
using Recovery=MemoryRecoveryV1;
static W execution_key(const std::string& s) {
  W id{};
  for (unsigned char c:s) id=id*256+c;
  return id;
}
template<class T> constexpr bool indexed=requires(const T& instance){ instance.queued(); };
template<class T> W queued(const T& owner) {
  if constexpr(indexed<T>) return owner.queued();
  else return owner.pending();
}
int main(int argc,char** argv) {
  assert(argc==3);
  const W n=std::stoull(argv[1]),backlog=std::stoull(argv[2]);
  assert(n && n%2==0 && n<=65534 && backlog>=5);
  const W capacity=n+1,filled=n/2,working=n-filled,need=(indexed<InMemoryExecutionV1>?0:2*n)+3*working;
  test::MemoryFixture f;
  f.strategy.max_sequence=capacity+1;
  f.strategy.lots=1;
  const auto side=contracts::Side::Buy;
  const MemoryScopeV1 scope{1,10,7,99,31,90,7,42,20241128,300,20,3,7};
  const CounterReferenceRangeV1 range{scope,5,100000000000ULL,capacity,capacity+1,100000,902,1,802,86,2,true};
  std::vector<oms::Order> orders(capacity);
  std::vector<InMemoryExecutionSlotV1> slots(capacity);
  for (W i=0;i<capacity;++i) {
    orders[i]={1,902+i,1,10,7,99,8,side};
    slots[i]={100000+i,0,0,902+i,1,802+i,86+i};
  }
  const std::array entries{Entry{11,101,4},Entry{17,202,9}};
  const auto directory=CounterStrategyDirectoryV1::make(range,3,7,entries,slots);
  assert(directory);
  char path[]="/tmp/receiver-scale-XXXXXX";
  assert(::mkdtemp(path));
  const LeasedCounterConfigV1 config{std::filesystem::path(path)/"receiver",scope,capacity,55,directory};
  const auto id=LeasedCounterV1::provision(config).value();
  auto reference=[&](W index){return range.first_ref+index*2+index%2;};
  int fd[2];
  assert(!::socketpair(AF_UNIX,SOCK_STREAM,0,fd));
  const auto child=::fork();
  assert(child>=0);
  if (!child) {
    ::close(fd[0]);
    LeasedCounterV1 prior(config,id,capacity,capacity*5);
    const auto old=prior.activate(prior.cut().value(),0,51,0);
    assert(old);
    for (W i=0;i<n;++i) {
      Fact order{0,Kind::Submit,{86+i,100+i,1,10,902+i,1,802+i,7,99,1,i+1,side,100,31},1+i,0,100000+i,0,0,1};
      W original{};
      assert(prior.try_command(*old,1,scope,order,reference(i),original)==D::Applied && original==reference(i));
      Fact report{0,Kind::Accepted,order.plan,i+1,i+2,300000+i};
      if (i%2) {
        report.kind=Kind::Fill;
        report.lots=1;report.price_ticks=99;report.execution_id=execution_key(std::to_string(i+1));
      }
      assert(prior.try_report(scope,report)==D::Applied);
    }
    assert(::write(fd[1],"R",1)==1);
    char msg{};
    assert(::read(fd[1],&msg,1)==0);
    ::_exit(2);
  }
  ::close(fd[1]);
  char c{};
  assert(::read(fd[0],&c,1)==1 && c=='R');
  const auto start=Clock::now();
  assert(!::kill(child,SIGKILL));
  int status{};
  assert(::waitpid(child,&status,0)==child && WIFSIGNALED(status) && WTERMSIG(status)==SIGKILL);
  ::close(fd[0]);
  CounterAuthorityV1 a;
  a.scope=scope;a.strategy=f.strategy;
  a.account={"sim","account","unit","exchange","contract","cash","USD","futures",20241128};
  a.reference=f.reference;a.retired_epoch=42;a.exclusive_epoch=43;a.config_version=5;
  a.parent_orders=a.unsettled_adjustments=a.missing_originals=0;
  a.old_sender_isolated=a.exclusive=a.final_cut=a.zero_opening=true;
  a.cut=204;a.last_quote=n;a.quote_barrier=n+100;
  a.query_requests={11,12,13,14};
  a.request_count=a.order_count=n;a.trade_count=filled;
  a.max_lots=capacity;a.margin_per_lot=10;a.fee_per_lot=1;a.opening_balance=11*n+44;
  a.login={3,7,20241128,"sim",std::to_string(reference(n-1))};
  a.strategy_directory=directory;
  a.issued_strategy_binding=directory->binding();
  a.enumerated.emplace(CounterEnumerationV1{range,3,7,a.cut,11,12,true,true,true,{}});
  a.receiver_restart.emplace(CounterAuthorityV1::ReceiverRestart{id.device,id.inode,55,1,52,true});
  CounterSnapshotV1 q;
  q.login=a.login;q.account=a.account;
  q.ends={{{11,204,true,0},{12,204,true,0},{13,204,true,0},{14,204,true,0}}};
  q.position=CounterPositionV1{filled,0,0,0,0,0,10*filled,10*working};
  q.funds=CounterFundsV1{a.opening_balance-filled,44,10*filled,10*working,0,working,filled};
  for (W j=n;j>0;--j) {
    const W i=j-1,done=i%2;
    const auto venue=std::to_string(j);
    const auto ref=std::to_string(reference(i));
    const auto state=done?CounterOrderStatusV1::Filled:CounterOrderStatusV1::Working;
    q.orders.push_back({{3,7,ref},venue,side,100,1,done,1-done,state,true,true});
    if (done) q.trades.push_back({venue,ref,venue,side,1,99,true});
  }
  InMemoryExecutionV1 owner(f.scope,capacity,f.stream,31,f.initial,orders,slots,backlog,
      f.strategy,f.reference,MemoryProtectionV1{20241128,0,0,5});
  CounterSendFenceV1 issuer(scope,42);
  CounterRecoveryV1 claim(a,issuer);
  LeasedCounterV1 end(config,id,capacity,capacity*5);
  const auto before=Clock::now();
  const auto result=claim.restore(owner,q,nullptr,nullptr,&end);
  const auto ready=Clock::now();
  W pending=owner.pending(),credits=owner.protected_slots(),physical=queued(owner),verified=0;
  long long sent_us=-1;
  const auto us=[](auto t){return static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(t).count());};
  if (backlog<need) {
    assert(result==Recovery::Capacity && !owner.healthy() && !claim.receiver_permit() && !claim.recovered_channel());
    assert(pending==0 && credits==0);
  } else {
    assert(result==Recovery::Ready && claim.receiver_permit() && claim.recovered_channel());
    assert(owner.position_lots()==static_cast<std::int64_t>(filled) && owner.reserved_lots()==working);
    assert(!owner.delivered() && pending==2*n && credits==3*working);
    for (W j=0;j<n;++j) {
      const auto& row=q.orders[j];
      assert(claim.strategy_for_order(q.account,row.client,row.order_sys_id)==entries[(n-1-j)%2]);
    }
    for (const auto& t:q.trades) {
      assert(claim.replay_fill(owner,q.account,t)==Status::Replay);
      assert(claim.strategy_for_trade(q.account,t)==entries[1]);
    }
    Fact next{};
    const CounterStrategyInputV1 strategy{0,entries[0]};
    assert(owner.try_route(f.quote(n),104+n,next,strategy)==Status::Unavailable);
    assert(physical==(indexed<InMemoryExecutionV1> ? 0 : 2*n));
    assert(owner.throttled()==(2*n>=backlog));
    const bool can_send=backlog>=need+5 && backlog>2*n;
    const auto outcome=owner.try_route(f.quote(n+1),105+n,next,strategy);
    if (can_send) assert(outcome==Status::HandedOff && next.plan.order_id==902+n);
    else {
      assert(outcome==Status::Backpressure && next==Fact{});
      assert(owner.try_cancel(86,900001,next)==Status::CancelRequested);
    }
    const auto& channel=*claim.recovered_channel();
    std::thread worker([&]{
      assert(end.bind_receiver(claim.receiver_permit()));
      Fact item{};
      W original{};
      assert(end.try_receive(channel,2,item,original)==D::Applied && item==next);
      assert(original==reference(can_send ? n : 0));
      if (can_send) sent_us=us(Clock::now()-start);
      assert(end.try_receive(channel,2,item,original)==D::Busy);
    });
    worker.join();
    assert(owner.retire_gateway() && end.revoke(channel) && !owner.delivered());
    auto cut=end.cut().value();
    assert(cut.orders==n+can_send && cut.facts==2*n+1 && !cut.isolated);
    if (std::getenv("VERIFY_ALL")) {
      const auto file=std::filesystem::path(path)/"facts";
      std::thread writer([&] {
        MemorySidecarV1 log(file,scope,MemorySidecarOpenModeV1::CreateNew);
        while (owner.pending())
          assert(log.consume_batch(owner,31)==MemorySidecarStepV1::Stored);
      });
      writer.join();
      assert(owner.delivered()==2*n+1 && !queued(owner) && !owner.throttled());
      MemorySidecarV1 saved(file,scope,MemorySidecarOpenModeV1::RecoverExisting);
      const auto facts=saved.facts();
      assert(saved.healthy() && facts.size()==owner.delivered());
      for (W i=0;i<n;++i) {
        Fact order{2*i+1,Kind::Submit,{86+i,100+i,1,10,902+i,1,802+i,7,99,1,i+1,side,100,31},1+i,0,100000+i,0,0,1};
        Fact report{2*i+2,Kind::Accepted,order.plan,i+1,i+2,UINT64_MAX-i};
        if (i%2) {
          report.kind=Kind::Fill;
          report.lots=1;report.price_ticks=99;report.execution_id=execution_key(std::to_string(i+1));
        }
        assert(facts[2*i]==order && facts[2*i+1]==report);
      }
      next.delivery_sequence=2*n+1;
      assert(facts.back()==next);
      verified=facts.size();
    }
  }
  struct rusage usage{};
  assert(!::getrusage(RUSAGE_SELF,&usage));
  std::printf("%llu,%llu,%llu,%u,%llu,%llu,%lld,%lld,%lld,%ld,%llu,%llu\n",
    (unsigned long long)n,(unsigned long long)backlog,(unsigned long long)need,(unsigned)result,
    (unsigned long long)pending,(unsigned long long)credits,us(ready-before),us(ready-start),sent_us,usage.ru_maxrss,(unsigned long long)physical,(unsigned long long)verified);
  std::filesystem::remove_all(path);
}
