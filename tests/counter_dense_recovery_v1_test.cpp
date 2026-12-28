#ifdef NDEBUG
#undef NDEBUG
#endif
#include "in_memory_execution_fixture.hpp"
#include "memory_thread_io.hpp"
#include <gtrader/execution_projection/counter_recovery_v1.hpp>

#include <gtrader/execution_projection/memory_sidecar_v1.hpp>
#include <gtrader/execution_projection/leased_counter_v1.hpp>
#include <fcntl.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <filesystem>
#include <unistd.h>
#include <algorithm>
#include <array>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <iostream>
#include <sstream>
#include <cstdlib>
#include <optional>
#include <semaphore>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

namespace {
using namespace gtrader;
using namespace execution_projection;
using Receive=SimulatedCounterV1::Receive;
using Word=std::uint64_t;
using Entry=CounterStrategyInstanceV1;
using Directory=CounterStrategyDirectoryV1;
using Fact=MemoryRouteFactV1;
using Kind=MemoryRouteKindV1;
using State=CounterOrderStatusV1;
using Status=InMemoryExecutionStatusV1;
using Recovery=MemoryRecoveryV1;
constexpr auto buy=contracts::Side::Buy;
constexpr MemoryScopeV1 scope{1,10,7,99,31,90,7,42,20241128,300,20,3,7};
constexpr CounterQueryScopeV1 account{1,10,7,99,20241128,31,90,7,42};
constexpr std::array entries{Entry{11,101,4},Entry{17,202,9}};
constexpr CounterStrategyInputV1 alpha{0,entries[0]},beta{1,entries[1]};
constexpr Word base=100000000000ULL,first=base+1,second=base+6;
constexpr CounterReferenceRangeV1 range{scope,73,base,64,128,301,902,1,802,86,2,true};

Fact submit(Word q,Word slot) {
  return {0,Kind::Submit,{86+slot,99+q,1,10,902+slot,1,802+slot,7,99,4,
          slot+1,buy,100,31},q,0,301+slot,0,0,4};
}

void reference_limits_and_layout_identity() {
  test::MemoryFixture f;
  auto r=range;
  const auto make=[&] { return Directory::make(r,3,7,entries,f.slots); };
  const auto dense=make();
  assert(dense && dense->reference(submit(4,1),0,entries[0])==second);
  r.dense=false;
  const auto original=make();
  assert(original && original->binding()!=dense->binding());
  assert(original->reference(submit(4,1),0,entries[0])==base+386);
  r=range;
  // Exercise the decimal boundary without allocating a quote history of that size.
  r.max_quote=450000000000ULL;
  const auto full=make();
  const auto last=submit(r.max_quote,63);
  assert(full && full->reference(last,1,entries[1])==999999999999ULL);
  assert(full->lookup(3,7,999999999999ULL)==entries[1]);
  assert(!full->lookup(3,7,1000000000000ULL) && !full->lookup(3,7,base-1));
  assert(!full->reference(submit(r.max_quote+1,63),1,entries[1]));
  auto wrong=last;
  --wrong.plan.risk_token;
  assert(!full->matches(wrong,999999999999ULL));
  assert(!full->reference(submit(1,1),1,entries[1]));
  ++r.max_quote;
  assert(!make());
  r.max_quote=UINT64_MAX;
  assert(!make());
}

struct Fixture : test::MemoryFixture {
  Fixture() { strategy.max_sequence=range.max_quote; }
  auto directory() const { return Directory::make(range,3,7,entries,slots); }
  auto owner(std::optional<std::size_t> budget={}) const {
    return InMemoryExecutionV1(this->scope,4,stream,31,initial,orders,slots,32,
        strategy,reference,MemoryProtectionV1{20241128,0,0,73,budget});
  }
};

// Private events do not name the strategy directory or parent plan. Even an
// accurate working order and a valid empty sidecar cannot release a new sender.
void private_stream_cannot_strip_directory(bool dense,bool pooled) {
  Fixture f;
  auto r=range;
  r.dense=dense;
  r.pooled=pooled;
  const auto directory=Directory::make(r,3,7,entries,f.slots);
  using A=CounterParentAllocationV1;
  const auto parents=pooled ? A::make(
      std::array{A::Parent{1,entries[0],2},A::Parent{2,entries[1],2}},
      std::array{A::Child{0,entries[1],{{1,2},{2,2}}}}) : nullptr;
  const auto instance=[&] {
    return InMemoryExecutionV1(f.scope,8,f.stream,31,f.initial,f.orders,f.slots,32,
        f.strategy,f.reference,MemoryProtectionV1{20241128,0,0,73});
  };
  auto owner=instance();
  SimulatedCounterV1 empty(scope,8,1,1),venue(scope,8,64,512);
  assert(empty.fence_and_close({0,0,1,0,account}) && owner.start_empty(empty,99)==Recovery::Ready);
  const auto permit=owner.bind_gateway(venue,directory,parents);
  Fact sent{};
  assert(permit && owner.try_route(f.quote(1),105,sent,beta)==Status::HandedOff);
  const Fact ack{0,Kind::Accepted,sent.plan,1,2,702};
  std::thread receiver([&] {
    Fact got{};
    Word ref{};
    assert(venue.bind_receiver(permit) && venue.try_receive(105,got,&ref)==Receive::Accepted && ref==first);
    assert(venue.record(scope,ack));
  });
  receiver.join();
  assert(owner.try_report(scope,ack)==Status::ReportApplied && owner.retire_gateway());
  const std::array orders{CounterOrderQueryV1{902,buy,100,4,0,4,State::Working}};
  assert(venue.fence_and_close({1,2,2,0,account},orders));
  char path[]="/tmp/gtrader-allocation-XXXXXX";
  assert(::mkdtemp(path));
  {
    MemorySidecarV1 sidecar(std::filesystem::path(path)/"empty",scope,MemorySidecarOpenModeV1::CreateNew);
    auto next=instance();
    assert(sidecar.healthy());
    const auto result=sidecar.restore_owner(next,venue,105,1);
    Fact out{};
    assert(next.try_route(f.quote(2),106,out)==Status::ReconcileRequired && out==Fact{});
    assert(next.try_cancel(86,991,out)==Status::Unavailable && out==Fact{});
    assert(result==Recovery::Unavailable && !next.pending());
  }
  std::filesystem::remove_all(path);
}

// A quiet or locally denied quote is absent from the broker's orders.
// Retiring a live receiver must not turn that into a fresh empty account.
void preserve_private_watermarks(int scenario) {
  Fixture f;
  const Word limit=scenario==2 ? 1 : 4;
  const auto instance=[&] {
    return InMemoryExecutionV1(f.scope,limit,f.stream,31,f.initial,f.orders,f.slots,32,
        f.strategy,f.reference,MemoryProtectionV1{20241128,0,0,73,1});
  };
  SimulatedCounterV1 empty(scope,limit,1,1),venue(scope,limit,64,512);
  auto owner=instance();
  assert(empty.fence_and_close({0,0,1,0,account}) && owner.start_empty(empty,99)==Recovery::Ready);
  assert(owner.bind_gateway(venue));
  Fact out{};
  const Word last=scenario ? 1 : 0,barrier=last ? 101 : 99;
  if (last) {
    auto q=f.quote(1);
    if (scenario==1) q.ask_ticks=105;
    assert(owner.try_route(q,105,out)==(scenario==1 ? Status::NoSignal : Status::RiskRejected));
    assert(owner.try_route(f.quote(2),106,out)==Status::QuoteCapacity);
  }
  assert(owner.retire_gateway() && !owner.pending());
  assert(venue.fence_and_close({0,0,1,0,account}));
  auto next=instance();
  assert(next.start_empty(venue,last ? barrier : barrier-1)==Recovery::Incomplete);
  char path[]="/tmp/gtrader-watermark-XXXXXX";
  assert(::mkdtemp(path));
  {
    MemorySidecarV1 sidecar(std::filesystem::path(path)/"empty",scope,MemorySidecarOpenModeV1::CreateNew);
    assert(sidecar.restore_owner(next,venue,barrier-1,last)==Recovery::Incomplete);
    assert(!next.remaining_quote_capacity() && next.healthy());
    assert(sidecar.restore_owner(next,venue,barrier,last)==Recovery::Ready);
    assert(next.remaining_quote_capacity()==1);
    if (last) assert(next.try_route(f.quote(1),105,out)==Status::Unavailable);
    auto quiet=f.quote(last+1);
    quiet.ask_ticks=105;
    assert(next.try_route(quiet,105+last,out)==Status::NoSignal);
    assert(next.remaining_quote_capacity()==0);
  }
  std::filesystem::remove_all(path);
}

void reject_undersized_future_order() {
  Fixture f;
  f.orders.back().lots=f.strategy.lots-1;
  auto owner=f.owner();
  SimulatedCounterV1 empty(scope,4,1,1),venue(scope,4,64,512);
  assert(empty.fence_and_close({0,0,1,0,account}) && owner.start_empty(empty,99)==Recovery::Ready);
  assert(owner.healthy() && f.directory() && !owner.bind_gateway(venue,f.directory()));
}

// Isolated two-guest fixture. The surviving coordinator holds the actual
// accepted transcript, never a grant. All 23 logical fields must agree.
std::string wire(Word reference,const Fact& fact) {
  std::ostringstream out;
  out<<"FACT "<<reference;
  for (auto word:memory_route_words_v1(fact)) out<<' '<<word;
  return out.str();
}

bool read_exact(const std::string& expected) {
  std::string row;
  return std::getline(std::cin>>std::ws,row) && row==expected;
}

Fact vm_fill() { return {0,Kind::Fill,submit(1,0).plan,1,2,702,0x4631,0,4,99}; }
Fact vm_working() { return {0,Kind::Accepted,submit(4,1).plan,4,3,703}; }

// No sidecar consumer. A local limit rejection records no external order.
// After the first fill the next success must still take slot 1, not 2.
void submit_across_local_rejections(const Fixture& f,bool remote=false) {
  auto owner=f.owner();
  SimulatedCounterV1 empty(scope,4,1,1),venue(scope,4,64,512);
  assert(empty.fence_and_close({0,0,1,0,account}) && owner.start_empty(empty,99)==Recovery::Ready);
  const auto permit=owner.bind_gateway(venue,f.directory());
  assert(permit);
  Fact sent{},none{};
  assert(owner.try_route(f.quote(1),105,none)==Status::Unavailable && none==Fact{});
  assert(owner.try_route(f.quote(1),105,none,{0,entries[1]})==Status::Unavailable);
  assert(owner.try_route(f.quote(1),105,sent,beta)==Status::HandedOff && sent==submit(1,0));
  assert(owner.try_route(f.quote(2),106,none,alpha)==Status::RiskRejected && none==Fact{});
  assert(owner.try_route(f.quote(2),106,none,alpha)==Status::Replay && owner.pending()==1);
  auto quiet=f.quote(3);
  quiet.ask_ticks=105;
  assert(owner.try_route(quiet,107,none,beta)==Status::NoSignal);
  std::binary_semaphore filled{0},sent_second{0};
  const Fact fill{0,Kind::Fill,sent.plan,1,2,702,0x4631,0,4,99}; // Trade ID "F1".
  std::thread receiver([&] {
    Fact got{};
    Word ref{};
    assert(venue.bind_receiver(permit) && venue.try_receive(107,got)==Receive::Rejected);
    assert(venue.try_receive(107,got,&ref)==Receive::Accepted && got==submit(1,0) && ref==first);
    if (remote) {
      std::cout<<wire(ref,got)<<std::endl;
      assert(read_exact(wire(first,fill)));
    }
    assert(venue.record(scope,fill));
    filled.release();
    sent_second.acquire();
    assert(venue.try_receive(108,got,&ref)==Receive::Accepted && got==submit(4,1) && ref==second);
    if (remote) {
      std::cout<<wire(ref,got)<<std::endl;
      assert(read_exact(wire(second,vm_working())));
      assert(venue.record(scope,vm_working()));
    }
    assert(venue.try_receive(108,got,&ref)==Receive::Empty && !ref);
  });
  filled.acquire();
  assert(owner.try_report(scope,fill)==Status::ReportApplied && owner.reserved_lots()==0);
  assert(owner.try_route(f.quote(4),108,sent,alpha)==Status::HandedOff && sent==submit(4,1));
  sent_second.release();
  receiver.join();
  if (remote) assert(owner.try_report(scope,vm_working())==Status::ReportApplied);
  // A verified quote tail larger than the order capacity must not burn
  // every remaining slot on the next handoff.
  for (Word q=5;q<70;++q) {
    quiet=f.quote(q);
    quiet.ask_ticks=105;
    assert(owner.try_route(quiet,104+q,none,beta)==Status::NoSignal);
  }
  assert(owner.try_route(f.quote(70),174,none,beta)==Status::RiskRejected);
  if (remote) {
    assert(owner.pending()==4 && owner.position_lots()==4 && owner.reserved_lots()==4);
    std::cout<<"ISSUER 70 4 4"<<std::endl;
    for (;;) ::pause();
  }
  assert(owner.pending()==3 && !owner.delivered() && owner.retire_gateway());
  assert(venue.orders().size()==2 && venue.facts().size()==3);
}

void exhausted_receipts_still_allow_cancellation() {
  Fixture f;
  auto owner=f.owner();
  SimulatedCounterV1 empty(scope,4,1,1),venue(scope,4,64,512);
  assert(empty.fence_and_close({0,0,1,0,account}) && owner.start_empty(empty,99)==Recovery::Ready);
  const auto permit=owner.bind_gateway(venue,f.directory());
  Fact sent{},none{},cancel{};
  assert(permit && owner.try_route(f.quote(1),105,sent,beta)==Status::HandedOff);
  const Fact cancelled{0,Kind::Cancelled,sent.plan,1,2,1100,0,991,4};
  std::binary_semaphore received{0},cancel_ready{0};
  std::thread receiver([&] {
    Fact got{};
    Word ref{};
    assert(venue.bind_receiver(permit));
    assert(venue.try_receive(105,got,&ref)==Receive::Accepted && got==sent && ref==first);
    received.release();
    cancel_ready.acquire();
    assert(venue.try_receive(169,got,&ref)==Receive::Accepted && got==cancel && ref==first);
    assert(venue.try_receive(169,got,&ref)==Receive::Empty && venue.record(scope,cancelled));
  });
  received.acquire();
  for (Word q=2;q<=range.slots;++q)
    assert(owner.try_route(f.quote(q),104+q,none,alpha)==Status::RiskRejected && none==Fact{});
  assert(owner.pending()==1 && !owner.completed_commands() && owner.reserved_lots()==4);
  assert(owner.try_route(f.quote(65),169,none,alpha)==Status::SlotsExhausted && none==Fact{});
  assert(owner.try_route(f.quote(64),168,none,alpha)==Status::Replay);
  assert(owner.try_cancel(86,991,cancel)==Status::CancelRequested);
  cancel_ready.release();
  receiver.join();
  assert(owner.try_report(scope,cancelled)==Status::ReportApplied);
  assert(owner.try_route(f.quote(65),169,none,alpha)==Status::SlotsExhausted && none==Fact{});
  assert(owner.pending()==3 && owner.healthy() && owner.retire_gateway());
}

// Independent issued-reference evidence and query rows both arrive in
// reverse order. Only the successful submits at quotes 1 and 4 took slots.
struct Cut : Fixture {
  CounterAuthorityV1 a{};
  CounterSnapshotV1 q{};
  static CounterAccountV1 account_key() {
    return {"SIM","investor","unit","EX","F","cash","USD","futures",20241128};
  }
  explicit Cut(bool enumerate,bool cancelled=false) {
    a.reference=reference;
    a.scope=::scope;
    a.account=account_key();
    a.login={3,7,20241128,"SIM",std::to_string(second)};
    q.login=a.login;
    a.parent_orders=a.unsettled_adjustments=a.missing_originals=0;
    a.cut=91+cancelled;
    a.retired_epoch=42+cancelled;
    a.exclusive_epoch=a.retired_epoch+1;
    a.query_requests={11,12,13,14};
    a.config_version=73;
    a.strategy=strategy;
    a.old_sender_isolated=a.exclusive=a.final_cut=true;
    a.request_count=2+cancelled;
    a.order_count=2;
    a.trade_count=1;
    a.last_quote=70;
    a.quote_barrier=170;
    a.receiver_barrier_ns=171;
    a.max_lots=4;
    a.required_settlement={20241127,17,0};
    a.opening={a.account,{20241127,17,0},176,true,true};
    a.margin_per_lot=10;
    a.fee_per_lot=1;
    a.strategy_directory=directory();
    assert(a.strategy_directory);
    a.issued_strategy_binding=a.strategy_directory->binding();
    if (enumerate) {
      a.enumerated.emplace(CounterEnumerationV1{range,3,7,a.cut,11,12,true,true,true,{}});
    } else {
      auto& proof=a.numbered.emplace();
      proof.range=range;
      proof.sources={{3,7,{second,first}}};
    }
    if (cancelled) (enumerate ? a.enumerated->cancels : a.numbered->cancels).emplace(second,991);
    q.account=a.account;
    for (std::size_t i=0;i<q.ends.size();++i) q.ends[i]={a.query_requests[i],a.cut,true,0};
    q.orders={
        {{3,7,std::to_string(second)},"E2",buy,100,4,0,4,State::Working,true,true},
        {{3,7,std::to_string(first)},"E1",buy,100,4,4,0,State::Filled,true,true}};
    q.trades={{"E1",std::to_string(first),"F1",buy,4,99,true}};
    q.position=CounterPositionV1{4,0,0,0,0,0,40,40};
    q.funds=CounterFundsV1{172,88,40,40,0,4,4};
    if (cancelled) {
      q.orders.front().status=State::Cancelled;
      q.orders.front().working=0;
      q.position->frozen_margin=0;
      q.funds=CounterFundsV1{172,132,40,0,0,0,4};
    }
  }
};

// The retired process accepted an order that filled and another that still
// works. No private facts or sidecar cross the process boundary.
using Receiver=LeasedCounterV1;
using Dispatch=CounterDispatchV1;
using Clock=std::chrono::steady_clock;
Clock::time_point receiver_exit(const LeasedCounterConfigV1& config,Receiver::Anchor id,
                                bool wait_for_fence=false,bool remote=false) {
  int control[2];
  assert(!::socketpair(AF_UNIX,SOCK_STREAM,0,control));
  const auto pid=::fork();
  assert(pid>=0);
  if (!pid) {
    ::close(control[0]);
    Receiver prior(config,id,64,512);
    const auto live=prior.activate(prior.cut().value(),0,51,0,100);
    Word ref{};
    const auto first_order=submit(1,0),working=submit(4,1);
    const Fixture f;
    const auto timing=[&](const Fact& command) {
      const auto q=f.quote(command.quote_sequence);
      return MemoryDispatchTimeV1{q.exchange_time_ns,q.receive_time_ns,104+q.sequence,
                                  f.strategy.max_age_ns};
    };
    if (remote) assert(read_exact(wire(first,first_order)));
    assert(live && prior.try_command(*live,1,scope,first_order,first,ref,timing(first_order),105)==
           Dispatch::Applied);
    assert(prior.try_report(scope,{0,Kind::Fill,first_order.plan,1,2,702,0x4631,0,4,99})==
           Dispatch::Applied);
    if (remote) {
      std::cout<<wire(first,vm_fill())<<std::endl;
      assert(read_exact(wire(second,working)));
    }
    assert(prior.try_command(*live,1,scope,working,second,ref,timing(working),108)==Dispatch::Applied);
    assert(prior.try_report(scope,{0,Kind::Accepted,working.plan,4,3,703})==Dispatch::Applied);
    if (remote) std::cout<<wire(second,vm_working())<<std::endl;
    assert(::write(control[1],"Y",1)==1);
    char stop;
    // Only controller loss closes the socket before the forced termination.
    assert(::read(control[1],&stop,1)==0);
    ::_exit(1);
  }
  ::close(control[1]);
  char ready;
  assert(::read(control[0],&ready,1)==1 && ready=='Y');
  if (wait_for_fence) {
    // The old receiver is still alive. No timeout or loss of contact
    // permits the remote controller to certify its termination.
    std::cout<<"live"<<std::endl;
    std::string command;
    if (!(std::cin>>command) || command!="stop") {
      ::close(control[0]);
      ::waitpid(pid,nullptr,0);
      std::exit(3);
    }
  }
  const auto start=Clock::now();
  assert(!::kill(pid,SIGKILL));
  int status{};
  assert(::waitpid(pid,&status,0)==pid && WIFSIGNALED(status) && WTERMSIG(status)==SIGKILL);
  ::close(control[0]);
  return start;
}

void restart_denials(const LeasedCounterConfigV1& config,LeasedCounterV1::Anchor id) {
  const auto initial_size=std::filesystem::file_size(config.path);
  enum Case { NoProof,NoEnd,DoubleGateway,ShortCapacity,ShortOrders,ShortFacts,
              ReportsOpen,WrongDeployment,WrongFile,WrongDevice,
              NoTerm,FutureTerm,NoOwner,OtherDirectory,OtherScope,OtherLimit,OldSender,NotExclusive,
              WrongPosition,WrongFunds,WrongCut,ChangedIntentBase,Count };
  for (int change=NoProof;change<Count;++change) {
    Cut f(true);
    auto cfg=config;
    auto& proof=f.a.receiver_restart.emplace(
        CounterAuthorityV1::ReceiverRestart{id.device,id.inode,config.deployment_id,1,52,true});
    switch (change) {
      case NoProof: f.a.receiver_restart.reset(); break;
      case ReportsOpen: proof.previous_reports_closed=false; break;
      case WrongDeployment: ++proof.deployment_id; break;
      case WrongFile: ++proof.inode; break;
      case WrongDevice: ++proof.device; break;
      case NoTerm: proof.previous_term=0; break;
      case FutureTerm: ++proof.previous_term; break;
      case NoOwner: proof.owner=0; break;
      case OtherDirectory: {
        // Internally consistent query and receipt, but a different installed revision.
        auto changed=entries;
        ++changed[0].revision;
        f.a.strategy_directory=Directory::make(range,3,7,changed,f.slots);
        assert(f.a.strategy_directory);
        f.a.issued_strategy_binding=f.a.strategy_directory->binding();
        break;
      }
      case OtherScope: {
        auto r=range;
        ++r.scope.book_id;
        cfg.scope=r.scope;
        cfg.directory=Directory::make(r,3,7,entries,f.slots);
        assert(cfg.directory);
        break;
      }
      case OtherLimit: ++cfg.max_lots; break;
      case OldSender: f.a.old_sender_isolated=false; break;
      case NotExclusive: f.a.exclusive=false; break;
      case WrongPosition: ++f.q.position->long_today; break;
      case WrongFunds: ++f.q.funds->available; break;
      case WrongCut: ++f.q.ends.back().cut; break;
      case ChangedIntentBase:
        // Even consistent replacement authority and owner settings cannot
        // change IDs that are absent from the venue's query responses.
        ++f.strategy.intent_id_base;
        f.a.strategy=f.strategy;
        break;
    }
    // The receiver must fit the recovered cut and the complete future gateway budget.
    const auto facts=change==ShortCapacity ? 9U : change==ShortFacts ? 511U : 512U;
    LeasedCounterV1 end(cfg,id,change==ShortOrders ? 63U : 64U,facts);
    CounterSendFenceV1 sender(scope,42,CounterSendFenceV1::OriginalIssuer{});
    CounterRecoveryV1 claim(f.a,sender);
    SimulatedCounterV1 gateway(scope,4,64,512);
    auto owner=f.owner();
    const auto plain=change==NoEnd || change==DoubleGateway ? &gateway : nullptr;
    assert(claim.restore(owner,f.q,nullptr,plain,
                         change==NoEnd ? nullptr : &end)!=Recovery::Ready);
    assert(!owner.healthy() && !claim.receiver_permit() && !claim.recovered_channel());
    assert(!owner.position_lots() && !owner.reserved_lots() && !claim.account_cut(f.q.account));
    assert(!claim.strategy_for_order(f.q.account,f.q.orders.front().client,"E2"));
    assert(!claim.known_fill(f.q.account,f.q.trades.front()));
    if (change==ShortCapacity) {
      // A failed receiver bind still requires a lease on the next attempt.
      Cut retry(true);
      CounterRecoveryV1 fallback(retry.a,sender);
      auto next=retry.owner();
      SimulatedCounterV1 ordinary(scope,4,64,512);
      assert(!retry.a.receiver_restart);
      assert(fallback.restore(next,retry.q,nullptr,&ordinary)!=Recovery::Ready);
      assert(!next.healthy() && !fallback.receiver_permit() && !fallback.recovered_channel());
      assert(!fallback.account_cut(retry.q.account));
    }
    assert(std::filesystem::file_size(config.path)==initial_size);
  }
}

// The two plans agree on every historical child. Only the unsubmitted
// child's economic owners can distinguish a substituted restart plan.
auto restart_plan(bool changed=false) {
  using A=CounterParentAllocationV1;
  return A::make(std::array{A::Parent{1,alpha.instance,7},A::Parent{2,beta.instance,7}},
      std::array{A::Child{0,beta.instance,{{1,2},{2,2}}},
                 A::Child{1,alpha.instance,{{1,1},{2,3}}},
                 A::Child{2,beta.instance,{{1,changed ? 3U : 2U},{2,changed ? 1U : 2U}}}});
}

void resume_nonempty_receiver(bool enumerate,bool measure=false,bool pooled=false,bool witnessed=false,
                              bool relocate=false,std::string_view host={}) {
  const bool trace=measure && std::getenv("GTRADER_TRACE_HOT_PATH");
  const bool inject=trace && std::getenv("GTRADER_TRACE_HOT_PATH_INJECT_IO");
  const auto mark=[&](std::string_view s) {
    test::memory_window(trace,s);
  };
  char path[]="/tmp/gtrader-restart-XXXXXX";
  assert(::mkdtemp(path));
  auto numbers=range;
  numbers.pooled=pooled;
  LeasedCounterConfigV1 config{std::filesystem::path(path)/"receiver",scope,4,55,Fixture{}.strategy,
      Directory::make(numbers,3,7,entries,Fixture{}.slots),pooled ? restart_plan() : nullptr};
  assert(config.directory && (!pooled || config.parents));
  if (relocate && !witnessed) {
    // Regression control. The separate --relocate run uses the durable peer.
    config.witness_id=777;
    config.confirm=[](const LeasedCounterConfigV1::Request& row) {
      return row[0]==777 && row[4]>=1 && row[4]<=3 &&
             row[3]==(row[4]==1 ? 55U : 56U) && row[5]==50+row[4];
    };
  }
  if (witnessed) {
    config.witness_id=777;
    config.confirm=[](const LeasedCounterConfigV1::Request& request) {
      std::cout<<"grant";
      for (auto v:request) std::cout<<' '<<v;
      std::cout<<std::endl;
      std::string ack;
      if (!(std::cin>>ack) || ack!="committed") return false;
      for (auto expected:request) {
        Word received{};
        if (!(std::cin>>received) || received!=expected) return false;
      }
      return true;
    };
  }
  const auto receipt=pooled ?
      counter_parent_binding_v1(Cut::account_key(),*config.directory,*config.parents) : "";
  const auto authorize=[&](Cut& state,bool substitute=false) {
    if (!pooled) return;
    auto& a=state.a;
    a.strategy_directory=config.directory;
    a.issued_strategy_binding=config.directory->binding();
    (a.enumerated ? a.enumerated->range : a.numbered->range)=numbers;
    a.parent_orders=2;
    a.parent_allocation=restart_plan(substitute);
    a.issued_parent_binding=substitute ?
        counter_parent_binding_v1(a.account,*a.strategy_directory,*a.parent_allocation) : receipt;
    assert(!substitute || a.issued_parent_binding!=receipt);
    a.parent_continuation.emplace(CounterAuthorityV1::ParentContinuation{
        a.issued_parent_binding,a.strategy,a.cut,a.exclusive_epoch,a.last_quote,a.quote_barrier,2,3});
  };
  const bool origin=host=="--vm-origin",arrival=host=="--vm-arrive";
  auto pinned=Receiver::migration_terms(config);
  Receiver::Anchor id{};
  auto start=Clock::now();
  // Losing the first replacement's grant reply consumes that term.
  // After independent isolation, another fresh deployment must advance it.
  const Word term=host=="--rehome" ? 3 : 2;
  const Word principal=50+term;
  if (arrival || host=="--arrive" || host=="--lost-grant" || host=="--rehome") {
    // The controller sends the original, fixed-size binary binding before
    // any grant. Never reconstruct the lost anchor on the new host.
    std::string original(pinned.size(),'\0');
    if (!std::cin.read(original.data(),original.size()) || original!=pinned) {
      std::filesystem::remove_all(path);
      std::exit(2);
    }
    if (arrival && !(read_exact(wire(first,submit(1,0))) && read_exact(wire(first,vm_fill())) &&
                     read_exact(wire(second,submit(4,1))) && read_exact(wire(second,vm_working())) &&
                     read_exact("ISSUER 70 4 4"))) {
      std::filesystem::remove_all(path);
      std::exit(2);
    }
    pinned=std::move(original);
  } else {
    if (origin || host=="--depart" || host=="--partition") {
      assert(!pinned.empty());
      std::cout<<pinned.size()<<'\n'<<pinned<<std::flush;
    }
    id=Receiver::provision(config).value();
    start=receiver_exit(config,id,origin || host=="--partition",origin);
    if (relocate) assert(std::filesystem::remove(config.path));
    if (origin || host=="--depart" || host=="--partition") {
      // Only a reaped SIGKILL and a clean controller exit permit arrival.
      std::filesystem::remove_all(path);
      return;
    }
  }
  if (relocate) {
    assert(config.witness_id && measure && !pinned.empty());
    config.path=std::filesystem::path(path)/"replacement";
    config.deployment_id=54+term;
    config.retired_host_term=term-1;
    assert(!pinned.empty() && !Receiver::provision(config));
    config.original_terms=pinned;
    auto substituted=config;
    ++substituted.max_lots;
    assert(!Receiver::provision(substituted));
    id=Receiver::provision(config).value();
    Receiver blank(config,id,64,512);
    assert(!blank.activate(blank.cut().value(),0,principal,0,100));
    assert(!blank.activate(blank.cut().value(),term-1,principal,70,170));
  }
  if ((!measure || relocate) && !pooled && term==2) restart_denials(config,id);
  if (!measure && pooled) {
    // Neither a replacement authorization nor a replacement receiver can
    // revise an unsubmitted child's shares. Even replacing both must fail
    // against the original lease established before the first order.
    auto altered=config;
    altered.parents=restart_plan(true);
    assert(altered.parents && altered.parents->fits(*config.directory,4));
    const auto initial_size=std::filesystem::file_size(config.path);
    enum Replacement { AuthorityOnly,ReceiverOnly,Both };
    for (auto change:{AuthorityOnly,ReceiverOnly,Both}) {
      Cut other(enumerate);
      authorize(other,change!=ReceiverOnly);
      other.a.receiver_restart.emplace(CounterAuthorityV1::ReceiverRestart{
          id.device,id.inode,config.deployment_id,term-1,principal,true});
      Receiver attempt(change==AuthorityOnly ? config : altered,id,64,512);
      auto cold=other.owner();
      CounterSendFenceV1 fence(scope,42,CounterSendFenceV1::OriginalIssuer{});
      CounterRecoveryV1 rejected(other.a,fence);
      assert(rejected.restore(cold,other.q,nullptr,nullptr,&attempt)!=Recovery::Ready);
      assert(!cold.healthy() && !rejected.receiver_permit() && !rejected.recovered_channel());
      assert(std::filesystem::file_size(config.path)==initial_size);
    }
  }
  Cut f(enumerate);
  authorize(f);
  f.a.receiver_restart.emplace(CounterAuthorityV1::ReceiverRestart{id.device,id.inode,config.deployment_id,term-1,principal,true});
  Receiver end(config,id,64,512);
  auto owner=f.owner();
  CounterSendFenceV1 sender(scope,42,CounterSendFenceV1::OriginalIssuer{});
  CounterRecoveryV1 claim(f.a,sender);
  if (!enumerate) {
    // Correct an overstated lease term without discarding the checked prefix.
    Cut wrong(true);
    authorize(wrong);
    wrong.a.receiver_restart.emplace(CounterAuthorityV1::ReceiverRestart{
        id.device,id.inode,config.deployment_id,term,principal,true});
    Receiver attempt(config,id,64,512);
    auto other=wrong.owner();
    CounterRecoveryV1 failed(wrong.a,sender);
    assert(failed.restore(other,wrong.q,nullptr,nullptr,&attempt)!=Recovery::Ready);
    assert(!failed.recovered_channel() && !failed.receiver_permit());
  }
  assert(!end.activate(end.cut().value(),term-1,principal,70,170));
  const auto restored=claim.restore(owner,f.q,nullptr,nullptr,&end);
  if (host=="--lost-grant") {
    assert(restored!=Recovery::Ready && !owner.healthy() &&
           !claim.receiver_permit() && !claim.recovered_channel());
    Fact refused{};
    assert(owner.try_route(f.quote(71),175,refused,beta)!=Status::HandedOff && refused==Fact{});
    std::filesystem::remove_all(path);
    std::cout<<"isolated"<<std::endl;
    return;
  }
  assert(restored==Recovery::Ready);
  const auto ready=Clock::now();
  assert(owner.position_lots()==4 && owner.reserved_lots()==4 && owner.pending()==4);
  const auto* live=claim.recovered_channel();
  assert(live && claim.receiver_permit() && !end.cut());
  if (pooled) {
    using A=CounterParentAllocationV1;
    assert(!claim.strategy_for_order(f.q.account,f.q.orders.front().client,"E2"));
    assert(!claim.strategy_for_trade(f.q.account,f.q.trades.front()));
    assert(std::ranges::equal(claim.allocations_for_trade(f.q.account,f.q.trades.front()),
                              std::array{A::Share{1,2},A::Share{2,2}}));
    assert(std::ranges::equal(claim.allocations_for_order(f.q.account,f.q.orders.front().client,"E2"),
                              std::array{A::Share{1,1},A::Share{2,3}}));
    const auto* one=claim.parent_state(f.q.account,1);
    const auto* two=claim.parent_state(f.q.account,2);
    assert(one && two && one->filled==2 && one->working==1 && one->remaining==4);
    assert(two->filled==2 && two->working==3 && two->remaining==2);
  } else {
    assert(claim.strategy_for_order(f.q.account,f.q.orders.front().client,"E2")==alpha.instance);
    assert(claim.strategy_for_trade(f.q.account,f.q.trades.front())==beta.instance);
  }
  assert(claim.replay_fill(owner,f.q.account,f.q.trades.front())==Status::Replay);
  Fact cancel{},none{};
  mark("GTRADER_HOT_BEGIN:restart_order_cancel\n");
  assert(owner.try_route(f.quote(70),174,none,beta)==Status::Unavailable && none==Fact{});
  assert(owner.try_cancel(87,991,cancel)==Status::CancelRequested);
  mark("GTRADER_HOT_END:restart_order_cancel\n");
  const Fact cancelled{0,Kind::Cancelled,cancel.plan,4,4,1100,0,991,4};
  assert(end.try_report(scope,cancelled)==Dispatch::Fenced);
  std::thread receiver([&] {
    Fact got{};
    Word ref{};
    assert(end.bind_receiver(claim.receiver_permit()));
    mark("GTRADER_HOT_BEGIN:restart_receive_cancel\n");
    if (inject) {
      const int fd=::open("/dev/null",O_WRONLY);
      assert(fd>=0 && !::close(fd));
    }
    assert(end.try_command(*live,term,scope,cancel,second,ref,{},0)==Dispatch::Fenced && !ref);
    assert(end.try_receive(*live,term-1,174,got,ref)==Dispatch::Fenced && got==Fact{} && !ref);
    assert(end.try_receive(*live,term,174,got,ref)==Dispatch::Applied && got==cancel && ref==second);
    assert(end.try_receive(*live,term,174,got,ref)==Dispatch::Busy && got==Fact{} && !ref);
    assert(end.try_report(scope,cancelled)==Dispatch::Applied);
    assert(end.try_report(scope,cancelled)==Dispatch::Replay);
    mark("GTRADER_HOT_END:restart_receive_cancel\n");
  });
  receiver.join();
  mark("GTRADER_HOT_BEGIN:restart_cancel_ack\n");
  assert(owner.try_report(scope,cancelled)==Status::ReportApplied);
  mark("GTRADER_HOT_END:restart_cancel_ack\n");
  const auto protected_at=Clock::now();
  assert(owner.retire_gateway() && owner.pending()==6 && !owner.delivered());

  // An independently started controller cannot acquire the still-held lease.
  const CounterAuthorityV1::ReceiverRestart second_grant{id.device,id.inode,config.deployment_id,term,principal+1,true};
  if (!measure) {
    Cut competing(true,true);
    authorize(competing);
    competing.a.receiver_restart=second_grant;
    auto other=competing.owner();
    Receiver blocked(config,id,64,512);
    CounterSendFenceV1 competing_sender(scope,43,CounterSendFenceV1::OriginalIssuer{});
    CounterRecoveryV1 loser(competing.a,competing_sender);
    assert(loser.restore(other,competing.q,nullptr,nullptr,&blocked)!=Recovery::Ready);
    assert(!other.healthy() && !loser.receiver_permit() && !loser.recovered_channel());
    assert(!blocked.activate(blocked.cut().value(),term,principal+1,70,170));
  }
  assert(end.revoke(*live));
  const auto out=end.cut().value();
  assert(out.term==term && out.last_quote==70 && out.orders==2 && out.facts==6 &&
         out.position==4 && !out.reserved && !out.isolated);
  assert(!end.activate(out,term,principal+1,70,170));

  // Persist the recovered prefix only after cancellation. The next handoff
  // must match it and the closed account before making a fresh decision.
  const auto file=std::filesystem::path(path)/"facts";
  std::thread drain([&] {
    MemorySidecarV1 writer(file,scope,MemorySidecarOpenModeV1::CreateNew);
    assert(writer.consume_batch(owner,32)==MemorySidecarStepV1::Stored && owner.delivered()==6);
  });
  drain.join();
  Cut next(!enumerate,true);
  authorize(next);
  next.a.receiver_restart=second_grant;
  next.a.minimum_local_delivery=6;
  auto successor=next.owner();
  Receiver final(config,id,64,512);
  CounterRecoveryV1 resume(next.a,sender);
  {
    MemorySidecarV1 local(file,scope,MemorySidecarOpenModeV1::RecoverExisting);
    assert(local.facts().size()==6 && local.facts()[4].kind==Kind::CancelRequest &&
           local.facts()[5].cancel_request_id==991);
    assert(resume.restore(successor,next.q,&local,nullptr,&final)==Recovery::Ready);
  }
  const auto* active=resume.recovered_channel();
  assert(active && successor.delivered()==6 && !successor.pending());
  if (pooled) {
    for (Word parent:{1,2}) {
      const auto* state=resume.parent_state(next.q.account,parent);
      assert(state && state->filled==2 && !state->working && state->remaining==5);
    }
  }
  Fact sent{};
  mark("GTRADER_HOT_BEGIN:restart_submit\n");
  assert(successor.try_route(next.quote(71),175,sent,beta)==Status::HandedOff);
  if (pooled)
    assert(successor.try_route(next.quote(71),175,none,beta)==Status::Replay && none==Fact{});
  mark("GTRADER_HOT_END:restart_submit\n");
  assert(sent==submit(71,2));
  const Fact fill{0,Kind::Fill,sent.plan,71,5,1101,0x4632,0,4,99};
  std::thread resumed([&] {
    Fact got{};
    Word ref{};
    assert(final.bind_receiver(resume.receiver_permit()));
    mark("GTRADER_HOT_BEGIN:restart_receive_order\n");
    assert(final.try_receive(*live,term+1,175,got,ref)==Dispatch::Fenced && !ref);
    assert(final.try_receive(*active,term+1,175,got,ref)==Dispatch::Applied && got==sent && ref==base+141);
    if (arrival) std::cout<<"RECEIVED "<<ref<<std::endl;
    assert(final.try_report(scope,fill)==Dispatch::Applied);
    assert(final.try_report(scope,fill)==Dispatch::Replay);
    mark("GTRADER_HOT_END:restart_receive_order\n");
  });
  resumed.join();
  mark("GTRADER_HOT_BEGIN:restart_fill\n");
  assert(successor.try_report(scope,fill)==Status::ReportApplied && successor.position_lots()==8);
  mark("GTRADER_HOT_END:restart_fill\n");
  const auto filled_at=Clock::now();
  assert(successor.retire_gateway() && final.revoke(*active));
  const auto closed=final.cut().value();
  assert(closed.term==term+1 && closed.orders==3 && closed.facts==8 && !closed.reserved &&
         closed.position==8 && closed.last_quote==71 && !closed.isolated);
  std::thread persist([&] {
    MemorySidecarV1 writer(file,scope,MemorySidecarOpenModeV1::RecoverExisting);
    assert(writer.consume_batch(successor,32)==MemorySidecarStepV1::Stored);
  });
  persist.join();
  MemorySidecarV1 check(file,scope,MemorySidecarOpenModeV1::RecoverExisting);
  // Query-only reports have new projection event IDs, never the lost packet IDs.
  std::array expected{
      submit(1,0),Fact{0,Kind::Fill,submit(1,0).plan,1,2,UINT64_MAX,0x4631,0,4,99},
      submit(4,1),Fact{0,Kind::Accepted,submit(4,1).plan,4,3,UINT64_MAX-1},
      cancel,cancelled,sent,fill};
  assert(check.facts().size()==expected.size() && successor.delivered()==expected.size());
  for (std::size_t i=0;i<expected.size();++i) {
    expected[i].delivery_sequence=i+1;
    assert(check.facts()[i]==expected[i]);
  }
  if (arrival) std::cout<<"VERIFIED "<<check.facts().size()<<" 8 0"<<std::endl;
  if (measure && !witnessed && !relocate) {
    const auto us=[&](auto t) {
      return static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(t-start).count());
    };
    std::printf("ready_us=%lld cancel_us=%lld fill_us=%lld verified=%zu\n",
                us(ready),us(protected_at),us(filled_at),check.facts().size());
  }
  std::filesystem::remove_all(path);
}

