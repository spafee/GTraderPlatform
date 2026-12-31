#ifdef NDEBUG
#undef NDEBUG
#endif
#include "in_memory_execution_fixture.hpp"
#include "memory_thread_io.hpp"
#include <gtrader/execution_projection/leased_counter_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <cassert>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fcntl.h>
#include <iostream>
#include <string>
#include <string_view>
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

// Even if a confirmation was committed but its response was lost, an
// ordinary activation must not reuse that term or bypass the witness.
void witness_loss(Config config) {
  auto plain=config;
  config.witness_id=777;
  assert(!End::provision(config));
  unsigned attempts=0;
  config.confirm=[&](const Config::Request& request) {
    assert(!runtime::HotPathIoScopeV1::active());
    assert(request[0]==777 && request[3]==55 && request[4]==++attempts);
    if (attempts==2) throw 1;
    return attempts>=3;
  };
  const auto id=End::provision(config).value();
  End first(config,id,2,16);
  const auto blank=first.cut().value();
  assert(!first.activate(blank,0,51,0,100));
  assert(!first.activate(blank,0,51,0,100) && attempts==1);
  End downgrade(plain,id,2,16);
  assert(!downgrade.recover_empty(downgrade.cut().value(),empty(id,1),52));
  auto other=config;
  ++other.witness_id;
  End wrong(other,id,2,16);
  assert(!wrong.recover_empty(wrong.cut().value(),empty(id,1),52));
  End next(config,id,2,16);
  assert(!next.recover_empty(next.cut().value(),empty(id,1),52) && attempts==2);
  End final(config,id,2,16);
  assert(!final.recover_empty(final.cut().value(),empty(id,1),52));
  const auto live=final.recover_empty(final.cut().value(),empty(id,2),53);
  assert(live && attempts==3 && final.revoke(*live));
}

void check_recovered_quote(End& end,const Config& config,const End::Channel& channel,bool stale) {
  const auto original=config.directory->range().first_ref+1;
  std::uint64_t ref=original;
  const auto timing=stale ? first_quote : MemoryDispatchTimeV1{104,105,105,10};
  const auto result=end.try_command(channel,2,scope,order,original,ref,timing,105);
  assert(end.revoke(channel));
  const auto cut=end.cut().value();
  assert(cut.term==2);
  if (stale) {
    assert(result==Result::Isolated && !ref && cut.isolated);
    assert(!cut.orders && !cut.facts && !cut.reserved);
  } else {
    assert(result==Result::Applied && ref==original && !cut.isolated);
    assert(cut.orders==1 && cut.facts==1 && cut.reserved==4);
  }
}

// A missing witness reply consumes the local term, but does not publish
// a channel. Independent empty-account recovery still needs the feed cut.
void witness_retry_barrier(Config config,bool throws,bool stale) {
  config.witness_id=777;
  unsigned attempts=0;
  config.confirm=[&](const Config::Request& request) {
    ++attempts;
    assert(request[4]==attempts);
    if (attempts==1) {
      if (throws) throw 1;
      return false;
    }
    return true;
  };
  const auto id=End::provision(config).value();
  End end(config,id,2,16);
  const auto blank=end.cut().value();
  assert(!end.activate(blank,0,51,0,104) && attempts==1 && end.cut()==blank);
  assert(!end.activate(blank,1,52,0,104)); // Unconfirmed term cannot authorize a handoff.
  auto proof=empty(id,1);
  assert(!end.recover_empty(blank,proof,52));
  assert(attempts==1 && end.cut()==blank);
  // A wrong local term with a newer timestamp must not raise the cutoff.
  auto wrong=empty(id,2);
  wrong.quote_barrier=105;
  assert(!end.recover_empty(blank,wrong,52) && attempts==1);
  proof.quote_barrier=104;
  const auto live=end.recover_empty(blank,proof,52);
  assert(live && attempts==2);
  check_recovered_quote(end,config,*live,stale);
}

