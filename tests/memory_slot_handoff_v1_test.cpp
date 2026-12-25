#ifdef NDEBUG
#undef NDEBUG
#endif
#include "in_memory_execution_fixture.hpp"
#include <gtrader/execution_projection/counter_recovery_v1.hpp>
#include <gtrader/execution_projection/memory_sidecar_v1.hpp>
#include <atomic>
#include <cassert>
#include <cstdlib>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <filesystem>
#include <semaphore>
#include <string>
#include <string_view>
#include <vector>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace {
using namespace gtrader;
using namespace execution_projection;
using Fact=MemoryRouteFactV1;
using Status=InMemoryExecutionStatusV1;
using Recovery=MemoryRecoveryV1;
using Kind=MemoryRouteKindV1;
using Clock=std::chrono::steady_clock;
constexpr auto buy=contracts::Side::Buy;
constexpr MemoryScopeV1 scope{1,10,7,99,31,90,7,42,20241128,300,20,3,7};
constexpr CounterQueryScopeV1 account{1,10,7,99,20241128,31,90,7,42};
constexpr std::size_t full=65536;

struct Fixture : test::MemoryFixture {
  std::size_t prior;
  explicit Fixture(std::size_t n):prior(n) {
    strategy.lots=1;
    strategy.max_sequence=n+4;
  }
  auto make_session(std::size_t n,std::size_t retained) const {
    std::vector<oms::Order> orders(n);
    std::vector<InMemoryExecutionSlotV1> slots(n);
    for (std::size_t i=0;i<n;++i) {
      orders[i]={1,902+i,1,10,7,99,8,buy};
      slots[i]={301+i,0,0,902+i,1,802+i,86+i};
    }
    MemoryProtectionV1 policy{20241128,0,0,5};
    policy.retained_slots=retained;
    return InMemoryExecutionV1(this->scope,prior+2,stream,31,initial,orders,slots,
                              retained ? 4099 : 2*n+8,strategy,reference,policy);
  }
};

// Observations copied from the simulated venue before killing the sender.
// The issuer separately fixed the layout before the first trade.
struct Observed {
  std::uint64_t order,execution,lots;
  std::int64_t price;
};
std::uint64_t trade_id(std::size_t i) {
  std::uint64_t value=0;
  for (const auto c:"T"+std::to_string(i)) value=(value<<8)|static_cast<unsigned char>(c);
  return value;
}

void old_sender(const Fixture& f,int fd) {
  ::alarm(60);
  const auto n=f.prior;
  auto owner=f.make_session(n,0);
  SimulatedCounterV1 empty(scope,n+2,1,1),venue(scope,n+2,n,5*n);
  assert(empty.fence_and_close({0,0,1,0,account}));
  assert(owner.start_empty(empty,99)==Recovery::Ready);
  const auto permit=owner.bind_gateway(venue);
  assert(permit);
  Fact request{},fill{};
  std::atomic<std::size_t> sent{},received{};
  std::thread receiver([&] {
    assert(venue.bind_receiver(permit));
    for (std::size_t i=1;i<=n;++i) {
      while (sent.load()!=i) {}
      Fact got{};
      assert(venue.try_receive(105+i,got)==SimulatedCounterV1::Receive::Accepted && got==request);
      assert(got.plan.order_id==901+i && got.plan.lots==1 && got.plan.limit_price_ticks==100);
      fill={0,Kind::Fill,got.plan,i,1+i,1000000+i,trade_id(i),0,1,99};
      assert(venue.record(scope,fill));
      received.store(i);
    }
  });
  for (std::size_t i=1;i<=n;++i) {
    assert(owner.try_route(f.quote(i),104+i,request)==Status::HandedOff);
    sent.store(i);
    while (received.load()!=i) {}
    assert(owner.try_report(scope,fill)==Status::ReportApplied);
  }
  receiver.join();
  assert(owner.remaining_order_slots()==0);
  assert(owner.try_route(f.quote(n+1),105+n,request)==Status::SlotsExhausted);
  assert(owner.pending()==2*n && !owner.delivered() && venue.orders().size()==n);
  for (const auto& event:venue.facts()) {
    if (event.kind!=Kind::Fill) continue;
    const Observed row{event.plan.order_id,event.execution_id,event.lots,event.price_ticks};
    assert(::write(fd,&row,sizeof row)==sizeof row);
  }
  for (;;) ::pause();
}

enum class Fault { None, MissingOrder, NoFence, ShortHistory, ChangedIdentity };