// One working order needs six protected slots. Reconstructed records still
// gate new risk, but are already present in the receiver's immutable slots.
void restart_at_capacity(std::size_t capacity) {
  char path[]="/tmp/gtrader-pressure-XXXXXX";
  assert(::mkdtemp(path));
  Cut f(true);
  f.a.max_lots=8;
  const LeasedCounterConfigV1 config{std::filesystem::path(path)/"receiver",scope,8,55,f.strategy,f.directory()};
  const auto id=Receiver::provision(config).value();
  receiver_exit(config,id);
  f.a.receiver_restart.emplace(CounterAuthorityV1::ReceiverRestart{id.device,id.inode,55,1,52,true});
  Receiver end(config,id,64,512);
  InMemoryExecutionV1 owner(f.scope,8,f.stream,31,f.initial,f.orders,f.slots,capacity,
      f.strategy,f.reference,MemoryProtectionV1{20241128,4,1,73}.as_storage_control());
  CounterSendFenceV1 sender(scope,42,CounterSendFenceV1::OriginalIssuer{});
  CounterRecoveryV1 claim(f.a,sender);
  const auto result=claim.restore(owner,f.q,nullptr,nullptr,&end);
  assert(result==Recovery::Ready && owner.throttled() && owner.pending()==4 && !owner.queued() &&
         owner.protected_slots()==6 && !owner.delivered());
  const auto& channel=*claim.recovered_channel();
  const auto file=std::filesystem::path(path)/"facts";
  struct Stall {
    std::binary_semaphore reached{0},resume{0};
    bool first=true;
    void pause() {
      reached.release();
      assert(resume.try_acquire_for(std::chrono::seconds(10)));
    }
    void wait() { assert(reached.try_acquire_for(std::chrono::seconds(10))); }
    static int sync(void* p,int fd) noexcept {
      auto& stall=*static_cast<Stall*>(p);
      if (std::exchange(stall.first,false)) stall.pause();
      return ::fsync(fd);
    }
  } stall;
  using Mode=MemorySidecarOpenModeV1;
  using Step=MemorySidecarStepV1;
  std::thread writer([&] {
    MemorySidecarV1 log(file,scope,Mode::CreateNew,{&stall,nullptr,Stall::sync});
    assert(log.consume_batch(owner,4)==Step::Stored);
    assert(log.consume_batch(owner,4)==Step::Stored);
    stall.pause();
    assert(log.consume_one(owner)==Step::Stored);
    stall.pause();
    assert(log.consume_one(owner)==Step::Stored && log.healthy());
  });
  stall.wait();
  Fact blocked{},cancel{};
  assert(owner.try_route(f.quote(71),175,blocked,beta)==Status::Backpressure && blocked==Fact{});
  assert(owner.try_cancel(87,991,cancel)==Status::CancelRequested && owner.protected_slots()==5);
  std::array<Fact,5> reports{{{0,Kind::Cancelled,cancel.plan,4,4,1100,0,991,4}}};
  for (Word i=1;i<=4;++i)
    reports[i]={0,Kind::Fill,cancel.plan,4,4+i,1100+i,0x4631+i,0,1,99};
  std::thread gateway([&] {
    assert(end.bind_receiver(claim.receiver_permit()));
    Fact item{};
    Word ref{};
    assert(end.try_receive(channel,2,175,item,ref)==Dispatch::Applied && item==cancel && ref==second);
    for (const auto& report:reports) {
      assert(end.try_report(scope,report)==Dispatch::Applied);
      assert(end.try_report(scope,report)==Dispatch::Replay);
    }
  });
  gateway.join();
  for (std::size_t i=0;i<reports.size();++i) {
    assert(owner.try_report(scope,reports[i])==Status::ReportApplied);
    assert(owner.try_report(scope,reports[i])==Status::Replay);
    assert(owner.protected_slots()==4-i && owner.pending()==6+i && owner.queued()==2+i);
  }
  assert(owner.pending()==10 && !owner.delivered() && owner.position_lots()==8 &&
         owner.reserved_lots()==0 && owner.throttled());
  assert(owner.try_route(f.quote(71),175,blocked,beta)==Status::Backpressure && blocked==Fact{});
  stall.resume.release();
  stall.wait();
  assert(owner.pending()==2 && owner.throttled());
  stall.resume.release();
  stall.wait();
  assert(owner.pending()==1 && !owner.throttled());
  stall.resume.release();
  writer.join();
  assert(owner.delivered()==10 && !owner.pending() && owner.retire_gateway() && end.revoke(channel));
  MemorySidecarV1 log(file,scope,Mode::RecoverExisting);
  assert(log.healthy() && log.facts().size()==10);
  cancel.delivery_sequence=5;
  assert(log.facts()[4]==cancel);
  for (std::size_t i=0;i<reports.size();++i) {
    reports[i].delivery_sequence=6+i;
    assert(log.facts()[5+i]==reports[i]);
  }
  std::filesystem::remove_all(path);
}