// Each invocation runs in a fresh process. The coordinator owns the witness
// journal and supplies the original anchor even after a missing reply.
void restart_witness(std::string_view mode) {
  Config config{std::filesystem::current_path()/"lease",scope,8,55,
                test::MemoryFixture{}.strategy,directory()};
  config.witness_id=777;
  unsigned attempts=0;
  config.confirm=[&](const Config::Request& request) {
    ++attempts;
    std::cout<<"grant";
    for (auto value:request) std::cout<<' '<<value;
    std::cout<<std::endl;
    std::string reply;
    if (!(std::cin>>reply) || reply!="committed") return false;
    for (auto value:request) {
      std::uint64_t actual{};
      if (!(std::cin>>actual) || actual!=value) return false;
    }
    return true;
  };
  if (mode=="lost") {
    const auto id=End::provision(config).value();
    End end(config,id,2,16);
    const auto blank=end.cut().value();
    assert(!end.activate(blank,0,51,0,104) && attempts==1 && end.cut()==blank);
    return;
  }
  End::Anchor id{};
  assert(std::cin>>id.device>>id.inode);
  End end(config,id,2,16);
  const auto blank=end.cut().value();
  auto proof=empty(id,1);
  proof.quote_barrier=mode=="rollback" ? 103 : 104;
  const auto live=end.recover_empty(blank,proof,52);
  assert(attempts==1);
  if (mode=="rollback" || mode=="wrong-owner" || mode=="split") {
    assert(!live && end.cut()==blank);
    return;
  }
  assert(live && (mode=="stale" || mode=="fresh"));
  check_recovered_quote(end,config,*live,mode=="stale");
}

