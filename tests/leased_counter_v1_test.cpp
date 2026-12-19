#ifdef NDEBUG
#undef NDEBUG
#endif
#include "in_memory_execution_fixture.hpp"
#include <gtrader/execution_projection/leased_counter_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <cassert>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace {
using namespace gtrader;
using namespace execution_projection;
using End=LeasedCounterV1;
using Config=LeasedCounterConfigV1;
using Result=CounterDispatchV1;
using Kind=MemoryRouteKindV1;
using Fact=MemoryRouteFactV1;
constexpr MemoryScopeV1 scope{1,10,7,99,31,90,7,42,20241128,300,20,3,7};
constexpr ems::RoutePlanV1 plan{86,100,1,10,902,1,802,7,99,4,1,contracts::Side::Buy,100,31};
constexpr MemoryDispatchTimeV1 first_quote{100,101,105,10};
constexpr Fact order{0,Kind::Submit,plan,1,0,301,0,0,4};
constexpr Fact fill{0,Kind::Fill,plan,1,2,1001,21553,0,1,99};

constexpr CounterStrategyInstanceV1 alpha{11,51,3},beta{11,52,3};
auto directory(std::uint64_t revision=3) {
  test::MemoryFixture f;
  CounterReferenceRangeV1 r{scope,5,100000000000ULL,64,65,301,902,1,802,86,2};
  auto other=beta;
  other.revision=revision;
  return CounterStrategyDirectoryV1::make(r,3,7,std::array{alpha,other},f.slots);
}

using Proof=End::EmptyRecovery;
Proof empty(End::Anchor id,std::uint64_t term,std::uint64_t last_quote=0) {
  Proof proof;
  proof.anchor=id;
  proof.deployment_id=55;
  proof.previous_term=term;
  proof.issued_strategy_binding=directory()->binding();
  proof.last_quote=last_quote;
  proof.quote_barrier=100+last_quote;
  proof.receiver_barrier_ns=105+last_quote;
  proof.old_sender_isolated=proof.final_cut=proof.empty_account=true;
  proof.no_submissions=proof.no_working_orders=proof.no_trades=proof.no_in_flight=true;
  return proof;
}

void binding(Config config) {
  std::uint64_t ref{};
  auto invalid=config;
  invalid.directory.reset();
  assert(!End::provision(invalid));
  invalid=config;
  invalid.deployment_id=0;
  assert(!End::provision(invalid));
  const auto id=End::provision(config).value();
  const auto deny=[&](const Config& wrong,End::Anchor anchor) {
    End rejected(wrong,anchor,2,16);
    const auto cut=rejected.cut();
    assert(!cut || !rejected.activate(*cut,0,1,0,100));
  };
  for (auto field:{&MemoryScopeV1::tenant_id,&MemoryScopeV1::account_id,
                   &MemoryScopeV1::venue_id,&MemoryScopeV1::instrument_id,
                   &MemoryScopeV1::venue_session_id,&MemoryScopeV1::producer_id,
                   &MemoryScopeV1::partition_key,&MemoryScopeV1::epoch,
                   &MemoryScopeV1::trading_day,&MemoryScopeV1::book_id,
                   &MemoryScopeV1::feed_id,&MemoryScopeV1::feed_partition,
                   &MemoryScopeV1::feed_epoch}) {
    auto wrong=config;
    ++(wrong.scope.*field);
    deny(wrong,id);
  }
  invalid=config;
  ++invalid.max_lots;
  deny(invalid,id);
  invalid=config;
  ++invalid.deployment_id;
  deny(invalid,id);
  invalid=config;
  invalid.directory=directory(4);
  deny(invalid,id);
  deny(config,{id.device,id.inode+1});
  End first(config,id,2,16),second(config,id,2,16);
  const auto cut=first.cut().value();
  bool attempted=false;
  assert(!first.activate(cut,0,1,config.directory->range().max_quote+1,100,
                         [&](int) { attempted=true; return 0; }));
  assert(!attempted && first.cut()==cut);
  assert(!second.activate(cut,0,1,0,100));
  {
    runtime::HotPathIoScopeV1 hot;
    assert(!first.activate(cut,0,1,0,100));
  }
  const auto live=first.activate(cut,0,1,0,100);
  assert(live && !second.revoke(*live));
  std::thread outsider([&] {
    assert(!first.revoke(*live) && !second.cut());
  });
  outsider.join();
  assert(!second.activate(second.cut().value(),1,2,0,100));
  assert(first.try_command(*live,1,scope,order,100000000002ULL,ref,first_quote,105)==Result::Rejected && !ref);
  assert(first.try_command(*live,1,scope,order,100000000001ULL,ref,first_quote,105)==Result::Applied &&
         ref==100000000001ULL);
  assert(first.try_command(*live,1,scope,order,100000000001ULL,ref,first_quote,105)==Result::Replay && !ref);
  // Identical internal order cannot be replayed with another instance's ref.
  assert(first.try_command(*live,1,scope,order,100000000000ULL,ref,first_quote,105)==Result::Rejected && !ref);
  assert(first.revoke(*live) && first.cut()->isolated);
  assert(!first.activate(first.cut().value(),1,2,0,100));
}