// One verified local submit, three missing records, then two live facts.
// The old receiver and its authority can both exit before the first drain.
void write_across_recovery_cut(bool fail_sync,std::size_t batch) {
  char path[]="/tmp/gtrader-suffix-XXXXXX";
  assert(::mkdtemp(path));
  const auto file=std::filesystem::path(path)/"facts";
  using Mode=MemorySidecarOpenModeV1;
  using Step=MemorySidecarStepV1;
  Cut f(true);
  auto owner=f.owner();
  std::array<Fact,6> expected{};
  {
    MemorySidecarV1 initial(file,scope,Mode::CreateNew);
    auto head=submit(1,0);
    head.delivery_sequence=1;
    assert(initial.append(head));
    f.a.minimum_local_delivery=1;
    f.a.confirmed_delivery.emplace(CounterAuthorityV1::DeliveryArchive{
        scope,f.a.account,42,1,{&head,1}});
    CounterSendFenceV1 sender(scope,42,CounterSendFenceV1::OriginalIssuer{});
    SimulatedCounterV1 venue(scope,4,64,512);
    CounterRecoveryV1 claim(f.a,sender);
    assert(claim.restore(owner,f.q,&initial,&venue)==Recovery::Ready);
    assert(owner.pending()==3 && !owner.queued() && owner.delivered()==1);
    Fact cancel{};
    assert(owner.try_cancel(87,991,cancel)==Status::CancelRequested);
    const Fact ack{0,Kind::Cancelled,cancel.plan,4,4,1100,0,991,4};
    std::thread receiver([&] {
      Fact got{};
      Word ref{};
      assert(venue.bind_receiver(claim.receiver_permit()));
      assert(venue.try_receive(174,got,&ref)==Receive::Accepted && got==cancel && ref==second);
      assert(venue.record(scope,ack));
    });
    receiver.join();
    assert(owner.try_report(scope,ack)==Status::ReportApplied && owner.retire_gateway());
    assert(venue.facts().size()==expected.size() && owner.queued()==2 && owner.pending()==5);
    for (std::size_t i=0;i<expected.size();++i) {
      expected[i]=venue.facts()[i];
      expected[i].delivery_sequence=i+1;
    }
  }
  std::thread writer([&] {
    runtime::JournalCommitIoV1 io{};
    if (fail_sync) io={nullptr,nullptr,[](void*,int) noexcept { return -1; }};
    MemorySidecarV1 log(file,scope,Mode::RecoverExisting,io);
    if (fail_sync) {
      assert(log.consume_batch(owner,5)==Step::Failed && owner.sidecar_failed());
      assert(owner.delivered()==1 && owner.pending()==5 && owner.queued()==2);
      assert(log.consume_one(owner)==Step::Failed && owner.delivered()==1);
      return;
    }
    for (std::size_t i=0;i<5;) {
      assert(log.consume_batch(owner,batch)==Step::Stored);
      i+=std::min<std::size_t>(5-i,batch);
      assert(owner.delivered()==1+i && owner.pending()==5-i &&
             owner.queued()==std::min<std::size_t>(2,5-i));
    }
    assert(log.consume_one(owner)==Step::Empty && !owner.sidecar_failed());
  });
  writer.join();
  if (!fail_sync) {
    MemorySidecarV1 saved(file,scope,Mode::RecoverExisting);
    assert(saved.healthy() && std::ranges::equal(expected,saved.facts()));
  }
  std::filesystem::remove_all(path);
}

