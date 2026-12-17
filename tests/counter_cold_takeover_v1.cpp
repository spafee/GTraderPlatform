#ifdef NDEBUG
#undef NDEBUG
#endif
#include "in_memory_execution_fixture.hpp"
#include <gtrader/execution_projection/counter_recovery_v1.hpp>
#include <gtrader/execution_projection/memory_sidecar_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <algorithm>
#include <array>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace {
using namespace gtrader;
using namespace execution_projection;
using Word=std::uint64_t;
using Fact=MemoryRouteFactV1;
using Kind=MemoryRouteKindV1;
using State=CounterOrderStatusV1;
using Status=InMemoryExecutionStatusV1;
using Result=MemoryRecoveryV1;
constexpr auto buy=contracts::Side::Buy;
constexpr MemoryScopeV1 scope{1,10,7,99,31,90,7,42,20241128,300,20,3,7};
constexpr CounterQueryScopeV1 account{1,10,7,99,20241128,31,90,7,42};
constexpr CounterReferenceRangeV1 range{scope,5,100000000000ULL,64,65,301,902,1,802,86};

auto session(const test::MemoryFixture& f) {
  return InMemoryExecutionV1(f.scope,8,f.stream,31,f.initial,f.orders,f.slots,24,
                             f.strategy,f.reference,MemoryProtectionV1{20241128,0,0,5});
}

void publish(const Fact& order) {
  assert(!runtime::HotPathIoScopeV1::active());
  assert(order.kind==Kind::Submit && order.plan.side==buy);
  std::cout<<"BUY "<<range.reference(order).value()<<' '<<order.plan.lots
           <<' '<<order.plan.limit_price_ticks<<'\n';
}

// No consumer or local prefix. Test transport runs outside the owner calls.
[[noreturn]] void trade(bool cancel,bool gap) {
  ::alarm(20);
  test::MemoryFixture f;
  SimulatedCounterV1 empty(scope,8,64,512),gateway(scope,8,64,512);
  auto owner=session(f);
  assert(empty.fence_and_close({0,0,1,0,account}));
  assert(owner.start_empty(empty,99)==Result::Ready);
  const auto permit=owner.bind_gateway(gateway);
  assert(permit && range.matches(scope,5,f.strategy.max_sequence,f.slots));
  std::array<Fact,3> sent{};
  Fact none{};
  auto quiet=f.quote(2);
  quiet.ask_ticks=105;
  assert(owner.try_route(f.quote(1),105,sent[0])==Status::HandedOff);
  assert(owner.try_route(quiet,106,none)==Status::NoSignal);
  assert(owner.try_route(f.quote(3),107,sent[1])==Status::HandedOff);
  auto last=f.quote(4);
  last.ask_ticks=105;
  assert(owner.try_route(last,108,none)==Status::NoSignal);
  if (cancel) assert(owner.try_cancel(86,91,sent[2])==Status::CancelRequested);
  const std::size_t count=cancel?3:2;
  assert(owner.reserved_lots()==8 && !owner.delivered() && owner.pending()==count);
  std::array<Fact,3> received{};
  std::thread venue([&] {
    assert(gateway.bind_receiver(permit));
    for (std::size_t i=0;i<count;++i) assert(gateway.try_receive(received[i]));
    assert(received==sent && !gateway.try_receive(none));
  });
  venue.join();
  // The issuer uses the sender's observations. Venue rows come from the receiver.
  std::cout<<"QUOTE "<<last.sequence<<' '<<last.receive_time_ns<<'\n';
  publish(received[0]);
  publish(received[1]);
  if (cancel) {
    assert(received[2].kind==Kind::CancelRequest && received[2].plan==received[0].plan);
    std::cout<<"CANCEL "<<range.reference(received[0]).value()<<'\n';
  }
  // In the gap case the venue has both orders but only the first number
  // has reached the external observer when the trader is terminated.
  std::cout<<"ISSUE "<<sent[2].cancel_request_id<<' '<<range.reference(sent[0]).value();
  if (!gap) std::cout<<' '<<range.reference(sent[1]).value();
  std::cout<<std::endl;
  for (;;) ::pause();
}

void supervise(bool cancel,bool gap) {
  const auto pid=::fork();
  assert(pid>=0);
  if (!pid) trade(cancel,gap);
  std::string command;
  std::cin>>command;
  int status{};
  assert(::kill(pid,SIGKILL)==0 && ::waitpid(pid,&status,0)==pid);
  assert(command=="STOP" && WIFSIGNALED(status) && WTERMSIG(status)==SIGKILL);
  std::cout<<"REAPED"<<std::endl;
}