void cut_changes(Config config) {
  std::uint64_t ref{};
  const auto id=End::provision(config).value();
  End end(config,id,2,16);
  const auto old=end.activate(end.cut().value(),0,1,0,100);
  assert(old && end.try_command(*old,1,scope,order,100000000001ULL,ref,first_quote,105)==Result::Applied &&
         end.revoke(*old));
  const auto frozen=end.cut().value();
  bool reported=false;
  assert(!end.activate(frozen,1,2,1,104,[&](int) {
    if (!reported) {
      std::thread receiver([&] { assert(end.try_report(scope,fill)==Result::Applied); });
      receiver.join();
      reported=true;
    }
    return 0;
  }));
  const auto fresh=end.cut().value();
  assert(reported && fresh.facts==2 && fresh.position==1 && fresh.term==1);
  assert(!end.activate(fresh,1,2,1,104));
  // The lease consumed a term and a feed cutoff before the report
  // invalidated the account snapshot. Neither coordinate can roll back.
  assert(!end.activate(fresh,2,3,1,101));
  const auto current=end.activate(fresh,2,3,1,104);
  assert(current && end.try_command(*old,3,scope,order,100000000001ULL,ref,first_quote,105)==Result::Fenced);
  assert(end.try_command(*current,3,scope,order,100000000001ULL,ref,first_quote,105)==Result::Replay);
  assert(!end.revoke(*old) && !end.cut());
  End other(config,id,2,16);
  assert(!other.activate(other.cut().value(),3,4,1,104));
  assert(end.revoke(*current));
  const auto closed=end.cut().value();
  assert(!end.activate(closed,3,4,1,104,[](int) { return -1; }));
  assert(!end.activate(closed,3,4,1,104));
  // An ambiguous sync cannot advance this receiver's observed term.
  assert(!end.activate(closed,4,5,1,104));
  assert(!end.recover_empty(closed,empty(id,4,1),5)); // Local state is not empty.
}

void lost_order(Config config) {
  const auto id=End::provision(config).value();
  const auto child=::fork();
  assert(child>=0);
  if (!child) {
    End old(config,id,2,16);
    const auto live=old.activate(old.cut().value(),0,1,0,100);
    std::uint64_t ref{};
    assert(live && old.try_command(*live,1,scope,order,100000000001ULL,ref,first_quote,105)==Result::Applied);
    ::_exit(0); // No revoke or sidecar advance after accepting q1.
  }
  int status{};
  assert(::waitpid(child,&status,0)==child && WIFEXITED(status) && !WEXITSTATUS(status));
  End fresh(config,id,2,16);
  const auto cut=fresh.cut().value();
  assert(!cut.facts && !cut.term && !cut.last_quote);
  assert(!fresh.activate(cut,1,2,0,100));
  assert(!fresh.activate(cut,1,2,1,101)); // A higher quote cannot reconstruct the order.
  auto prior=empty(id,1,1);
  prior.no_submissions=prior.no_working_orders=false;
  assert(!fresh.recover_empty(cut,prior,2));
}