void protect_two_working_orders(std::size_t capacity) {
  Cut f(true);
  f.a.max_lots=8;
  f.a.trade_count=0;
  f.q.trades.clear();
  auto& row=f.q.orders.back();
  row.status=State::Working;
  row.filled=0;
  row.working=4;
  f.q.position=CounterPositionV1{0,0,0,0,0,0,0,80};
  f.q.funds=CounterFundsV1{176,88,0,80,0,8,0};
  InMemoryExecutionV1 owner(f.scope,8,f.stream,31,f.initial,f.orders,f.slots,capacity,
      f.strategy,f.reference,MemoryProtectionV1{20241128,0,0,73}.as_storage_control());
  CounterSendFenceV1 sender(scope,42,CounterSendFenceV1::OriginalIssuer{});
  CounterRecoveryV1 claim(f.a,sender);
  SimulatedCounterV1 venue(scope,8,64,512);
  const auto result=claim.restore(owner,f.q,nullptr,&venue);
  if (capacity<12) {
    assert(result==Recovery::Capacity && !owner.healthy() && !owner.queued() &&
           !owner.pending() && !owner.protected_slots() && !claim.receiver_permit());
    return;
  }
  assert(result==Recovery::Ready && owner.protected_slots()==12 &&
         !owner.queued() && owner.pending()==4 && owner.reserved_lots()==8);
  Fact cancel{};
  assert(owner.try_cancel(86,991,cancel)==Status::CancelRequested);
  assert(owner.try_cancel(87,992,cancel)==Status::CancelRequested);
  assert(owner.queued()==2 && owner.pending()==6 && owner.protected_slots()==10);
}

