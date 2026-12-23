#ifdef NDEBUG
#undef NDEBUG
#endif
#include "in_memory_execution_fixture.hpp"
#include <gtrader/execution_projection/counter_recovery_v1.hpp>
#include <gtrader/execution_projection/memory_sidecar_v1.hpp>
#include <gtrader/execution_projection/simulated_counter_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <array>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <limits.h>
#include <optional>
#include <poll.h>
#include <signal.h>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <type_traits>
#include <unistd.h>
#include <utility>

namespace {
using namespace gtrader;
using namespace execution_projection;
using Receive=SimulatedCounterV1::Receive;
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
// The legacy comparison sends full facts. The query variant exports only
// the venue-visible terms and a client reference under its source session.
struct VisibleOrder {
  std::uint64_t ref,lots;
  std::int64_t limit;
  contracts::Side side;
};
using VisibleOrders=std::array<VisibleOrder,2>;
// For the numbered run collect the external rows and the two independent
// issuer observations separately. No plan, slot or internal ID is exported.
struct NumberedObservation {
  std::array<std::uint64_t,2> issued;
  VisibleOrders venue;
};
constexpr MemoryScopeV1 scope{1,10,7,99,31,90,7,42,20241128,300,20,3,7};
constexpr CounterQueryScopeV1 account{1,10,7,99,20241128,31,90,7,42};

constexpr CounterReferenceRangeV1 range{scope,5,100000000000ULL,64,65,301,902,1,802,86};

auto session(const test::MemoryFixture& f,std::size_t slots=test::MemoryFixture::count,std::size_t retained=0) {
  return InMemoryExecutionV1(f.scope,8,f.stream,31,f.initial,f.orders,std::span(f.slots).first(slots),24,
                             f.strategy,f.reference,MemoryProtectionV1{20241128,0,0,5,{},false,retained});
}

[[noreturn]] void trader(const char* path,std::size_t prefix,int channel,bool query_only,bool numbered) {
  ::alarm(15);
  test::MemoryFixture f;
  SimulatedCounterV1 empty(scope,8,64,512),receiver(scope,8,64,512);
  // The query-only issuer has exactly two slots. Its successor must retain
  // both mappings and have a distinct unused slot for the next command.
  auto owner=session(f,query_only ? 2 : f.count);
  assert(empty.fence_and_close({0,0,1,0,account}));
  assert(owner.start_empty(empty,99)==Recovery::Ready);
  const auto permit=owner.bind_gateway(receiver);
  assert(permit);
  if (numbered) assert(range.matches(scope,5,f.strategy.max_sequence,f.slots));
  Orders sent{};
  assert(owner.try_route(f.quote(1),105,sent[0])==Status::HandedOff);
  NumberedObservation observation{};
  if (numbered) {
    auto quiet=f.quote(2);
    quiet.ask_ticks=105;
    Fact none{};
    assert(owner.try_route(quiet,106,none)==Status::NoSignal);
    assert(owner.try_route(f.quote(3),107,sent[1])==Status::HandedOff);
    runtime::HotPathIoScopeV1 hot;
    for (std::size_t i=0;i<sent.size();++i)
      observation.issued[i]=range.reference(sent[i]).value();
  } else assert(owner.try_route(f.quote(2),106,sent[1])==Status::HandedOff);
  if (query_only) {
    Fact extra=sent[1];
    assert(owner.try_route(f.quote(3),107,extra)==Status::SlotsExhausted && extra==Fact{});
    assert(owner.try_route(f.quote(2),107,extra)==Status::Replay && extra==Fact{});
    assert(owner.remaining_quote_capacity()==f.strategy.max_sequence-2);
  }
  // Hand off both orders without waiting for storage. Before the crash,
  // let the sidecar save only the chosen prefix of the two in-flight orders.
  assert(owner.pending()==2 && !owner.delivered());
  std::thread storage([&] {
    if (numbered && !prefix) return;
    MemorySidecarV1 writer(path,scope,Mode::CreateNew);
    assert(writer.healthy());
    if (prefix) assert(writer.consume_one(owner)==Step::Stored);
    assert(writer.facts().size()==prefix);
  });
  storage.join();
  assert(owner.reserved_lots()==8 && owner.delivered()==prefix && owner.pending()==2-prefix);
  std::thread venue([&] {
    assert(receiver.bind_receiver(permit));
    Orders received{};
    std::uint64_t now=108;
    for (auto& order:received) assert(receiver.try_receive(now++,order)==Receive::Accepted);
    Fact extra{};
    assert(received==sent && receiver.try_receive(now,extra)==Receive::Empty);
    assert(receiver.reserved_lots()==8 && receiver.position_lots()==0);
    // One atomic, same-binary test message after both gateway calls returned.
    // Both observation sources must have reached the parent before the kill.
    // This test pipe does not supply a production replication guarantee.
    static_assert(std::is_trivially_copyable_v<Orders> && sizeof(Orders)<=_POSIX_PIPE_BUF);
    assert(!runtime::HotPathIoScopeV1::active());
    if (numbered) {
      for (std::size_t i=0;i<received.size();++i) {
        const auto& p=received[i].plan;
        observation.venue[i]={range.reference(received[i]).value(),p.lots,p.limit_price_ticks,p.side};
      }
      static_assert(std::is_trivially_copyable_v<NumberedObservation> &&
                    sizeof(observation)<=_POSIX_PIPE_BUF);
      assert(::write(channel,&observation,sizeof observation)==sizeof observation);
    } else if (query_only) {
      VisibleOrders rows{};
      for (std::size_t i=0;i<rows.size();++i) {
        const auto& p=received[i].plan;
        // Preassigned reversible client references 001 and 002.
        rows[i]={p.order_id-901,p.lots,p.limit_price_ticks,p.side};
      }
      static_assert(std::is_trivially_copyable_v<VisibleOrders> && sizeof(rows)<=_POSIX_PIPE_BUF);
      assert(::write(channel,&rows,sizeof rows)==sizeof rows);
    } else {
      assert(::write(channel,&received,sizeof received)==sizeof received);
    }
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

using Clock=std::chrono::steady_clock;
template<class Observation=Orders>
bool crash(const char* self,const std::filesystem::path& path,std::size_t prefix,
           auto observe,Clock::time_point& fault) {
  int channel[2]{};
  assert(::pipe(channel)==0);
  const auto fd=std::to_string(channel[1]);
  const auto* descriptor=fd.c_str();
  const auto* file=path.c_str();
  const auto child=::fork();
  assert(child>=0);
  if (!child) {
    ::close(channel[0]);
    ::execl(self,self,std::is_same_v<Observation,Orders>?"--trader":
            std::is_same_v<Observation,NumberedObservation>?"--numbered":"--query",
            file,prefix?"1":"0",descriptor,static_cast<char*>(nullptr));
    ::_exit(127);
  }
  ::close(channel[1]);
  pollfd ready{channel[0],POLLIN,0};
  Observation sent{};
  const bool observed=::poll(&ready,1,10000)==1 && (ready.revents&POLLIN) &&
      ::read(channel[0],&sent,sizeof sent)==sizeof sent && observe(sent);
  ::close(channel[0]);
  fault=Clock::now();
  const auto killed=::kill(child,SIGKILL);
  int status{};
  pid_t reaped{};
  do { reaped=::waitpid(child,&status,0); } while (reaped<0 && errno==EINTR);
  return observed && killed==0 && reaped==child && WIFSIGNALED(status) &&
         WTERMSIG(status)==SIGKILL;
}

void exercise(const char* self,std::size_t prefix,std::optional<CounterFundingV1> policy={}) {
  char directory[]="/tmp/gt337-gateway-XXXXXX";
  assert(::mkdtemp(directory));
  const auto path=std::filesystem::path(directory)/"facts";
  SimulatedCounterV1 counter(scope,8,64,512,policy);
  Clock::time_point fault;
  if (!crash(self,path,prefix,[&](const Orders& sent) {
        return still_unresolved(counter,sent);
      },fault)) {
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
    if (policy) {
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
                       CounterFundingV1 shadow_policy=funding) {
        SimulatedCounterV1 shadow(scope,8,64,512,shadow_policy);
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
    } else assert(counter.fence_and_close(cut,rows));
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
// The issuer retains the preassigned map. A confirmed prefix additionally
// requires independent evidence of the first submit. No report stream or
// sender permit is supplied to the replacement.
enum class Delay { None,Source,Receiver,ClockRollback };
void query_restart(const char* self,std::size_t prefix,Delay delay=Delay::None,bool numbered=false,bool rollover=false) {
  char directory[]="/tmp/gtrader-query-restart-XXXXXX";
  assert(::mkdtemp(directory));
  const auto path=std::filesystem::path(directory)/"facts";
  test::MemoryFixture f;
  CounterAuthorityV1 authority;
  authority.scope=scope;
  authority.account={"sim","account","unit","exchange","contract","cash","USD","futures",20241128};
  authority.strategy=f.strategy;
  authority.login={21,52,20241128,"sim","002"};
  authority.parent_orders=authority.unsettled_adjustments=authority.missing_originals=0;
  authority.cut=204;
  authority.retired_epoch=42;
  authority.exclusive_epoch=43;
  authority.config_version=5;
  authority.query_requests={11,12,13,14};
  authority.request_count=authority.order_count=2;
  authority.last_quote=2;
  authority.quote_barrier=102;
  authority.minimum_local_delivery=prefix;
  // The first submit is fixed by the pre-issued slot and original key.
  // It is the only possible local acknowledgement in this fixture.
  constexpr Fact first{1,Kind::Submit,{86,100,1,10,902,1,802,7,99,4,1,buy,100,31},1,0,301,0,0,4};
  if (prefix) authority.confirmed_delivery.emplace(CounterAuthorityV1::DeliveryArchive{
      scope,authority.account,42,1,{&first,1}});
  authority.max_lots=8;
  authority.required_settlement={20241127,17,0};
  authority.opening={authority.account,{20241127,17,0},132,true,true};
  authority.margin_per_lot=10;
  authority.fee_per_lot=1;
  authority.reference=f.reference;
  if (numbered) {
    authority.numbered.emplace().range=range;
    authority.last_quote=3;
    authority.quote_barrier=103;
    authority.login.maximum_ref="100000000129";
    if (!prefix) authority.minimum_local_delivery.reset();
  } else authority.requests={
      {{3,7,"001"},301,902,1,802,86,1,0},{{3,7,"002"},302,903,1,803,87,2,0}};
  CounterSnapshotV1 snapshot;
  snapshot.account=authority.account;
  snapshot.login=authority.login;
  Clock::time_point fault;
  const auto observe=[&](const VisibleOrders& sent) {
    for (std::size_t i=0;i<sent.size();++i) {
      const auto& row=sent[i];
      if ((!numbered && row.ref!=i+1) || row.lots!=4) return false;
      const auto ref=(numbered?"":"00")+std::to_string(row.ref);
      snapshot.orders.push_back({{3,7,ref},i?"EX2":"EX1",
          row.side,row.limit,row.lots,0,row.lots,State::Working,true,true});
    }
    return true;
  };
  if (numbered) {
    assert(crash<NumberedObservation>(self,path,prefix,[&](const NumberedObservation& data) {
      if (data.issued[0]!=range.first_ref || data.issued[1]!=range.first_ref+129) return false;
      authority.numbered->sources.push_back({3,7,{data.issued[0],data.issued[1]}});
      return observe(data.venue);
    },fault));
    assert(authority.requests.empty() && std::filesystem::exists(path)==bool(prefix));
  } else assert(crash<VisibleOrders>(self,path,prefix,observe,fault));
  // kill + waitpid is the old-sender fence in this process-only simulation.
  // The final empty poll on the old endpoint was at 110. The trusted
  // simulator samples the shared clock at the same instant after isolation.
  authority.receiver_barrier_ns=110;
  authority.old_sender_isolated=authority.exclusive=authority.final_cut=true;
  authority.trade_count=2;
  snapshot.ends={{{11,204,true,0},{12,204,true,0},{13,204,true,0},{14,204,true,0}}};
  snapshot.orders[0].status=State::Filled;
  snapshot.orders[0].filled=4;
  snapshot.orders[0].working=0;
  snapshot.orders[1].filled=1;
  snapshot.orders[1].working=3;
  snapshot.trades={{"EX2",snapshot.orders[1].client.order_ref,"B",buy,1,99,true},
                   {"EX1",snapshot.orders[0].client.order_ref,"A",buy,4,99,true}};
  snapshot.position=CounterPositionV1{5,0,0,0,0,0,50,30};
  snapshot.funds=CounterFundsV1{127,44,50,30,0,3,5};
  auto owner=session(f,rollover ? 3 : f.count,rollover ? 2 : 0);
  SimulatedCounterV1 gateway(scope,8,64,512);
  CounterSendFenceV1 sender(scope,42,CounterSendFenceV1::OriginalIssuer{});
  CounterRecoveryV1 claim(authority,sender);
  MemoryReceiverPermitV1 permit;
  if (numbered && !prefix) {
    assert(claim.restore(owner,snapshot,nullptr,&gateway)==Recovery::Ready);
    permit=claim.receiver_permit();
    assert(permit);
  } else {
    MemorySidecarV1 log(path,scope,Mode::RecoverExisting);
    assert(log.healthy() && log.facts().size()==prefix);
    assert(claim.restore(owner,snapshot,&log,&gateway)==Recovery::Ready);
    permit=claim.receiver_permit();
    assert(permit);
  }
  assert(owner.position_lots()==5 && owner.reserved_lots()==3);
  const auto repeated=claim.known_fill(snapshot.account,snapshot.trades[0]);
  assert(repeated && owner.try_report(scope,*repeated)==Status::Replay);
  Fact request{},fill{};
  assert(owner.try_route(f.quote(2),106,request)==Status::Unavailable);
  if (delay==Delay::Source) {
    auto delayed=f.quote(3);
    delayed.exchange_time_ns=1;
    delayed.receive_time_ns=105;
    const auto pending=owner.pending();
    const auto result=owner.try_route(delayed,109,request);
    std::thread receive([&] {
      assert(gateway.bind_receiver(permit));
      Fact item{};
      assert(gateway.try_receive(110,item)==Receive::Empty && item==Fact{});
    });
    receive.join();
    assert(result==Status::ReconcileRequired && request==Fact{});
    assert(owner.reserved_lots()==3 && owner.position_lots()==5 && owner.pending()==pending);
    assert(owner.try_route(f.quote(3),109,request)==Status::ReconcileRequired);
    assert(owner.retire_gateway() && gateway.orders().size()==2);
    std::filesystem::remove_all(directory);
    return;
  }
  const auto sequence=authority.last_quote+1;
  assert(owner.try_route(f.quote(sequence),104+sequence,request)==Status::HandedOff);
  assert(request.plan.order_id==901+sequence && owner.delivered()==prefix);
  if (numbered) assert(range.reference(request)==range.first_ref+195);
  if (delay==Delay::Receiver || delay==Delay::ClockRollback) {
    // Both previously accepted first hops (108/109) predate the old
    // receiver's empty poll. Neither a rollback nor an expired quote is safe.
    const auto late=delay==Delay::Receiver ?
        f.quote(sequence).exchange_time_ns+f.strategy.max_age_ns+1 : 105+sequence;
    std::thread receive([&] {
      assert(gateway.bind_receiver(permit));
      Fact item=request;
      assert(gateway.try_receive(late,item)==Receive::Isolated && item==Fact{});
      // Two submitted orders, one working acknowledgement and two fills.
      assert(gateway.orders().size()==2 && gateway.facts().size()==5 &&
             gateway.position_lots()==5 && gateway.reserved_lots()==3);
    });
    receive.join();
    Fact blocked{};
    assert(owner.try_route(f.quote(sequence+1),late,blocked)==Status::ReconcileRequired &&
           blocked==Fact{});
    assert(owner.position_lots()==5 && owner.reserved_lots()==7 &&
           owner.pending()==6-prefix && owner.delivered()==prefix);
    std::thread storage([&] {
      MemorySidecarV1 log(path,scope,numbered && !prefix ? Mode::CreateNew : Mode::RecoverExisting);
      while (owner.pending()) assert(log.consume_one(owner)==Step::Stored);
      auto expected=request;
      expected.delivery_sequence=6;
      const auto facts=log.facts();
      assert(facts.size()==6 && facts.back()==expected);
    });
    storage.join();
    assert(owner.delivered()==6 && owner.reserved_lots()==7);
    std::filesystem::remove_all(directory);
    return;
  }
  Fact cancel{},late{};
  if (rollover) {
    assert(!numbered && owner.try_cancel(87,991,cancel)==Status::CancelRequested);
    Fact duplicate{};
    assert(owner.try_cancel(87,991,duplicate)==Status::Replay && duplicate==Fact{});
  }
  std::thread receive([&] {
    assert(gateway.bind_receiver(permit));
    Fact item{};
    assert(gateway.try_receive(110,item)==Receive::Accepted && item==request);
    if (rollover) assert(gateway.try_receive(111,item)==Receive::Accepted && item==cancel);
    assert(gateway.try_receive(112,item)==Receive::Empty);
    assert(gateway.position_lots()==5 && gateway.reserved_lots()==7);
    fill={0,Kind::Fill,request.plan,sequence,5,1004,1005,0,4,99};
    assert(gateway.record(scope,fill));
    if (rollover) {
      late={0,Kind::Fill,cancel.plan,2,6,1006,1007,0,3,99};
      assert(gateway.record(scope,late));
    }
  });
  receive.join();
  assert(owner.try_report(scope,fill)==Status::ReportApplied);
  assert(owner.try_report(scope,fill)==Status::Replay && owner.position_lots()==9);
  if (rollover) {
    assert(owner.try_report(scope,late)==Status::ReportApplied);
    assert(owner.try_report(scope,late)==Status::Replay);
    assert(owner.position_lots()==12 && owner.reserved_lots()==0);
    Fact blocked{};
    assert(owner.try_route(f.quote(4),110,blocked)==Status::SlotsExhausted && blocked==Fact{});
  }
  const std::size_t expected=rollover ? 9 : 7;
  assert(owner.retire_gateway() && owner.reserved_lots()==(rollover ? 0 : 3));
  std::thread storage([&] {
    MemorySidecarV1 log(path,scope,numbered && !prefix ? Mode::CreateNew : Mode::RecoverExisting);
    while (owner.pending()) assert(log.consume_one(owner)==Step::Stored);
    assert(log.facts().size()==expected && log.facts().back().execution_id==(rollover ? 1007 : 1005));
  });
  storage.join();
  const auto elapsed=std::chrono::duration_cast<std::chrono::microseconds>(Clock::now()-fault);
  assert(owner.delivered()==expected && gateway.facts().size()==expected);
  std::printf("%s restart prefix=%zu fault_to_local_ack_us=%lld position=%d held=%d\n",
              rollover?"rollover":numbered?"numbered":"process",prefix,
              static_cast<long long>(elapsed.count()),rollover?12:9,rollover?0:3);
  std::filesystem::remove_all(directory);
}

void skipped_quote_still_fences_the_next_sender() {
  test::MemoryFixture f;
  SimulatedCounterV1 empty(scope,8,1,1),venue(scope,8,64,512);
  MemoryProtectionV1 policy=MemoryProtectionV1{20241128,1,0,5}.as_storage_control();
  policy.consume_throttled_quotes=true;
  InMemoryExecutionV1 owner(f.scope,8,f.stream,31,f.initial,f.orders,f.slots,24,
                            f.strategy,f.reference,policy);
  assert(empty.fence_and_close({0,0,1,0,account}));
  assert(owner.start_empty(empty,99)==Recovery::Ready);
  const auto permit=owner.bind_gateway(venue);
  assert(permit);
  Fact first{},out{};
  assert(owner.try_route(f.quote(1),105,first)==Status::HandedOff && owner.throttled());
  const Fact fill{0,Kind::Fill,first.plan,1,2,702,602,0,4,99};
  std::thread receiver([&] {
    Fact got{};
    assert(venue.bind_receiver(permit) && venue.try_receive(106,got)==Receive::Accepted);
    assert(got==first && venue.record(scope,fill));
  });
  receiver.join();
  // A pending report takes precedence. Only sidecar pressure retires the book.
  assert(owner.try_route(f.quote(2),106,out)==Status::Backpressure && out==Fact{});
  assert(owner.try_report(scope,fill)==Status::ReportApplied);
  assert(owner.try_route(f.quote(2),107,out)==Status::QuoteSkipped && out==Fact{});
  assert(owner.try_route(f.quote(2),108,out)==Status::Replay && out==Fact{});
  assert(owner.retire_gateway() && venue.facts().size()==2 && owner.pending()==2);
  constexpr std::array rows{Query{902,buy,100,4,4,0,State::Filled}};
  assert(venue.fence_and_close({1,2,2,4,account},rows));
  // Simulate an empty local prefix. The counter knows only the first order.
  char dir[]="/tmp/gtrader-skipped-XXXXXX";
  assert(::mkdtemp(dir));
  {
    MemorySidecarV1 log(std::filesystem::path(dir)/"local",scope,Mode::CreateNew);
    auto next=session(f);
    assert(log.restore_owner(next,venue,102,1)==Recovery::Incomplete);
    assert(log.restore_owner(next,venue,101,2)==Recovery::Incomplete);
    assert(log.restore_owner(next,venue,102,2)==Recovery::Ready);
    assert(next.position_lots()==4 && next.pending()==2);
    assert(next.try_route(f.quote(2),108,out)==Status::Unavailable && out==Fact{});
    assert(next.try_route(f.quote(3),109,out)==Status::HandedOff && out.quote_sequence==3);
  }
  std::filesystem::remove_all(dir);
}

void protected_source_age_and_replay_boundaries() {
  test::MemoryFixture f;
  SimulatedCounterV1 empty(scope,8,1,1);
  auto owner=session(f);
  assert(empty.fence_and_close({0,0,1,0,account}));
  assert(owner.start_empty(empty,104)==Recovery::Ready);
  auto fresh=f.quote(1);
  fresh.exchange_time_ns=104;
  fresh.receive_time_ns=105;
  Fact first{},out{};
  // A source exactly on the barrier and at the maximum age is eligible.
  assert(owner.try_route(fresh,114,first)==Status::HandedOff);
  assert(owner.try_route(fresh,116,out)==Status::Replay && out==Fact{});
  auto delayed=f.quote(2);
  delayed.exchange_time_ns=106;
  delayed.receive_time_ns=115;
  assert(owner.try_route(delayed,117,out)==Status::ReconcileRequired && out==Fact{});
  assert(owner.reserved_lots()==4 && owner.pending()==1);
  assert(owner.try_cancel(first.plan.plan_id,991,out)==Status::CancelRequested);
  const Fact late{0,Kind::Fill,first.plan,1,2,703,603,0,1,99};
  assert(owner.try_report(scope,late)==Status::ReportApplied);
  assert(owner.position_lots()==1 && owner.reserved_lots()==3);

  SimulatedCounterV1 prior(scope,8,1,1);
  auto other=session(f);
  assert(prior.fence_and_close({0,0,1,0,account}));
  assert(other.start_empty(prior,104)==Recovery::Ready);
  fresh.exchange_time_ns=103;
  assert(other.try_route(fresh,109,out)==Status::ReconcileRequired && out==Fact{});
  assert(other.reserved_lots()==0 && !other.pending());
}
} // namespace

int main(int argc,char** argv) {
  if (argc==5 && (std::string(argv[1])=="--trader" || std::string(argv[1])=="--query" ||
                  std::string(argv[1])=="--numbered"))
    trader(argv[2],std::string(argv[3])=="1",std::atoi(argv[4]),std::string(argv[1])=="--query",
           std::string(argv[1])=="--numbered");
  assert(argc==1);
  ::alarm(30);
  query_restart(argv[0],0,Delay::Source);
  query_restart(argv[0],1,Delay::Receiver);
  query_restart(argv[0],1,Delay::ClockRollback);
  query_restart(argv[0],0,Delay::ClockRollback,true);
  protected_source_age_and_replay_boundaries();
  skipped_quote_still_fences_the_next_sender();
  exercise(argv[0],0);
  exercise(argv[0],1);
  exercise(argv[0],0,funding);
  exercise(argv[0],1,funding);
  query_restart(argv[0],0);
  query_restart(argv[0],1);
  query_restart(argv[0],1,Delay::None,false,true);
  query_restart(argv[0],0,Delay::None,true);
  query_restart(argv[0],1,Delay::None,true);
}