void expect(std::string_view tag) {
  std::string input;
  assert(std::cin>>input && input==tag);
}

void authority(CounterAuthorityV1& a,const test::MemoryFixture& f) {
  a.scope=scope;
  a.account={"sim","account","unit","exchange","contract","cash","USD","futures",20241128};
  a.strategy=f.strategy;
  a.reference=f.reference;
  a.login={21,52,20241128,"sim","100000000129"};
  a.parent_orders=a.unsettled_adjustments=a.missing_originals=0;
  a.cut=204;
  a.config_version=5;
  a.query_requests={11,12,13,14};
  a.zero_opening=a.final_cut=a.exclusive=true;
  a.order_count=2;
  a.max_lots=8;
  a.opening_balance=132;
  a.margin_per_lot=10;
  a.fee_per_lot=1;
  expect("AUTH");
  Word issued{},attempt{};
  assert(std::cin>>a.old_sender_isolated>>a.retired_epoch>>a.exclusive_epoch
                 >>a.last_quote>>a.quote_barrier>>issued && issued<=2);
  auto& map=a.numbered.emplace();
  map.range=range;
  auto& refs=map.sources.emplace_back(CounterIssuedReferencesV1::Source{3,7,{}}).references;
  for (Word i=0;i<issued;++i) assert(std::cin>>refs.emplace_back());
  assert(std::cin>>attempt>>a.trade_count && a.trade_count<=3);
  a.request_count=a.order_count+bool(attempt);
  if (attempt) map.cancels.emplace(refs.at(0),attempt);
  std::string outcome;
  assert(std::cin>>outcome);
  if (outcome=="DENIAL") {
    Word id{};
    CounterCancelRejectionV1 rejection{{3,7,{}},{}};
    assert(std::cin>>id>>rejection.client.order_ref>>rejection.order_sys_id);
    a.final_cancel_rejections.emplace(id,rejection);
  } else assert(outcome=="NONE");
}

CounterSnapshotV1 query(const CounterAuthorityV1& a) {
  CounterSnapshotV1 q;
  q.account=a.account;
  q.login=a.login;
  expect("CUT");
  Word id=11;
  for (auto& end:q.ends) {
    end.request_id=id++;
    end.complete=true;
    assert(std::cin>>end.cut);
  }
  for (int i=0;i<2;++i) {
    expect("ORDER");
    auto& row=q.orders.emplace_back();
    row.client={3,7,{}};
    row.side=buy;
    row.confirmed=row.day_limit_open_speculative=true;
    std::string state;
    assert(std::cin>>row.client.order_ref>>row.order_sys_id>>row.lots>>row.limit_ticks
                   >>row.filled>>row.working>>state);
    assert(state=="working" || state=="filled" || state=="cancelled");
    row.status=state=="working"?State::Working:state=="filled"?State::Filled:State::Cancelled;
  }
  expect("TRADES");
  Word count{};
  assert(std::cin>>count && count<=3);
  for (Word i=0;i<count;++i) {
    auto& t=q.trades.emplace_back();
    t.side=buy;
    t.regular_open_speculative=true;
    assert(std::cin>>t.order_sys_id>>t.order_ref>>t.trade_id>>t.lots>>t.price_ticks);
  }
  expect("POSITION");
  auto& p=q.position.emplace();
  assert(std::cin>>p.long_today>>p.used_margin>>p.frozen_margin);
  expect("FUNDS");
  auto& funds=q.funds.emplace();
  assert(std::cin>>funds.balance>>funds.available>>funds.current_margin>>funds.frozen_margin
                 >>funds.frozen_commission>>funds.commission);
  return q;
}

void persist(InMemoryExecutionV1& owner,const SimulatedCounterV1& gateway) {
  using Mode=MemorySidecarOpenModeV1;
  char dir[]="/tmp/gtrader-cold-XXXXXX";
  assert(::mkdtemp(dir));
  const auto file=std::filesystem::path(dir)/"facts";
  {
    MemorySidecarV1 log(file,scope,Mode::CreateNew);
    while (owner.pending())
      assert(log.consume_batch(owner,MemorySidecarV1::max_batch)==MemorySidecarStepV1::Stored);
  }
  {
    MemorySidecarV1 reopened(file,scope,Mode::RecoverExisting);
    assert(reopened.healthy() && reopened.facts().size()==gateway.facts().size());
    Word delivery=0;
    for (auto fact:gateway.facts()) {
      fact.delivery_sequence=++delivery;
      assert(reopened.facts()[delivery-1]==fact);
    }
    assert(owner.delivered()==delivery);
  }
  std::filesystem::remove_all(dir);
}