void ambiguous_sync(Config config) {
  const auto id=End::provision(config).value();
  End end(config,id,2,16);
  const auto cut=end.cut().value();
  assert(!end.activate(cut,0,1,0,100,[](int) { return -1; }));
  assert(!end.activate(cut,0,1,0,100) && !end.activate(cut,1,2,0,100));
  assert(end.recover_empty(cut,empty(id,1),2)); // Lose this response, not the lease.
  assert(!end.cut() && !end.activate(cut,2,3,0,100));
  End other(config,id,2,16);
  assert(!other.recover_empty(other.cut().value(),empty(id,2),3));
}

void owner_exit(Config config) {
  const auto id=End::provision(config).value();
  const auto child=::fork();
  assert(child>=0);
  if (!child) {
    End transient(config,id,2,16);
    assert(transient.activate(transient.cut().value(),0,1,10,110));
    ::_exit(0); // Kernel closes the descriptor without running destructors.
  }
  int status{};
  assert(::waitpid(child,&status,0)==child && WIFEXITED(status) && !WEXITSTATUS(status));
  {
    End transient(config,id,2,16);
    const auto cut=transient.cut().value();
    assert(!transient.activate(cut,0,2,10,110) && !transient.activate(cut,1,2,10,110));
    const auto proof=empty(id,1,11);
    const auto deny=[&](auto alter) {
      auto bad=proof;
      alter(bad);
      assert(!transient.recover_empty(cut,bad,2));
    };
    for (auto field:{&Proof::old_sender_isolated,&Proof::final_cut,&Proof::empty_account,
                     &Proof::no_submissions,&Proof::no_working_orders,&Proof::no_trades,
                     &Proof::no_in_flight}) deny([&](Proof& p) { p.*field=false; });
    deny([](Proof& p) { ++p.anchor.inode; });
    deny([](Proof& p) { ++p.deployment_id; });
    deny([](Proof& p) { p.issued_strategy_binding=directory(4)->binding(); });
    deny([](Proof& p) { p.previous_term=0; });
    deny([](Proof& p) { ++p.previous_term; });
    deny([](Proof& p) { p.last_quote.reset(); });
    deny([](Proof& p) { p.last_quote=9; });
    deny([](Proof& p) { p.last_quote=66; });
    deny([](Proof& p) { p.quote_barrier=0; });
    deny([](Proof& p) { p.receiver_barrier_ns=0; });
    const auto live=transient.recover_empty(cut,proof,2);
    assert(live && transient.revoke(*live));
    const auto retired=transient.cut().value();
    assert(retired.term==2 && retired.last_quote==11);
    assert(!transient.recover_empty(retired,proof,2));
    assert(transient.activate(retired,2,3,11,111));
  }
  End next(config,id,2,16);
  assert(next.recover_empty(next.cut().value(),empty(id,3,11),4));
}

void local_handoff_quote_barrier(const Config& config) {
  const auto anchor=End::provision(config).value();
  End end(config,anchor,2,16);
  const auto old=end.activate(end.cut().value(),0,1,0,100);
  assert(old && end.revoke(*old));
  const auto cut=end.cut().value();
  const auto unexpected=[](int) { assert(false); return -1; };
  assert(!end.activate(cut,1,2,0,0,unexpected));
  assert(!end.activate(cut,1,2,0,99,unexpected));
  // Missing or regressing time must not consume the lease term.
  const auto next=end.activate(cut,1,2,0,104);
  std::uint64_t ref{};
  assert(next && end.try_command(*next,2,scope,order,100000000001ULL,ref,first_quote,105)==
         Result::Isolated && !ref);
  assert(end.revoke(*next));
  const auto after=end.cut().value();
  assert(after.isolated && after.quote_barrier==104 && !after.orders && !after.facts);
}