void handoff(const Fixture& f,Fault fault=Fault::None) {
  const auto n=f.prior;
  CounterAuthorityV1 a;
  a.scope=scope;
  a.account={"sim","account","unit","exchange","contract","cash","USD","futures",20241128};
  a.strategy=f.strategy;
  a.reference=f.reference;
  a.config_version=5;
  a.login={21,52,20241128,"sim",std::to_string(n)};
  a.parent_orders=a.unsettled_adjustments=a.missing_originals=0;
  a.cut=204;
  a.retired_epoch=42;
  a.exclusive_epoch=43;
  a.query_requests={11,12,13,14};
  a.request_count=a.order_count=a.trade_count=a.last_quote=n;
  a.quote_barrier=n+100;
  a.receiver_barrier_ns=n+105;
  a.max_lots=n+2;
  a.required_settlement={20241127,17,0};
  a.opening={a.account,{20241127,17,0},11*(n+2),true,true};
  a.margin_per_lot=10;
  a.fee_per_lot=1;
  for (std::size_t i=0;i<n;++i)
    a.requests.push_back({{3,7,std::to_string(i+1)},301+i,902+i,1,802+i,86+i,i+1,0});
  int pipefd[2]{};
  assert(::pipe(pipefd)==0);
  const auto pid=::fork();
  assert(pid>=0);
  if (!pid) {
    ::close(pipefd[0]);
    old_sender(f,pipefd[1]);
    ::_exit(1);
  }
  ::close(pipefd[1]);
  CounterSnapshotV1 q;
  q.account=a.account;
  q.login=a.login;
  for (std::size_t i=0;i<n;++i) {
    Observed row{};
    assert(::read(pipefd[0],&row,sizeof row)==sizeof row && row.order==902+i &&
           row.execution==trade_id(i+1) && row.lots==1 && row.price==99);
    const auto ref=std::to_string(row.order-901);
    q.orders.push_back({{3,7,ref},"E"+ref,buy,100,1,1,0,CounterOrderStatusV1::Filled,true,true});
    q.trades.push_back({"E"+ref,ref,"T"+ref,buy,1,99,true});
  }
  ::close(pipefd[0]);
  const auto start=Clock::now();
  assert(::kill(pid,SIGKILL)==0);
  int status{};
  assert(::waitpid(pid,&status,0)==pid && WIFSIGNALED(status) && WTERMSIG(status)==SIGKILL);
  a.old_sender_isolated=a.exclusive=a.final_cut=true;
  q.ends={{{11,204,true,0},{12,204,true,0},{13,204,true,0},{14,204,true,0}}};
  q.position=CounterPositionV1{n,0,0,0,0,0,10*n,0};
  q.funds=CounterFundsV1{10*n+22,22,10*n,0,0,0,n};
  if (fault==Fault::MissingOrder) q.orders.pop_back();
  if (fault==Fault::NoFence) a.old_sender_isolated=false;
  if (fault==Fault::ChangedIdentity) ++a.requests.back().reservation_id;
  auto next=f.make_session(n+2,fault==Fault::ShortHistory ? n+1 : n);
  assert(next.healthy());
  SimulatedCounterV1 gateway(scope,n+2,n+2,5*(n+2));
  CounterSendFenceV1 sender(scope,42,CounterSendFenceV1::OriginalIssuer{});
  CounterRecoveryV1 claim(a,sender);
  const auto result=claim.restore(next,q,nullptr,&gateway);
  if (fault!=Fault::None) {
    assert(result==(fault==Fault::ChangedIdentity ? Recovery::StateMismatch : Recovery::Incomplete));
    assert(!claim.receiver_permit() && !next.remaining_order_slots() && !next.healthy());
    Fact blocked{};
    assert(next.try_route(f.quote(n+1),105+n,blocked)!=Status::HandedOff && blocked==Fact{});
    return;
  }
  assert(result==Recovery::Ready && claim.receiver_permit() && next.remaining_order_slots()==2);
  if (n!=full) {
    auto rival=f.make_session(n+2,n);
    SimulatedCounterV1 other(scope,n+2,n+2,5*(n+2));
    CounterRecoveryV1 duplicate(a,sender);
    assert(duplicate.restore(rival,q,nullptr,&other)==Recovery::Claimed);
    assert(!duplicate.receiver_permit() && !rival.remaining_order_slots());
  }
  assert(next.position_lots()==static_cast<std::int64_t>(n) && next.pending()==2*n);
  assert(claim.replay_fill(next,q.account,q.trades.back())==Status::Replay);
  Fact request{};
  assert(next.try_route(f.quote(n),104+n,request)==Status::Unavailable);
  assert(!next.delivered() && !next.throttled());
  assert(next.try_route(f.quote(n+1),105+n,request)==Status::HandedOff);
  assert(next.remaining_order_slots()==1);
  assert(request.plan.order_id==902+n && request.plan.plan_id==86+n &&
         request.plan.risk_token==n+1 && request.quote_sequence==n+1);
  Fact fill{};
  Clock::time_point accepted;
  std::thread receiver([&] {
    assert(gateway.bind_receiver(claim.receiver_permit()));
    Fact item{};
    assert(gateway.try_receive(n+106,item)==SimulatedCounterV1::Receive::Accepted && item==request);
    accepted=Clock::now();
    fill={0,Kind::Fill,item.plan,n+1,n+2,3000000,4000000,0,1,99};
    assert(gateway.record(scope,fill));
  });
  receiver.join();
  assert(next.try_report(scope,fill)==Status::ReportApplied);
  assert(next.try_report(scope,fill)==Status::Replay);
  assert(next.position_lots()==static_cast<std::int64_t>(n+1) && next.reserved_lots()==0);
  assert(next.retire_gateway() && gateway.orders().size()==n+1);
  assert(!next.delivered() && next.pending()==2*n+2);
  char dir[]="/tmp/gt-handoff-XXXXXX";
  assert(::mkdtemp(dir));
  auto path=std::filesystem::path(dir)/"facts";
  std::thread storage([&] {
    MemorySidecarV1 writer(path,scope,MemorySidecarOpenModeV1::CreateNew);
    while (next.pending())
      assert(writer.consume_batch(next,32)==MemorySidecarStepV1::Stored);
    assert(writer.healthy());
  });
  storage.join();
  assert(next.delivered()==2*n+2);
  MemorySidecarV1 reopened(path,scope,MemorySidecarOpenModeV1::RecoverExisting);
  assert(reopened.healthy() && reopened.facts().size()==2*n+2);
  for (std::size_t i=0;i<2*n+2;++i) {
    auto expected=gateway.facts()[i];
    expected.delivery_sequence=i+1;
    assert(reopened.facts()[i]==expected);
  }
  std::filesystem::remove_all(dir);
  const auto ns=[](Clock::time_point point) {
    return static_cast<long long>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(point.time_since_epoch()).count());
  };
  std::printf("prior=%zu next=%llu fault_ns=%lld received_ns=%lld kill_to_accept_us=%lld\n",n,
      static_cast<unsigned long long>(request.plan.order_id),ns(start),ns(accepted),
      static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(accepted-start).count()));
}
}