enum class RestartFault { ConflictingFill,InvalidReport,Revoked,ExpiredSubmit };

void protect_reports_after_restart(RestartFault scenario) {
  char path[]="/tmp/gtrader-dispute-XXXXXX";
  assert(::mkdtemp(path));
  Cut f(true);
  f.a.max_lots=8;
  const LeasedCounterConfigV1 config{std::filesystem::path(path)/"receiver",scope,8,55,f.strategy,f.directory()};
  const auto id=Receiver::provision(config).value();
  receiver_exit(config,id);
  f.a.receiver_restart.emplace(CounterAuthorityV1::ReceiverRestart{id.device,id.inode,55,1,52,true});
  Receiver end(config,id,64,512);
  InMemoryExecutionV1 owner(f.scope,8,f.stream,31,f.initial,f.orders,f.slots,32,
      f.strategy,f.reference,MemoryProtectionV1{20241128,0,0,73});
  CounterSendFenceV1 sender(scope,42,CounterSendFenceV1::OriginalIssuer{});
  CounterRecoveryV1 claim(f.a,sender);
  assert(claim.restore(owner,f.q,nullptr,nullptr,&end)==Recovery::Ready);
  const auto& live=*claim.recovered_channel();
  Fact sent{},cancel{};
  if (scenario==RestartFault::Revoked) {
    // Emergency revoke before voluntary retirement closes the owner's queue.
    assert(end.revoke(live));
    assert(owner.try_route(f.quote(71),175,sent,beta)==Status::Unavailable && sent==Fact{});
    std::filesystem::remove_all(path);
    return;
  }
  const bool expired=scenario==RestartFault::ExpiredSubmit;
  const bool has_submit=expired || scenario==RestartFault::ConflictingFill;
  // Quote 71 was evaluated at 175. Only the final receiver crosses the
  // exchange-time deadline, by one tick, without a pre-existing dispute.
  const Word now=expired ? f.quote(71).exchange_time_ns+f.strategy.max_age_ns+1 : 175;
  const Fact fill{0,Kind::Fill,submit(4,1).plan,4,4,1101,0x4632,0,1,99};
  std::binary_semaphore checked{0},queued{0};
  std::thread receiver([&] {
    assert(end.bind_receiver(claim.receiver_permit()));
    if (scenario==RestartFault::InvalidReport) {
      auto conflict=fill;
      conflict.event_id=701; // reserved initial event
      assert(end.try_report(scope,conflict)==Dispatch::Rejected);
    }
    checked.release();
    queued.acquire();
    Word ref{};
    Fact got{};
    if (has_submit) {
      assert(end.try_receive(live,2,now,got,ref)==Dispatch::Isolated && got==Fact{} && !ref);
      assert(end.try_receive(live,2,now,got,ref)==Dispatch::Isolated && got==Fact{} && !ref);
    }
    assert(end.try_report(scope,fill)==Dispatch::Busy);
    assert(end.try_receive(live,2,now,got,ref)==Dispatch::Applied && got==cancel && ref==second);
    assert(end.try_report(scope,fill)==Dispatch::Applied);
  });
  checked.acquire();
  if (has_submit) {
    assert(owner.try_route(f.quote(71),175,sent,beta)==Status::HandedOff);
    Fact undelivered{};
    assert(owner.try_cancel(sent.plan.plan_id,990,undelivered)==Status::CancelRequested);
  }
  if (scenario==RestartFault::ConflictingFill) {
    auto changed=f.q.trades.front();
    ++changed.price_ticks;
    assert(claim.replay_fill(owner,f.q.account,changed)==Status::ReconcileRequired);
  }
  assert(owner.try_cancel(87,991,cancel)==Status::CancelRequested);
  queued.release();
  receiver.join();
  assert(owner.try_report(scope,fill)==Status::ReportApplied && owner.position_lots()==5);
  // The denied intent and hold stay with the owner. Only the original two
  // orders and the protective cancel reached the final receiver.
  if (expired) {
    Fact blocked{};
    assert(owner.try_route(f.quote(72),now,blocked,beta)==Status::ReconcileRequired && blocked==Fact{});
  }
  assert(owner.pending()==(has_submit ? 8U : 6U) && owner.reserved_lots()==(has_submit ? 7U : 3U));
  assert(owner.retire_gateway() && end.revoke(live));
  const auto cut=end.cut().value();
  assert(cut.isolated && cut.orders==2 && cut.position==5 && cut.reserved==3 && cut.facts==6);
  if (expired) assert(cut.last_quote==70);
  std::filesystem::remove_all(path);
}