void empty_recovery_barriers(Config config) {
  const auto check=[&](const char* name,MemoryDispatchTimeV1 timing,std::uint64_t now,Result expected,
                       std::uint64_t observed=105,bool retry=false) {
    auto trial=config;
    trial.path/=name;
    const auto id=End::provision(trial).value();
    End end(trial,id,2,16);
    const auto blank=end.cut().value();
    auto proof=empty(id,1);
    proof.receiver_barrier_ns=observed;
    auto invalid=proof;
    invalid.receiver_barrier_ns=UINT64_MAX;
    assert(!end.recover_empty(blank,invalid,0));
    invalid.previous_term=UINT64_MAX;
    assert(!end.recover_empty(blank,invalid,2));
    {
      End prior(trial,id,2,16);
      const auto old=prior.activate(prior.cut().value(),0,1,0,100);
      if (retry) {
        // The lease has not closed yet. A lower attestation on retry
        // cannot erase the time already observed by the controller.
        assert(!end.recover_empty(blank,proof,2));
        proof.receiver_barrier_ns=105;
      }
      assert(old && prior.revoke(*old));
    }
    assert(proof.quote_barrier==100 && proof.last_quote==0);
    const auto live=end.recover_empty(blank,proof,2);
    const auto original=trial.directory->range().first_ref+1;
    std::uint64_t ref=original;
    assert(live && end.try_command(*live,2,scope,order,original,ref,timing,now)==expected);
    if (expected==Result::Applied) {
      assert(ref==original);
      assert(end.try_command(*live,2,scope,order,original,ref,timing,111)==Result::Replay && !ref);
      const Fact cancel{0,Kind::CancelRequest,plan,1,0,91,0,91};
      assert(end.try_command(*live,2,scope,cancel,original,ref,{},0)==Result::Applied && ref==original);
    } else {
      assert(!ref);
      assert(end.try_command(*live,2,scope,order,original,ref,{110,111,115,10},115)==
             Result::Isolated && !ref);
    }
    assert(end.revoke(*live));
    const auto cut=end.cut().value();
    if (expected==Result::Applied)
      assert(!cut.isolated && cut.orders==1 && cut.facts==2 && cut.last_quote==1 && cut.reserved==4);
    else
      assert(cut.isolated && !cut.orders && !cut.facts && !cut.last_quote && !cut.reserved);
  };
  // All trials use the same valid first reference and a new quote sequence.
  // At the time barrier exchange equality is safe, receive equality is stale.
  check("old-exchange",{99,101,105,10},105,Result::Isolated);
  check("old-receive",{100,100,105,10},105,Result::Isolated);
  check("clock-backward",first_quote,104,Result::Isolated);
  check("expired",first_quote,111,Result::Isolated);
  check("boundary",first_quote,110,Result::Applied);
  // Both times meet the feed and age checks. Only the receiver clock
  // distinguishes a backward tick from a fresh order at equality.
  assert(first_quote.fresh(109,100) && first_quote.fresh(110,100));
  check("receiver-rollback",first_quote,109,Result::Isolated,110);
  check("receiver-caught-up",first_quote,110,Result::Applied,110);
  check("receiver-retry",first_quote,109,Result::Isolated,110,true);
  check("receiver-retry-caught-up",first_quote,110,Result::Applied,110,true);
}

void pooled_order_and_issuer_continuity(Config config) {
  using A=CounterParentAllocationV1;
  test::MemoryFixture f;
  auto r=config.directory->range();
  r.dense=r.pooled=true;
  config.directory=CounterStrategyDirectoryV1::make(r,3,7,std::array{alpha,beta},f.slots);
  assert(config.directory && !End::provision(config));
  const auto parents=std::array{A::Parent{1,alpha,4},A::Parent{2,beta,4}};
  config.parents=A::make(std::array{A::Parent{1,{1,999,1},4}},
      std::array{A::Child{0,beta,{{1,4}}}});
  assert(config.parents && !End::provision(config));
  config.parents=A::make(parents,std::array{A::Child{r.slots,beta,{{1,2},{2,2}}}});
  assert(config.parents && !End::provision(config));
  config.parents=A::make(parents,
      std::array{A::Child{0,beta,{{1,2},{2,2}}},A::Child{1,alpha,{{1,2},{2,2}}}});
  const auto id=End::provision(config).value();
  auto changed=config;
  changed.parents=A::make(parents,
      std::array{A::Child{0,beta,{{1,4}}},A::Child{1,alpha,{{2,4}}}});
  End wrong(changed,id,2,16);
  assert(!wrong.activate(wrong.cut().value(),0,1,0,100));
  End end(config,id,2,16);
  const auto live=end.activate(end.cut().value(),0,1,0,100);
  assert(live);
  Fact second=order;
  ++second.quote_sequence;
  ++second.event_id;
  auto& p=second.plan;
  ++p.intent_id;
  ++p.plan_id;
  ++p.order_id;
  ++p.reservation_id;
  ++p.risk_token;
  std::uint64_t ref{};
  // The number alone cannot detect a lost first order. Check rank
  // atomically at the final receiver before allowing the second.
  assert(end.try_command(*live,1,scope,second,r.first_ref+2,ref,{101,102,106,10},106)==Result::Rejected && !ref);
  assert(end.try_command(*live,1,scope,order,r.first_ref+1,ref,first_quote,105)==Result::Isolated && !ref);
  assert(end.revoke(*live) && !end.cut()->orders && end.cut()->isolated);
}

