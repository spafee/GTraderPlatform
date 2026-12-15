#ifdef NDEBUG
#undef NDEBUG
#endif
#include "in_memory_execution_fixture.hpp"
#include <gtrader/execution_projection/memory_sidecar_v1.hpp>
#include <gtrader/execution_projection/simulated_counter_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <array>
#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <type_traits>
#include <unistd.h>

namespace {
using namespace gtrader;
using namespace execution_projection;
using Fact=MemoryRouteFactV1;
using Orders=std::array<Fact,2>;
using Kind=MemoryRouteKindV1;
using Status=InMemoryExecutionStatusV1;
using Recovery=MemoryRecoveryV1;
using Mode=MemorySidecarOpenModeV1;
using Step=MemorySidecarStepV1;
using Query=CounterOrderQueryV1;
using State=CounterOrderStatusV1;
constexpr auto buy=contracts::Side::Buy;
constexpr CounterFundingV1 funding{10000,100,2};
constexpr MemoryScopeV1 scope{1,10,7,99,31,90,7,42,20241128,300,20,3,7};
constexpr CounterQueryScopeV1 account{1,10,7,99,20241128,31,90,7,42};

auto session(const test::MemoryFixture& f) {
  return InMemoryExecutionV1(f.scope,8,f.stream,31,f.initial,f.orders,f.slots,24,
                             f.strategy,f.reference,MemoryProtectionV1{20241128});
}

[[noreturn]] void trader(const char* path,std::size_t prefix,int channel) {
  ::alarm(15);
  test::MemoryFixture f;
  SimulatedCounterV1 empty(scope,8,64,512),receiver(scope,8,64,512);
  auto owner=session(f);
  assert(empty.fence_and_close({0,0,1,0,account}));
  assert(owner.start_empty(empty,99)==Recovery::Ready);
  const auto permit=owner.bind_gateway(receiver);
  assert(permit);
  Orders sent{};
  assert(owner.try_route(f.quote(1),105,sent[0])==Status::HandedOff);
  std::thread storage([&] {
    MemorySidecarV1 writer(path,scope,Mode::CreateNew);
    assert(writer.healthy());
    if (prefix) assert(writer.consume_one(owner)==Step::Stored);
    assert(writer.facts().size()==prefix);
  });
  storage.join();
  assert(owner.try_route(f.quote(2),106,sent[1])==Status::HandedOff);
  assert(owner.reserved_lots()==8 && owner.delivered()==prefix && owner.pending()==2-prefix);
  std::thread venue([&] {
    assert(receiver.bind_receiver(permit));
    Orders received{};
    for (auto& order:received) assert(receiver.try_receive(order));
    Fact extra{};
    assert(received==sent && !receiver.try_receive(extra));
    assert(receiver.reserved_lots()==8 && receiver.position_lots()==0);
    // One atomic, same-binary test message after both gateway calls returned.
    // Only observations made by the venue thread cross the process boundary.
    static_assert(std::is_trivially_copyable_v<Orders> && sizeof(Orders)<=_POSIX_PIPE_BUF);
    assert(!runtime::HotPathIoScopeV1::active());
    assert(::write(channel,&received,sizeof received)==sizeof received);
  });
  venue.join();
  for (;;) ::pause();
}

bool still_unresolved(SimulatedCounterV1& counter,const Orders& sent) {
  auto wrong_book=scope;
  ++wrong_book.book_id;
  constexpr std::array rows{Query{902,buy,100,4,0,4,State::Working},
                            Query{903,buy,100,4,0,4,State::Working}};
  return !counter.record(wrong_book,sent[0]) &&
         counter.record(scope,sent[0]) && counter.record(scope,sent[1]) &&
         !counter.fence_and_close({2,2,1,0,account},rows) &&
         !counter.fenced() && !counter.claim_recovery() && counter.reserved_lots()==8;
}

bool crash(const char* self,const std::filesystem::path& path,std::size_t prefix,
           SimulatedCounterV1& counter) {
  int channel[2]{};
  assert(::pipe(channel)==0);
  const auto fd=std::to_string(channel[1]);
  const auto* descriptor=fd.c_str();
  const auto* file=path.c_str();
  const auto child=::fork();
  assert(child>=0);
  if (!child) {
    ::close(channel[0]);
    ::execl(self,self,"--trader",file,prefix?"1":"0",descriptor,static_cast<char*>(nullptr));
    ::_exit(127);
  }
  ::close(channel[1]);
  pollfd ready{channel[0],POLLIN,0};
  Orders sent{};
  const bool observed=::poll(&ready,1,10000)==1 && (ready.revents&POLLIN) &&
      ::read(channel[0],&sent,sizeof sent)==sizeof sent && still_unresolved(counter,sent);
  ::close(channel[0]);
  const auto killed=::kill(child,SIGKILL);
  int status{};
  pid_t reaped{};
  do { reaped=::waitpid(child,&status,0); } while (reaped<0 && errno==EINTR);
  return observed && killed==0 && reaped==child && WIFSIGNALED(status) &&
         WTERMSIG(status)==SIGKILL;
}

void exercise(const char* self,std::size_t prefix) {
  char directory[]="/tmp/gt337-gateway-XXXXXX";
  assert(::mkdtemp(directory));
  const auto path=std::filesystem::path(directory)/"facts";
  SimulatedCounterV1 counter(scope,8,64,512,funding);
  if (!crash(self,path,prefix,counter)) {
    std::filesystem::remove_all(directory);
    assert(false && "failed to observe pending gateway orders and reap the trader");
  }
  assert(counter.facts().size()==2 && counter.reserved_lots()==8);
  const auto first=counter.facts()[0],second=counter.facts()[1];
  assert(first.kind==Kind::Submit && first.quote_sequence==1 && first.plan.plan_id==86);
  assert(second.kind==Kind::Submit && second.quote_sequence==2 && second.plan.plan_id==87);

  test::MemoryFixture f;
  SimulatedCounterV1 replacement(scope,8,64,512);
  auto next=session(f);
  Fact out{};
  {
    auto wrong_book=scope;
    ++wrong_book.book_id;
    MemorySidecarV1 wrong(path,wrong_book,Mode::RecoverExisting);
    assert(!wrong.healthy());
  }
  {
    MemorySidecarV1 store(path,scope,Mode::RecoverExisting);
    assert(store.healthy() && store.facts().size()==prefix);
    assert(store.restore_owner(next,counter,102)==Recovery::Incomplete);
    assert(next.try_route(f.quote(2),106,out)==Status::ReconcileRequired && out==Fact{});
    assert(next.try_route(f.quote(3),107,out)==Status::ReconcileRequired && out==Fact{});
    assert(!next.pending() && !next.reserved_lots() && counter.reserved_lots()==8);

    // The independent counter resolves both submissions while the trader is dead.
    assert(counter.record(scope,{0,Kind::Accepted,first.plan,1,2,702}));
    assert(counter.record(scope,{0,Kind::Fill,first.plan,1,3,703,603,0,4,99}));
    assert(counter.record(scope,{0,Kind::Accepted,second.plan,2,4,704}));
    constexpr CounterCoverageV1 cut{2,6,5,5,account};
    constexpr std::array rows{Query{902,buy,100,4,4,0,State::Filled},
                              Query{903,buy,100,4,1,3,State::Working}};
    assert(!counter.fence_and_close(cut,rows));
    const Fact late{0,Kind::Fill,second.plan,2,5,705,605,0,1,99};
    assert(counter.record(scope,late) && counter.record(scope,late));
    const std::array allocations{CounterAllocationV1{300,1,first.plan},
                                 CounterAllocationV1{300,2,second.plan}};
    const CounterAccountProofV1 proof{cut,cut,cut,9990,9190,500,300,allocations};
    assert(!counter.fence_and_close(cut,rows));
    auto incomplete=proof;
    --incomplete.funds_cut.last_source;
    assert(!counter.fence_and_close(cut,rows,&incomplete));
    incomplete=proof;
    ++incomplete.position_cut.scope.account_id;
    assert(!counter.fence_and_close(cut,rows,&incomplete));
    incomplete=proof;
    incomplete.allocations=incomplete.allocations.first(1);
    assert(!counter.fence_and_close(cut,rows,&incomplete));
    assert(store.restore_owner(next,counter,102)==Recovery::Incomplete);
    assert(next.try_route(f.quote(3),107,out)==Status::ReconcileRequired);
    assert(counter.reserved_lots()==3 && !counter.claim_recovery());

    // Replay the same private stream into isolated counters for sticky failures.
    auto blocked=[&](CounterAccountProofV1 bad,bool already_closed=false,
                     CounterFundingV1 policy=funding) {
      SimulatedCounterV1 shadow(scope,8,64,512,policy);
      for (const auto& fact:counter.facts()) assert(shadow.record(scope,fact));
      if (already_closed) assert(shadow.fence_and_close(cut,rows,&proof));
      assert(!shadow.fence_and_close(cut,rows,&bad));
      assert(!shadow.fence_and_close(cut,rows,&proof));
      assert(!shadow.claim_recovery() && shadow.reserved_lots()==3);
    };
    auto bad=proof;
    ++bad.position_cut.position;
    blocked(bad);
    bad=proof;
    ++bad.available;
    blocked(bad);
    bad=proof;
    ++bad.balance;
    blocked(bad,true);
    bad=proof;
    std::swap(bad.used_margin,bad.frozen_margin);
    blocked(bad);
    bad=proof;
    ++bad.funds_cut.facts;
    blocked(bad);
    blocked(bad,true);
    auto wrong=allocations;
    bad=proof;
    bad.allocations=wrong;
    ++wrong[0].book_id;
    blocked(bad);
    wrong=allocations;
    std::swap(wrong[0].plan.risk_token,wrong[1].plan.risk_token);
    blocked(bad);
    blocked(proof,false,{10000,UINT64_MAX,2});
    blocked(proof,false,{10000,100,UINT64_MAX});
    assert(counter.fence_and_close(cut,rows,&proof));
    assert(counter.position_lots()==5 && counter.reserved_lots()==3);
    assert(store.restore_owner(next,counter,102)==Recovery::Ready);
    assert(next.protected_scope()==scope && next.delivered()==prefix);
    assert(!next.bind_gateway(replacement));
    assert(next.try_report(scope,late)==Status::Replay);
    assert(next.position_lots()==5 && next.reserved_lots()==3 && next.pending()==6-prefix);
  }

  // Recovery has no reconnection authority. Check only the new in-memory handoff.
  assert(next.try_route(f.quote(1),105,out)==Status::Unavailable && out==Fact{});
  assert(next.try_route(f.quote(2),106,out)==Status::Unavailable && out==Fact{});
  assert(next.try_route(f.quote(3),107,out)==Status::HandedOff);
  assert(out.kind==Kind::Submit && out.quote_sequence==3 && out.plan.plan_id==88);
  assert(next.reserved_lots()==7 && next.position_lots()==5 && replacement.facts().empty());
  std::thread storage([&] {
    MemorySidecarV1 writer(path,scope,Mode::RecoverExisting);
    for (auto i=prefix;i<7;++i) assert(writer.consume_one(next)==Step::Stored);
    assert(writer.consume_one(next)==Step::Empty && next.delivered()==7);
    assert(writer.facts().size()==7 && counter.facts().size()==6);
    for (std::size_t i=0;i<7;++i) {
      auto expected=i==6 ? out : counter.facts()[i];
      expected.delivery_sequence=i+1;
      assert(writer.facts()[i]==expected);
    }
  });
  storage.join();
  std::filesystem::remove_all(directory);
}
} // namespace

int main(int argc,char** argv) {
  if (argc==5 && std::string(argv[1])=="--trader")
    trader(argv[2],std::string(argv[3])=="1",std::atoi(argv[4]));
  assert(argc==1);
  ::alarm(30);
  exercise(argv[0],0);
  exercise(argv[0],1);
}