void query_only(bool enumerate) {
  Cut f(enumerate);
  auto owner=f.owner();
  CounterRecoveryV1 claim(f.a);
  assert(claim.restore(owner,f.q)==Recovery::Ready && !claim.receiver_permit());
  const auto& q=f.q;
  assert(claim.strategy_for_order(q.account,q.orders.back().client,"E1")==beta.instance);
  assert(claim.strategy_for_order(q.account,q.orders.front().client,"E2")==alpha.instance);
  assert(claim.strategy_for_trade(q.account,q.trades.front())==beta.instance);
  const auto fill=claim.known_fill(q.account,q.trades.front());
  assert(fill && fill->plan==submit(1,0).plan && fill->quote_sequence==1);
  assert(claim.replay_fill(owner,q.account,q.trades.front())==Status::Replay);
  const auto pending=owner.pending();
  Fact none=*fill;
  assert(owner.try_route(f.quote(71),175,none)==Status::Unavailable && none==Fact{});
  assert(owner.try_route(f.quote(71),175,none,beta)==Status::Unavailable && none==Fact{});
  assert(owner.try_cancel(87,991,none)==Status::Unavailable && none==Fact{});
  assert(owner.pending()==pending && owner.position_lots()==4 && owner.reserved_lots()==4);
}

void cancel_and_resume(bool enumerate) {
  Cut f(enumerate);
  auto owner=f.owner();
  CounterSendFenceV1 sender(scope,42,CounterSendFenceV1::OriginalIssuer{});
  SimulatedCounterV1 venue(scope,4,64,512);
  CounterRecoveryV1 claim(f.a,sender);
  assert(claim.restore(owner,f.q,nullptr,&venue)==Recovery::Ready);
  assert(venue.orders().size()==2 && venue.orders()[0].submit==submit(1,0) &&
         venue.orders()[1].submit==submit(4,1));
  Fact cancel{},none{};
  assert(owner.try_route(f.quote(70),174,none,beta)==Status::Unavailable && none==Fact{});
  assert(owner.try_cancel(87,991,cancel)==Status::CancelRequested && cancel.plan==submit(4,1).plan);
  assert(owner.try_cancel(87,991,none)==Status::Replay && none==Fact{});
  const Fact cancelled{0,Kind::Cancelled,cancel.plan,4,4,1100,0,991,4};
  std::thread receiver([&] {
    Fact got{};
    Word ref{};
    assert(venue.bind_receiver(claim.receiver_permit()));
    assert(venue.try_receive(174,got,&ref)==Receive::Accepted && got==cancel && ref==second);
    assert(venue.record(scope,cancelled));
  });
  receiver.join();
  assert(owner.try_report(scope,cancelled)==Status::ReportApplied);
  assert(owner.retire_gateway());

  Cut next(!enumerate,true);
  auto successor=next.owner();
  SimulatedCounterV1 replacement(scope,4,64,512);
  CounterRecoveryV1 regrant(next.a,sender);
  assert(regrant.restore(successor,next.q,nullptr,&replacement)==Recovery::Ready);
  assert(replacement.orders().size()==2 && replacement.orders()[1].cancel_request_id==991);
  assert(successor.position_lots()==4 && successor.reserved_lots()==0);
  assert(successor.try_cancel(87,991,none)==Status::Replay && none==Fact{});
  Fact sent{};
  assert(successor.try_route(next.quote(71),175,sent,beta)==Status::HandedOff);
  assert(sent==submit(71,2));
  std::thread resumed([&] {
    Fact got{};
    Word ref{};
    assert(replacement.bind_receiver(regrant.receiver_permit()));
    assert(replacement.try_receive(175,got,&ref)==Receive::Accepted && got==sent && ref==base+141);
    assert(replacement.try_receive(175,got,&ref)==Receive::Empty);
  });
  resumed.join();
  assert(successor.retire_gateway());
}