void competing_processes(Config config) {
  std::uint64_t ref{};
  const auto id=End::provision(config).value();
  int start[2]{},reply[2]{};
  assert(::pipe(start)==0 && ::pipe(reply)==0);
  const auto child=::fork();
  assert(child>=0);
  End end(config,id,2,16);
  const auto cut=end.cut().value();
  char won{};
  if (!child) {
    assert(::read(start[0],&won,1)==1);
    const auto live=end.activate(cut,0,2,0,100);
    won=bool(live);
    assert(::write(reply[1],&won,1)==1);
    if (!live) {
      assert(::read(start[0],&won,1)==1);
      assert(end.recover_empty(cut,empty(id,1),2));
      assert(::write(reply[1],"!",1)==1);
    }
    ::pause();
    ::_exit(2);
  }
  assert(::write(start[1],"!",1)==1);
  const auto mine=end.activate(cut,0,1,0,100);
  assert(::read(reply[0],&won,1)==1 && bool(mine)!=bool(won));
  if (mine) {
    assert(end.revoke(*mine));
    assert(::write(start[1],"!",1)==1 && ::read(reply[0],&won,1)==1);
  }
  for (int fd:{start[0],start[1],reply[0],reply[1]}) ::close(fd);
  const auto term=mine ? 2U : 1U;
  const auto before=end.cut().value();
  assert(!end.activate(before,term,3,0,100));
  assert(!end.recover_empty(before,empty(id,term),3));
  int status{};
  assert(::kill(child,SIGKILL)==0 && ::waitpid(child,&status,0)==child &&
         WIFSIGNALED(status) && WTERMSIG(status)==SIGKILL);
  assert(!end.activate(before,term-1,3,0,100));
  assert(!end.activate(before,term,3,0,100));
  const auto live=end.recover_empty(before,empty(id,term),3);
  assert(live);
  const auto inherited=::fork();
  assert(inherited>=0);
  if (!inherited) {
    assert(end.try_command(*live,term+1,scope,order,100000000001ULL,ref,first_quote,105)==Result::Fenced);
    assert(end.try_report(scope,fill)==Result::Fenced);
    assert(!end.revoke(*live) && !end.cut());
    ::_exit(0);
  }
  assert(::waitpid(inherited,&status,0)==inherited && WIFEXITED(status) && !WEXITSTATUS(status));
  assert(end.try_command(*live,term+1,scope,order,100000000001ULL,ref,first_quote,105)==Result::Applied);
  assert(end.revoke(*live));
}
} // namespace

int main() {
  ::alarm(30);
  char dir[]="/tmp/gtrader-leased-counter-XXXXXX";
  assert(::mkdtemp(dir));
  const auto root=std::filesystem::canonical(dir);
  Config config{root/"binding",scope,8,55,directory()};
  binding(config);
  config.path=root/"changes";
  cut_changes(config);
  config.path=root/"lost";
  lost_order(config);
  config.path=root/"ambiguous";
  ambiguous_sync(config);
  config.path=root/"normal";
  owner_exit(config);
  config.path=root/"local-barrier";
  local_handoff_quote_barrier(config);
  config.path=root;
  empty_recovery_barriers(config);
  config.path=root/"pooled";
  pooled_order_and_issuer_continuity(config);
  config.path=root/"competition";
  competing_processes(config);
  std::filesystem::remove_all(root);
}