void binding(Config config) {
  std::uint64_t ref{};
  auto invalid=config;
  invalid.directory.reset();
  assert(!End::provision(invalid));
  invalid=config;
  invalid.deployment_id=0;
  assert(!End::provision(invalid));
  const auto reject=[&](auto change) {
    auto bad=config;
    change(bad.strategy);
    assert(!End::provision(bad));
  };
  reject([](auto& s) { ++s.source.epoch; });
  reject([](auto& s) { ++s.account; });
  reject([](auto& s) { ++s.max_sequence; });
  reject([](auto& s) { s.intent_id_base=UINT64_MAX-s.max_sequence+1; });
  reject([](auto& s) { s.intent_id_base=0; });
  reject([](auto& s) { s.lots=0; });
  reject([](auto& s) { s.max_age_ns=0; });
  reject([](auto& s) { s.threshold_ticks=-1; });
  reject([](auto& s) { s.side={}; });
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
  // Same scope, same directory. No change to these fields may reuse
  // the existing receiver anchor, even for an empty account.
  const auto replaced=[&](auto change) {
    auto wrong=config;
    change(wrong.strategy);
    deny(wrong,id);
  };
  replaced([](auto& s) { ++s.intent_id_base; });
  replaced([](auto& s) { ++s.lots; });
  replaced([](auto& s) { ++s.max_age_ns; });
  replaced([](auto& s) { ++s.threshold_ticks; });
  replaced([](auto& s) { s.side=contracts::Side::Sell; });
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
  // Do not learn strategy terms from the first caller. A rejected
  // request spends neither the reserved slot nor the risk token.
  const auto refuse=[&](Fact command,MemoryDispatchTimeV1 timing=first_quote) {
    ref=1;
    assert(first.try_command(*live,1,scope,command,100000000001ULL,ref,timing,105)==
           Result::Rejected && !ref);
  };
  auto bad=order;
  ++bad.plan.intent_id;
  refuse(bad);
  bad=order;
  bad.plan.side=contracts::Side::Sell;
  refuse(bad);
  bad=order;
  bad.plan.lots=bad.lots=2;
  refuse(bad);
  bad=order;
  ++bad.plan.limit_price_ticks;
  refuse(bad);
  refuse(order,{100,101,105,11});
  assert(first.try_command(*live,1,scope,order,100000000001ULL,ref,first_quote,105)==Result::Applied &&
         ref==100000000001ULL);
  assert(first.try_command(*live,1,scope,order,100000000001ULL,ref,first_quote,105)==Result::Replay && !ref);
  for (const auto event:{301U,302U,364U}) {
    const Fact cancel{0,Kind::CancelRequest,plan,1,0,event,0,event};
    refuse(cancel,{});
  }
  const Fact cancel{0,Kind::CancelRequest,plan,1,0,365,0,365};
  assert(first.try_command(*live,1,scope,cancel,100000000001ULL,ref,{},106)==Result::Applied);
  assert(first.try_command(*live,1,scope,cancel,100000000001ULL,ref,{},107)==Result::Replay && !ref);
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

Fact submission(std::uint64_t quote,std::uint64_t slot,std::uint64_t token) {
  auto f=order;
  f.quote_sequence=quote;
  f.event_id+=slot;
  f.plan.intent_id+=quote-1;
  f.plan.plan_id+=slot;
  f.plan.order_id+=slot;
  f.plan.reservation_id+=slot;
  f.plan.risk_token=token;
  return f;
}

// Even a business rejection observes the trusted receiver clock. An older
// timestamp cannot make a stale decision fresh again, including after handoff.
void rejected_command_clock(Config config) {
  const auto first=config.directory->range().first_ref+1;
  const auto second=submission(2,1,2);
  const auto next=config.directory->reference(second,0,alpha).value();
  constexpr MemoryDispatchTimeV1 timing{101,102,106,10};
  static_assert(timing.fresh(106,101) && !timing.fresh(120,101));
  const auto run=[&](const char* name,const Fact& bad,std::uint64_t original,bool handoff) {
    auto trial=config;
    trial.path/=name;
    const auto id=End::provision(trial).value();
    End end(trial,id,2,16);
    const auto live=end.activate(end.cut().value(),0,1,0,100);
    std::uint64_t ref{};
    assert(live && end.try_command(*live,1,scope,order,first,ref,first_quote,105)==Result::Applied);
    assert(end.try_command(*live,1,scope,bad,original,ref,timing,120)==Result::Rejected && !ref);
    const auto rollback=[&](const End::Channel& channel,std::uint64_t term) {
      assert(end.try_command(channel,term,scope,second,next,ref,timing,106)==Result::Isolated && !ref);
      const Fact cancel{0,Kind::CancelRequest,plan,1,0,91,0,91};
      assert(end.try_command(channel,term,scope,cancel,first,ref,{},106)==Result::Applied && ref==first);
      assert(end.revoke(channel));
    };
    if (handoff) {
      assert(end.revoke(*live));
      const auto cut=end.cut().value();
      assert(cut.receiver_ns==120 && !cut.isolated && cut.orders==1 && cut.facts==1);
      const auto current=end.activate(cut,1,2,1,101);
      assert(current);
      auto wrong=scope;
      ++wrong.account_id;
      assert(end.try_command(*live,2,scope,bad,original,ref,timing,999)==Result::Fenced && !ref);
      assert(end.try_command(*current,1,scope,bad,original,ref,timing,999)==Result::Fenced && !ref);
      assert(end.try_command(*current,2,wrong,bad,original,ref,timing,999)==Result::Fenced && !ref);
      rollback(*current,2);
    } else rollback(*live,1);
    const auto cut=end.cut().value();
    assert(cut.isolated && cut.receiver_ns==120 && cut.last_quote==1 &&
           cut.orders==1 && cut.facts==2 && cut.reserved==4);
  };
  auto bad=second;
  ++bad.plan.limit_price_ticks;
  run("rejected-price",bad,next,false);
  run("invalid-ref",second,0,true);
  bad=second;
  bad.plan.order_id=UINT64_MAX;
  run("invalid-slot",bad,next,true);
  run("reserved-event",{0,Kind::CancelRequest,plan,1,0,302,0,302},first,true);
  run("unused-slot",{0,Kind::CancelRequest,second.plan,2,0,92,0,92},next,true);
}

// A skipped local decision can leave a hole in the slot sequence. It
// cannot skip a successful risk token or move a later slot backwards.
void sparse_order_sequence(Config config) {
  const auto run=[&](const char* name,std::uint64_t first_token,std::uint64_t next_slot,
                     std::uint64_t next_token) {
    auto trial=config;
    trial.path/=name;
    const auto id=End::provision(trial).value();
    End end(trial,id,2,16);
    const auto channel=end.activate(end.cut().value(),0,1,0,100);
    assert(channel);
    const auto send=[&](const Fact& command,Result expected) {
      const auto original=trial.directory->reference(command,0,alpha).value();
      std::uint64_t ref=original;
      const auto q=command.quote_sequence;
      assert(end.try_command(*channel,1,scope,command,original,ref,
                             {99+q,100+q,104+q,10},110)==expected);
      assert(ref==(expected==Result::Applied ? original : 0));
    };
    const auto first=submission(3,1,first_token);
    const bool valid=first_token==1 && next_slot>1 && next_token==2;
    if (first_token==1) {
      send(first,Result::Applied);
      send(first,Result::Replay);
      send(submission(5,next_slot,next_token),valid ? Result::Applied : Result::Rejected);
      send(first,Result::Replay);
    } else send(first,Result::Rejected);
    if (!valid) send(submission(6,4,first_token==1 ? 2 : 1),Result::Isolated);
    assert(end.revoke(*channel));
    const auto cut=end.cut().value();
    const auto accepted=valid ? 2U : first_token==1 ? 1U : 0U;
    assert(cut.isolated==!valid && cut.orders==accepted && cut.facts==accepted &&
           cut.reserved==4*accepted && cut.last_quote==(valid ? 5U : first_token==1 ? 3U : 0U));
  };
  run("sparse-gap",1,3,2);
  run("sparse-backward",1,0,2);
  run("sparse-first-token",2,3,2);
  run("sparse-next-token",1,3,3);
}

// A replacement cannot know which empty sparse slots the old owner used
// for local risk refusals. Quiet quotes in its own term consume no slots.
void empty_handoff_slots(Config config) {
  const auto run=[&](const char* name,bool dense,std::uint64_t slot,Result expected) {
    auto trial=config;
    trial.path/=name;
    test::MemoryFixture f;
    auto r=trial.directory->range();
    r.dense=dense;
    trial.directory=CounterStrategyDirectoryV1::make(r,3,7,std::array{alpha,beta},f.slots);
    const auto id=End::provision(trial).value();
    {
      End old(trial,id,2,16);
      const auto live=old.activate(old.cut().value(),0,1,2,102);
      assert(live && old.revoke(*live));
    }
    End end(trial,id,2,16);
    auto proof=empty(id,1,2);
    proof.issued_strategy_binding=trial.directory->binding();
    const auto channel=end.recover_empty(end.cut().value(),proof,2);
    assert(channel);
    const auto send=[&](const Fact& command,Result result) {
      const auto original=trial.directory->reference(command,0,alpha).value();
      const auto q=command.quote_sequence;
      std::uint64_t ref=original;
      assert(end.try_command(*channel,2,scope,command,original,ref,
                             {99+q,100+q,104+q,10},110)==result);
      assert(ref==(result==Result::Applied ? original : 0));
    };
    const auto first=submission(5,slot,1);
    send(first,expected);
    if (expected==Result::Applied) {
      send(submission(6,slot+1,2),Result::Applied);
      send(first,Result::Replay);
    }
    assert(end.revoke(*channel));
    const auto cut=end.cut().value();
    if (expected==Result::Applied)
      assert(!cut.isolated && cut.last_quote==6 && cut.orders==2 && cut.reserved==8);
    else assert(cut.isolated && cut.last_quote==2 && !cut.facts && !cut.orders && !cut.reserved);
  };
  run("empty-sparse-retired",false,1,Result::Rejected);
  run("empty-sparse-next",false,2,Result::Applied);
  run("empty-dense-next",true,0,Result::Applied);
}

// A raw leased receiver has no in-memory owner to notice an ambiguous
// allocation. Book the fill once and keep accepting protective messages.
void pooled_partial_report(Config config,bool dense,bool exact) {
  using A=CounterParentAllocationV1;
  test::MemoryFixture f;
  auto r=config.directory->range();
  r.pooled=true;
  r.dense=dense;
  config.directory=CounterStrategyDirectoryV1::make(r,3,7,std::array{alpha,beta},f.slots);
  config.parents=A::make(std::array{A::Parent{1,alpha,4},A::Parent{2,beta,4}},
      std::array{A::Child{0,beta,{{1,2},{2,2}}},A::Child{1,alpha,{{1,2},{2,2}}}});
  config.path/=dense ? (exact ? "dense-exact" : "dense-odd") :
                       (exact ? "sparse-exact" : "sparse-odd");
  const auto id=End::provision(config).value();
  End end(config,id,2,16);
  const auto live=end.activate(end.cut().value(),0,1,0,100);
  const auto first=r.first_ref+1;
  const bool trace=std::getenv("GTRADER_TRACE_HOT_PATH")!=nullptr;
  const bool inject=trace && dense && std::getenv("GTRADER_TRACE_HOT_PATH_INJECT_IO");
  std::uint64_t ref{};
  test::memory_window(trace,dense ? "GTRADER_HOT_BEGIN:leased_dense\n" :
                                  "GTRADER_HOT_BEGIN:leased_sparse\n");
  assert(live && end.try_command(*live,1,scope,order,first,ref,first_quote,105)==Result::Applied &&
         ref==first);
  auto partial=fill;
  partial.lots=exact ? 2 : 1;
  assert(end.try_report(scope,partial)==Result::Applied);
  if (inject) {
    const int fd=::open("/dev/null",O_WRONLY);
    assert(fd>=0 && !::close(fd));
  }
  assert(end.try_report(scope,partial)==Result::Replay);
  assert(end.try_command(*live,1,scope,order,first,ref,first_quote,106)==Result::Replay && !ref);
  const auto second=submission(2,1,2);
  const auto original=config.directory->reference(second,0,alpha).value();
  if (exact) {
    // The number and the parent plan are genuine, but the next order
    // would no longer match the single strategy used on cold restart.
    auto changed=second;
    ++changed.plan.limit_price_ticks;
    assert(end.try_command(*live,1,scope,changed,original,ref,{101,102,106,10},106)==
           Result::Rejected && !ref);
  } else {
    // A protective cancellation must not consume a future submit event.
    const Fact collision{0,Kind::CancelRequest,plan,1,0,302,0,302};
    assert(end.try_command(*live,1,scope,collision,first,ref,{},106)==Result::Rejected && !ref);
  }
  assert(end.try_command(*live,1,scope,second,original,ref,{101,102,106,10},106)==
         (exact ? Result::Applied : Result::Isolated));
  assert(ref==(exact ? original : 0));
  if (!exact) {
    const Fact cancel{0,Kind::CancelRequest,plan,1,0,91,0,91};
    const Fact ack{0,Kind::Cancelled,plan,1,3,1002,0,91,3};
    const Fact late{0,Kind::Fill,plan,1,4,1003,21554,0,1,99};
    assert(end.try_command(*live,1,scope,cancel,first,ref,{},107)==Result::Applied && ref==first);
    assert(end.try_report(scope,ack)==Result::Applied);
    assert(end.try_report(scope,late)==Result::Applied);
    assert(end.try_report(scope,late)==Result::Replay);
    assert(end.try_command(*live,1,scope,second,original,ref,{101,102,106,10},108)==
           Result::Isolated && !ref);
  }
  test::memory_window(trace,dense ? "GTRADER_HOT_END:leased_dense\n" :
                                  "GTRADER_HOT_END:leased_sparse\n");
  assert(end.revoke(*live));
  const auto cut=end.cut().value();
  assert(cut.position==2 && cut.isolated==!exact);
  if (exact) assert(cut.orders==2 && cut.facts==3 && cut.reserved==6 && cut.last_quote==2);
  else assert(cut.orders==1 && cut.facts==5 && !cut.reserved && cut.last_quote==1);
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
  config.parents=A::make(parents,std::array{A::Child{0,beta,{{1,1},{2,1}}}});
  assert(config.parents && !End::provision(config));
  // Every planned slot must be recoverable under one fixed order size,
  // including a later child that hasn't been submitted yet.
  config.parents=A::make(parents,
      std::array{A::Child{0,beta,{{1,2},{2,2}}},A::Child{1,alpha,{{1,1},{2,1}}}});
  assert(config.parents && config.parents->fits(*config.directory) && !End::provision(config));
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
  const auto second=submission(2,1,2);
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

int main(int argc,char** argv) {
  if (argc==3 && std::string_view(argv[1])=="--restart-witness") {
    ::alarm(15);
    restart_witness(argv[2]);
    return 0;
  }
  const std::string_view mode=argc==2 ? argv[1] : "";
  if (argc!=1 && (argc!=2 || (mode!="--raw-split" && mode!="--raw-ambiguous"))) return 2;
  ::alarm(30);
  char dir[]="/tmp/gtrader-leased-counter-XXXXXX";
  assert(::mkdtemp(dir));
  const auto root=std::filesystem::canonical(dir);
  Config config{root,scope,8,55,test::MemoryFixture{}.strategy,directory()};
  if (argc==2) {
    for (bool dense:{false,true}) pooled_partial_report(config,dense,mode=="--raw-split");
    std::filesystem::remove_all(root);
    return 0;
  }
  config.path=root/"witness";
  witness_loss(config);
  for (bool throws:{false,true}) {
    for (bool stale:{false,true}) {
      config.path=root/(std::string(throws ? "throw" : "refuse")+(stale ? "-stale" : "-fresh"));
      witness_retry_barrier(config,throws,stale);
    }
  }
  config.path=root/"binding";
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
  rejected_command_clock(config);
  sparse_order_sequence(config);
  empty_handoff_slots(config);
  for (bool dense:{false,true})
    for (bool exact:{false,true}) pooled_partial_report(config,dense,exact);
  config.path=root/"pooled";
  pooled_order_and_issuer_continuity(config);
  config.path=root/"competition";
  competing_processes(config);
  std::filesystem::remove_all(root);
}