// A broker rejection, unlike a local risk refusal, owns a real submit slot.
void retain_external_rejection(bool enumerate) {
  Cut f(enumerate);
  auto& rejected=f.q.orders.front();
  rejected.status=State::Rejected;
  rejected.order_sys_id.clear();
  rejected.working=0;
  f.q.position->frozen_margin=0;
  f.q.funds=CounterFundsV1{172,132,40,0,0,0,4};
  auto owner=f.owner();
  CounterSendFenceV1 sender(scope,42,CounterSendFenceV1::OriginalIssuer{});
  SimulatedCounterV1 venue(scope,4,64,512);
  CounterRecoveryV1 claim(f.a,sender);
  assert(claim.restore(owner,f.q,nullptr,&venue)==Recovery::Ready);
  assert(venue.orders().size()==2 && venue.orders()[1].rejected &&
         venue.orders()[1].submit==submit(4,1));
  assert(claim.strategy_for_order(f.q.account,rejected.client,"")==alpha.instance);
  Fact sent{};
  assert(owner.try_route(f.quote(71),175,sent,beta)==Status::HandedOff && sent==submit(71,2));
  std::thread receiver([&] {
    Fact got{};
    Word ref{};
    assert(venue.bind_receiver(claim.receiver_permit()));
    assert(venue.try_receive(175,got,&ref)==Receive::Accepted && got==sent && ref==base+141);
  });
  receiver.join();
  assert(owner.retire_gateway());
}