void restore(bool delayed) {
  test::MemoryFixture f;
  CounterAuthorityV1 a;
  authority(a,f);
  const auto q=query(a);
  auto owner=session(f);
  SimulatedCounterV1 gateway(scope,8,64,512);
  CounterSendFenceV1 sender(scope,42);
  CounterRecoveryV1 claim(a,sender);
  const auto result=claim.restore(owner,q,nullptr,&gateway);
  const auto permit=claim.receiver_permit();
  Fact request{},fill{};
  if (result!=Result::Ready) {
    assert(result==Result::Incomplete || result==Result::StateMismatch);
    assert(!permit && !owner.healthy() && !owner.pending() && gateway.facts().empty());
    assert(owner.try_route(f.quote(5),109,request)==Status::Faulted && request==Fact{});
    std::cout<<"BLOCKED "<<(result==Result::Incomplete?"INCOMPLETE":"MISMATCH")<<std::endl;
    return;
  }
  assert(permit && !owner.delivered());
  for (const auto& t:q.trades) assert(claim.replay_fill(owner,q.account,t)==Status::Replay);
  // The last observation did not generate an order. Neither its sequence
  // nor its timestamp can be inferred from the last order at the venue.
  auto old_sequence=f.quote(5);
  old_sequence.sequence=4;
  auto old_receive=f.quote(5);
  old_receive.receive_time_ns=104;
  assert(owner.try_route(old_sequence,109,request)==Status::Unavailable && request==Fact{});
  assert(owner.try_route(old_receive,109,request)==Status::Unavailable && request==Fact{});
  if (delayed) {
    auto stale=f.quote(5);
    stale.exchange_time_ns=103;
    const auto pending=owner.pending();
    assert(owner.try_route(stale,109,request)==Status::ReconcileRequired && request==Fact{});
    assert(owner.try_route(f.quote(5),109,request)==Status::ReconcileRequired && request==Fact{});
    std::thread receiver([&] {
      Fact item{};
      assert(gateway.bind_receiver(permit) && !gateway.try_receive(item));
    });
    receiver.join();
    assert(owner.pending()==pending && owner.retire_gateway());
    std::cout<<"ISOLATED OLD_BOOK"<<std::endl;
    return;
  }
  const auto position=owner.position_lots().value();
  const auto held=owner.reserved_lots().value();
  assert(owner.try_route(f.quote(5),109,request)==Status::HandedOff && request.plan.order_id==906);
  std::thread venue([&] {
    assert(gateway.bind_receiver(permit));
    Fact item{},extra{};
    assert(gateway.try_receive(item) && item==request && !gateway.try_receive(extra));
    std::cout<<"READY "<<position<<' '<<held<<'\n';
    publish(item);
    std::cout.flush();
    expect("FILL");
    Word ref{},lots{},seq=1;
    std::int64_t price{};
    assert(std::cin>>ref>>lots>>price && ref==range.reference(item) && lots==item.lots);
    for (const auto& fact:gateway.facts()) seq=std::max(seq,fact.source_sequence);
    fill={0,Kind::Fill,item.plan,5,seq+1,1004,1005,0,lots,price};
    assert(gateway.record(scope,fill));
  });
  venue.join();
  assert(owner.try_report(scope,fill)==Status::ReportApplied);
  assert(owner.try_report(scope,fill)==Status::Replay && owner.retire_gateway());
  assert(owner.position_lots()==position+4 && owner.reserved_lots()==held && !owner.delivered());
  std::thread storage([&] { persist(owner,gateway); });
  storage.join();
  std::cout<<"ACK "<<owner.position_lots().value()<<' '<<owner.reserved_lots().value()
           <<' '<<owner.delivered()<<std::endl;
}
} // namespace

int main(int argc,char** argv) {
  ::alarm(30);
  assert(argc==2);
  const std::string_view mode=argv[1];
  if (mode=="restore" || mode=="delayed") restore(mode=="delayed");
  else {
    assert(mode=="submit" || mode=="cancel" || mode=="gap");
    supervise(mode=="cancel",mode=="gap");
  }
}