int main(int argc,char** argv) {
  ::alarm(90);
  if (argc==2 && std::string_view(argv[1])=="--full") handoff(Fixture(full));
  else {
    assert(argc==1);
    Fixture f(2);
    assert(!f.make_session(2,2).healthy());
    // Reject an unaddressable request without constructing a vector that size.
    assert(!f.make_session(2,maximum_daily_order_slots_v1+1).healthy());
    assert(!f.make_session(2,maximum_daily_order_slots_v1+2).healthy());
    auto cold=f.make_session(4,2);
    SimulatedCounterV1 empty(scope,4,1,1);
    assert(empty.fence_and_close({0,0,1,0,account}));
    assert(cold.start_empty(empty,99)==Recovery::Incomplete);
    assert(!cold.remaining_order_slots());
    // Private records alone cannot activate the additional slots, even
    // with an exact local prefix and complete simulated venue coverage.
    auto old=f.make_session(2,0);
    SimulatedCounterV1 origin(scope,4,1,1),venue(scope,4,2,4);
    assert(origin.fence_and_close({0,0,1,0,account}));
    assert(old.start_empty(origin,99)==Recovery::Ready);
    std::array<CounterOrderQueryV1,2> rows{};
    char dir[]="/tmp/gt-local-proof-XXXXXX";
    assert(::mkdtemp(dir));
    {
      MemorySidecarV1 store(std::filesystem::path(dir)/"prior",scope,MemorySidecarOpenModeV1::CreateNew);
      for (std::size_t i=0;i<2;++i) {
        Fact sent{};
        assert(old.try_route(f.quote(i+1),105+i,sent)==Status::HandedOff);
        Fact fill{0,Kind::Fill,sent.plan,i+1,i+2,1000000+i,trade_id(i+1),0,1,99};
        assert(old.try_report(scope,fill)==Status::ReportApplied);
        assert(venue.record(scope,sent) && venue.record(scope,fill));
        rows[i]={902+i,buy,100,1,1,0,CounterOrderStatusV1::Filled};
        sent.delivery_sequence=2*i+1;
        fill.delivery_sequence=2*i+2;
        assert(store.append(sent) && store.append(fill));
      }
      assert(venue.fence_and_close({2,4,3,2,account},rows));
      assert(store.restore_owner(cold,venue,102,2)==Recovery::Incomplete);
      assert(!cold.remaining_order_slots() && !cold.bind_gateway(venue));
    }
    std::filesystem::remove_all(dir);
    for (auto fault:{Fault::MissingOrder,Fault::NoFence,Fault::ShortHistory,Fault::ChangedIdentity})
      handoff(f,fault);
    handoff(f);
  }
}