// A large issued range does not require a replay vector for every potential
// number. At the very end the issued limit wins over unused local capacity.
void final_issued_reference() {
  Cut f(true);
  constexpr Word ceiling=9000000000ULL;
  auto r=range;
  r.max_quote=f.a.strategy.max_sequence=f.strategy.max_sequence=ceiling;
  std::array<Entry,100> roster{};
  roster[0]=alpha.instance;
  roster[1]=beta.instance;
  for (Word k=2;k<roster.size();++k) roster[k]={11,202+k,4};
  r.strategy_count=roster.size();
  f.a.enumerated->range=r;
  f.a.strategy_directory=Directory::make(r,3,7,roster,f.slots);
  assert(f.a.strategy_directory);
  f.a.issued_strategy_binding=f.a.strategy_directory->binding();
  f.a.last_quote=ceiling-2;
  f.a.quote_barrier=100+f.a.last_quote;
  auto& rejected=f.q.orders.front();
  f.a.login.maximum_ref=f.q.login.maximum_ref=rejected.client.order_ref=std::to_string(base+300);
  rejected.status=State::Rejected;
  rejected.order_sys_id.clear();
  rejected.working=0;
  f.q.position->frozen_margin=0;
  f.q.funds=CounterFundsV1{172,132,40,0,0,0,4};
  auto owner=f.owner(8);
  CounterSendFenceV1 sender(scope,42,CounterSendFenceV1::OriginalIssuer{});
  SimulatedCounterV1 venue(scope,4,64,512);
  CounterRecoveryV1 claim(f.a,sender);
  assert(claim.restore(owner,f.q,nullptr,&venue)==Recovery::Ready);
  assert(owner.remaining_quote_capacity()==2);
  assert(claim.strategy_for_order(f.q.account,rejected.client,"")==alpha.instance);
  assert(claim.strategy_for_trade(f.q.account,f.q.trades.front())==beta.instance);
  Fact sent{},none{};
  auto quiet=f.quote(ceiling-1);
  quiet.ask_ticks=105;
  assert(owner.try_route(quiet,103+ceiling,none,beta)==Status::NoSignal);
  assert(owner.remaining_quote_capacity()==1);
  const CounterStrategyInputV1 last{99,roster.back()};
  assert(owner.try_route(f.quote(ceiling),104+ceiling,sent,last)==Status::HandedOff);
  assert(sent==submit(ceiling,2) && owner.remaining_quote_capacity()==0);
  assert(owner.try_route(f.quote(ceiling),104+ceiling,none,last)==Status::Replay);
  assert(owner.try_route(f.quote(ceiling+1),105+ceiling,none,last)==Status::Unavailable);
  std::thread receiver([&] {
    Fact got{};
    Word ref{};
    assert(venue.bind_receiver(claim.receiver_permit()));
    assert(venue.try_receive(105+ceiling,got,&ref)==Receive::Accepted && got==sent && ref==999999999999ULL);
    assert(venue.try_receive(105+ceiling,got,&ref)==Receive::Empty);
  });
  receiver.join();
  assert(owner.retire_gateway());
}

// Quiet observations and local refusals do not appear in the broker's rows.
// Changing the local budget must not allow either lower bound to move back.
void change_budget_on_takeover(bool enumerate) {
  Cut f(enumerate);
  auto owner=f.owner(2);
  CounterSendFenceV1 sender(scope,42,CounterSendFenceV1::OriginalIssuer{});
  SimulatedCounterV1 venue(scope,4,64,512);
  CounterRecoveryV1 claim(f.a,sender);
  assert(claim.restore(owner,f.q,nullptr,&venue)==Recovery::Ready);
  Fact none{};
  auto quiet=f.quote(71);
  quiet.ask_ticks=105;
  assert(owner.try_route(quiet,175,none,beta)==Status::NoSignal);
  assert(owner.try_route(f.quote(72),176,none,beta)==Status::RiskRejected);
  assert(owner.remaining_quote_capacity()==0);
  assert(owner.try_route(f.quote(73),177,none,beta)==Status::QuoteCapacity);
  assert(owner.try_route(f.quote(72),176,none,beta)==Status::Replay);
  assert(owner.retire_gateway());
  for (int attempt=0;attempt<3;++attempt) {
    Cut next(!enumerate);
    next.a.retired_epoch=43;
    next.a.exclusive_epoch=44;
    next.a.last_quote=72-(attempt==0);
    next.a.quote_barrier=172-(attempt==1);
    auto successor=next.owner(5);
    SimulatedCounterV1 replacement(scope,4,64,512);
    CounterRecoveryV1 regrant(next.a,sender);
    const auto result=regrant.restore(successor,next.q,nullptr,&replacement);
    if (attempt<2) {
      assert(result!=Recovery::Ready && !regrant.receiver_permit());
      continue;
    }
    assert(result==Recovery::Ready && successor.remaining_quote_capacity()==5);
    assert(successor.try_route(next.quote(72),176,none,beta)==Status::Unavailable);
    auto fresh=next.quote(73);
    fresh.ask_ticks=105;
    assert(successor.try_route(fresh,177,none,beta)==Status::NoSignal);
    assert(successor.remaining_quote_capacity()==4 && successor.retire_gateway());
  }
}

void reject_incomplete_or_changed_cut(bool enumerate) {
  enum Case { DirectoryMissing,ReceiptMissing,LegacyReceipt,OtherSession,Unclosed,
              DuplicateQuote,LongReference,OutOfRange,WrongFill,NewLogin,FutureRef,InvalidRef,End };
  for (int change=DirectoryMissing;change<End;++change) {
    Cut f(enumerate);
    auto& a=f.a;
    auto& q=f.q;
    const auto renumber=[&](Word ref) {
      q.orders.front().client.order_ref=std::to_string(ref);
      if (a.numbered) a.numbered->sources.front().references.front()=ref;
    };
    switch (change) {
      case DirectoryMissing: a.strategy_directory.reset(); break;
      case ReceiptMissing: a.issued_strategy_binding.clear(); break;
      case LegacyReceipt: {
        auto other=range;
        other.dense=false;
        a.issued_strategy_binding=Directory::make(other,3,7,entries,f.slots)->binding();
        break;
      }
      case OtherSession: ++q.orders.front().client.session; break;
      case Unclosed:
        if (enumerate) a.enumerated->prior_requests_final=false;
        else a.numbered->sources.front().references.pop_back();
        break;
      case DuplicateQuote: renumber(base); break;
      case LongReference: q.orders.front().client.order_ref.push_back('0'); break;
      case OutOfRange: renumber(base+386); break;
      case WrongFill: q.trades.front().order_ref=std::to_string(second); break;
      case NewLogin: ++a.login.session; q.login=a.login; break;
      case FutureRef: a.login.maximum_ref=q.login.maximum_ref=std::to_string(base+140); break;
      case InvalidRef: a.login.maximum_ref=q.login.maximum_ref="abc"; break;
    }
    auto owner=f.owner();
    SimulatedCounterV1 venue(scope,4,64,512);
    CounterSendFenceV1 sender(scope,42,CounterSendFenceV1::OriginalIssuer{});
    CounterRecoveryV1 claim(a,sender);
    assert(claim.restore(owner,q,nullptr,&venue)!=Recovery::Ready);
    assert(!owner.healthy() && !claim.receiver_permit() && venue.facts().empty());
    assert(!claim.strategy_for_order(q.account,q.orders.back().client,"E1"));
    assert(!claim.strategy_for_trade(q.account,q.trades.front()));
  }
}
} // namespace

int main(int argc,char** argv) {
  if (argc==2 && std::string_view(argv[1])=="--vm-issuer") {
    ::alarm(40);
    submit_across_local_rejections(Fixture{},true);
    return 1;
  }
  if (argc==2 && (std::string_view(argv[1])=="--vm-origin" ||
                  std::string_view(argv[1])=="--vm-arrive" ||
                  std::string_view(argv[1])=="--partition" ||
                  std::string_view(argv[1])=="--depart" ||
                  std::string_view(argv[1])=="--lost-grant" ||
                  std::string_view(argv[1])=="--rehome" ||
                  std::string_view(argv[1])=="--arrive")) {
    ::alarm(25);
    resume_nonempty_receiver(true,true,false,true,true,argv[1]);
    return 0;
  }
  if (argc==2 && (std::string_view(argv[1])=="--witness" ||
                  std::string_view(argv[1])=="--relocate")) {
    ::alarm(25);
    resume_nonempty_receiver(true,true,false,true,std::string_view(argv[1])=="--relocate");
    return 0;
  }
  if (argc==2 && (std::string_view(argv[1])=="--restart" ||
                  std::string_view(argv[1])=="--parent-restart")) {
    resume_nonempty_receiver(true,true,std::string_view(argv[1])=="--parent-restart");
    return 0;
  }
  if (argc!=1) return 2;
  resume_nonempty_receiver(true,true,false,false,true);
  resume_nonempty_receiver(true);
  resume_nonempty_receiver(false);
  resume_nonempty_receiver(true,false,true);
  resume_nonempty_receiver(false,false,true);
  restart_at_capacity(8);
  for (std::size_t batch=1;batch<=5;++batch) write_across_recovery_cut(false,batch);
  write_across_recovery_cut(true,5);
  protect_two_working_orders(11);
  protect_two_working_orders(12);
  restart_at_capacity(9);
  restart_at_capacity(10);
  restart_at_capacity(18); // Enough physical room even for a new order. High water must still win.
  for (auto fault:{RestartFault::ConflictingFill,RestartFault::InvalidReport,
                   RestartFault::Revoked,RestartFault::ExpiredSubmit})
    protect_reports_after_restart(fault);
  for (int test=0;test<3;++test) preserve_private_watermarks(test);
  reference_limits_and_layout_identity();
  final_issued_reference();
  reject_undersized_future_order();
  for (bool dense:{false,true})
    for (bool pooled:{false,true}) private_stream_cannot_strip_directory(dense,pooled);
  submit_across_local_rejections(Fixture{});
  exhausted_receipts_still_allow_cancellation();
  for (bool enumerate:{false,true}) {
    query_only(enumerate);
    cancel_and_resume(enumerate);
    change_budget_on_takeover(enumerate);
    retain_external_rejection(enumerate);
    reject_incomplete_or_changed_cut(enumerate);
  }
}
