#ifdef NDEBUG
#undef NDEBUG
#endif
#include "in_memory_execution_fixture.hpp"
#include <gtrader/execution_projection/counter_recovery_v1.hpp>
#include <gtrader/execution_projection/memory_sidecar_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <new>
#include <semaphore>
#include <string_view>
#include <sys/resource.h>
#include <thread>
#include <type_traits>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {
struct AllocationPause {
  std::binary_semaphore reached{0},resume{0};
};
struct RestoreAllocations {
  std::size_t bytes{},calls{},fail_at{};
  AllocationPause* before_failure{};
  std::size_t watched_bytes{},matches{};
};
thread_local RestoreAllocations* probe{};
thread_local const void* retained_slots{};
}

void* operator new(std::size_t bytes) {
  if (probe) {
    probe->bytes+=bytes;
    if (bytes==probe->watched_bytes) ++probe->matches;
    if (++probe->calls==probe->fail_at) {
      if (auto* pause=probe->before_failure) {
        pause->reached.release();
        assert(pause->resume.try_acquire_for(std::chrono::seconds(5)));
      }
      throw std::bad_alloc();
    }
  }
  if (auto* result=std::malloc(bytes ? bytes : 1)) return result;
  throw std::bad_alloc();
}
[[gnu::noinline]] void operator delete(void* p) noexcept {
  if (p==retained_slots) retained_slots=nullptr;
  std::free(p);
}
[[gnu::noinline]] void operator delete(void* p,std::size_t) noexcept { ::operator delete(p); }

namespace {
using namespace gtrader;
using namespace execution_projection;
using Receive=SimulatedCounterV1::Receive;
using Status=InMemoryExecutionStatusV1;
using Recovery=MemoryRecoveryV1;
using Mode=MemorySidecarOpenModeV1;
using Kind=MemoryRouteKindV1;
using Fact=MemoryRouteFactV1;
using State=CounterOrderStatusV1;
constexpr auto buy=contracts::Side::Buy;
constexpr MemoryScopeV1 scope{1,10,7,99,31,90,7,42,20241128,300,20,3,7};
static_assert(!std::is_copy_constructible_v<CounterRecoveryV1>);
static_assert(!std::is_copy_constructible_v<CounterAuthorityV1>);
static_assert(!std::is_move_constructible_v<CounterRecoveryV1>);

struct Fixture : test::MemoryFixture {
  // A single simulated account, two original sessions reusing a reference,
  // and a skipped slot. External identifiers have significant padding.
  CounterAuthorityV1 control{};
  std::vector<CounterRequestV1>& requests=control.requests;
  void issue() {
    requests={
      {{21,19,"007"},301,902,1,802,86,1,0},
      {{21,28,"007"},303,904,1,804,88,3,0}};
  }
  CounterSnapshotV1 snapshot{};
  Fixture() {
    issue();
    control.reference=reference;
    control.scope=::scope;
    control.account={"SIM","investor","unit","EX","F","cash","USD","futures",20241128};
    control.login={52,77,20241128,"SIM","009"};
    snapshot.login=control.login;
    control.parent_orders=control.unsettled_adjustments=control.missing_originals=0;
    control.cut=91;
    control.retired_epoch=42;
    control.exclusive_epoch=43;
    control.query_requests={11,12,13,14};
    control.config_version=73;
    control.strategy=strategy;
    control.old_sender_isolated=control.exclusive=control.final_cut=true;
    control.request_count=control.order_count=2;
    control.trade_count=3;
    control.last_quote=4;
    control.quote_barrier=104;
    control.receiver_barrier_ns=108;
    control.max_lots=12;
    control.required_settlement={20241127,17,0};
    control.opening={control.account,{20241127,17,0},132,true,true};
    control.margin_per_lot=10;
    control.fee_per_lot=1;
    snapshot.account=control.account;
    snapshot.ends={{{11,91,true,0},{12,91,true,0},{13,91,true,0},{14,91,true,0}}};
    snapshot.orders={
        {requests[1].client," 7",buy,100,4,1,3,State::Working,true,true},
        {requests[0].client,"7",buy,100,4,4,0,State::Filled,true,true}};
    snapshot.trades={{" 7","007"," 5",buy,1,99,true},
                     {"7","007","5",buy,1,98,true},
                     {"7","007","003",buy,3,99,true}};
    snapshot.position=CounterPositionV1{5,0,0,0,0,0,50,30};
    snapshot.funds=CounterFundsV1{127,44,50,30,0,3,5};
  }
  auto session(std::size_t capacity=32,MemoryProtectionV1 policy={20241128,0,0,73}) const {
    return InMemoryExecutionV1(this->scope,12,stream,31,initial,orders,slots,capacity,
                               strategy,reference,policy);
  }
};

CounterReferenceRangeV1 numbering() {
  return {scope,73,100000000000ULL,64,65,301,902,1,802,86};
}

// The private stream and the four account queries describe the same fills
// and working lots. Neither path supplies the expected figures for the other.
void compare_recovery_contracts() {
  constexpr CounterQueryScopeV1 account{1,10,7,99,20241128,31,90,7,42};
  constexpr CounterCoverageV1 cut{2,6,5,5,account};
  constexpr std::array rows{CounterOrderQueryV1{904,buy,100,4,1,3,State::Working},
                            CounterOrderQueryV1{902,buy,100,4,4,0,State::Filled}};
  constexpr ems::RoutePlanV1 first{86,100,1,10,902,1,802,7,99,4,1,buy,100,31};
  constexpr ems::RoutePlanV1 second{88,102,1,10,904,1,804,7,99,4,2,buy,100,31};
  constexpr std::array facts{
      Fact{0,Kind::Submit,first,1,0,301,0,0,4},
      Fact{0,Kind::Submit,second,3,0,303,0,0,4},
      Fact{0,Kind::Fill,first,1,2,701,0x35,0,1,98},
      Fact{0,Kind::Fill,first,1,3,702,0x303033,0,3,99},
      Fact{0,Kind::Accepted,second,3,4,703},
      Fact{0,Kind::Fill,second,3,5,704,0x2035,0,1,99}};
  constexpr std::array ledger{CounterAllocationV1{300,1,first},CounterAllocationV1{300,3,second}};
  enum Case { Normal,NoFees,SwappedPrices,PrivateCash,QueryCash,Balance,Used,Frozen,Position,
              FundsCut,Book,Quote,Plan,Token,Overflow,Insufficient,DuplicateQuote,Exact,FeeShort };
  for (auto change:{Normal,NoFees,SwappedPrices,PrivateCash,QueryCash,Balance,Used,Frozen,Position,
                    FundsCut,Book,Quote,Plan,Token,Overflow,Insufficient,DuplicateQuote,Exact,FeeShort}) {
    Fixture f;
    auto& a=f.control;
    auto& q=f.snapshot;
    CounterFundingV1 terms{10000,100,2};
    auto allocations=ledger;
    CounterAccountProofV1 proof{cut,cut,cut,9990,9190,500,300,allocations};
    q.position=CounterPositionV1{5,0,0,0,0,0,500,300};
    q.funds=CounterFundsV1{9990,9184,500,300,0,6,10};
    switch (change) {
      case Normal: break;
      case SwappedPrices:
        // Swapping two one-lot prices preserves total turnover,
        // position and fees. Neither independent cut sees the other history.
        std::swap(q.trades[0].price_ticks,q.trades[1].price_ticks);
        break;
      case NoFees:
        terms.fee_per_fill_lot=0;
        proof.balance=10000;
        proof.available=9200;
        q.funds=CounterFundsV1{10000,9200,500,300,0,0,0};
        break;
      case Exact:
      case FeeShort:
        terms.opening_balance=change==Exact ? 816 : 815;
        proof.balance=terms.opening_balance-10;
        proof.available=change==Exact ? 6 : 5;
        q.funds=CounterFundsV1{proof.balance,0,500,300,0,6,10};
        break;
      case PrivateCash: q.funds->available=9190; break;
      case QueryCash: proof.available=9184; break;
      case Balance: ++proof.balance; ++q.funds->balance; break;
      case Used: ++proof.used_margin; ++q.funds->current_margin; ++q.position->used_margin; break;
      case Frozen: ++proof.frozen_margin; ++q.funds->frozen_margin; ++q.position->frozen_margin; break;
      case Position: ++proof.position_cut.position; ++q.position->long_today; break;
      case FundsCut: --proof.funds_cut.last_source; --q.ends[3].cut; break;
      case Book: ++allocations.back().book_id; ++a.scope.book_id; break;
      case Quote: ++allocations.back().quote_sequence; ++a.requests.back().quote_sequence; break;
      case DuplicateQuote: allocations.back().quote_sequence=a.requests.back().quote_sequence=1; break;
      case Plan: ++allocations.back().plan.plan_id; ++a.requests.back().plan_id; break;
      case Token: std::swap(allocations[0].plan.risk_token,allocations[1].plan.risk_token); break;
      case Overflow: terms.margin_per_lot=UINT64_MAX; break;
      case Insufficient: terms.opening_balance=809; break;
    }
    a.opening.balance=terms.opening_balance;
    a.margin_per_lot=terms.margin_per_lot;
    a.fee_per_lot=terms.fee_per_fill_lot;
    SimulatedCounterV1 stream(scope,12,2,6,terms);
    for (const auto& fact:facts) assert(stream.record(scope,fact));
    const bool accepted=change==Normal || change==NoFees || change==Exact || change==SwappedPrices;
    const bool private_ok=accepted || change==PrivateCash || change==FeeShort;
    assert(stream.fence_and_close(cut,rows,&proof)==private_ok);
    assert(stream.claim_recovery()==private_ok);
    if (private_ok) {
      assert(stream.position_lots()==5 && stream.reserved_lots()==3);
      auto conflict=proof;
      ++conflict.balance;
      assert(!stream.fence_and_close(cut,rows,&conflict) && !stream.claim_recovery());
    }

    auto owner=f.session();
    SimulatedCounterV1 venue(scope,12,64,512);
    CounterSendFenceV1 sender(scope,42,CounterSendFenceV1::OriginalIssuer{});
    CounterRecoveryV1 claim(a,sender);
    // A query has no private risk token. It must derive both tokens from
    // the independent issued order sequence, even if query rows are reversed.
    const bool query_ok=accepted || change==QueryCash || change==Token || change==Quote;
    assert((claim.restore(owner,q,nullptr,&venue)==Recovery::Ready)==query_ok);
    assert(bool(claim.receiver_permit())==query_ok);
    const auto* verified=claim.account_cut(q.account);
    assert(bool(verified)==query_ok);
    if (!query_ok) {
      Fact out{};
      assert(!owner.healthy() && venue.facts().empty());
      assert(owner.try_route(f.quote(5),109,out)!=Status::HandedOff && out==Fact{});
      continue;
    }
    assert(owner.position_lots()==5 && owner.reserved_lots()==3);
    assert(verified->funds.available==q.funds->available);
    assert(verified->cash_only_order_limit==(change==Exact ? 0u : (change==NoFees ? 23u : 22u)));
    if (accepted) {
      assert(proof.balance==q.funds->balance && proof.used_margin==q.funds->current_margin &&
             proof.frozen_margin==q.funds->frozen_margin);
      assert(proof.available==q.funds->available+q.funds->frozen_commission);
      // The query synthesizes delivery, source and event IDs. Match only
      // by execution identity and compare the reconstructed allocation.
      const auto restored=venue.facts();
      assert(std::ranges::count(stream.facts(),Kind::Fill,&Fact::kind)==3);
      assert(std::ranges::count(restored,Kind::Fill,&Fact::kind)==3);
      for (const auto& fill:stream.facts()) {
        if (fill.kind!=Kind::Fill) continue;
        const auto match=std::ranges::find(restored,fill.execution_id,&Fact::execution_id);
        assert(match!=restored.end() && match->kind==Kind::Fill);
        assert(match->plan==fill.plan && match->quote_sequence==fill.quote_sequence &&
               match->lots==fill.lots);
        auto price=fill.price_ticks;
        if (change==SwappedPrices && fill.execution_id==0x35) price=99;
        if (change==SwappedPrices && fill.execution_id==0x2035) price=98;
        assert(match->price_ticks==price);
      }
    }
    if (change==Exact) {
      Fact out{};
      assert(owner.try_route(f.quote(5),109,out)==Status::RiskRejected && out==Fact{});
    }
    assert(venue.orders().size()==ledger.size());
    for (std::size_t i=0;i<ledger.size();++i) {
      const auto& order=venue.orders()[i].submit;
      auto expected=ledger[i];
      if (change==Quote && i==1) {
        // A first handoff trusts the issuer's mapping. The venue alone
        // cannot distinguish a valid gap from a different signal.
        expected.quote_sequence=4;
        expected.plan.intent_id=103;
      }
      assert(venue.scope().book_id==expected.book_id &&
             order.quote_sequence==expected.quote_sequence && order.plan==expected.plan);
    }
    assert(owner.retire_gateway());
    assert(!venue.claim_recovery());
  }
}

void use_numbered_requests(Fixture& f) {
  auto& proof=f.control.numbered.emplace();
  proof.range=numbering();
  const auto first=proof.range.first_ref,second=first+130;
  proof.sources={{21,28,{second}},{21,19,{first}}};
  auto& q=f.snapshot;
  q.orders.front().client.order_ref=q.trades.front().order_ref=std::to_string(second);
  q.orders.back().client.order_ref=q.trades[1].order_ref=q.trades[2].order_ref=std::to_string(first);
  f.requests.clear();
}

void numbered_queries_recover_slots_and_quote_gaps() {
  Fixture f;
  auto layout=numbering();
  assert(layout.matches(scope,73,f.strategy.max_sequence,f.slots));
  std::uint64_t previous=0;
  for (std::uint64_t seq=1;seq<=layout.max_quote;++seq) {
    for (std::uint64_t slot=0;slot<std::min(seq,layout.slots);++slot) {
      Fact row{0,Kind::Submit,{86+slot,99+seq,1,10,902+slot,1,802+slot,
          7,99,4,slot+1,buy,100,31},seq,0,301+slot,0,0,4};
      const auto ref=layout.reference(row);
      assert(ref && *ref==layout.first_ref+(seq-1)*64+slot && *ref>previous);
      previous=*ref;
      ++row.plan.reservation_id;
      assert(!layout.reference(row));
    }
  }
  auto end=layout;
  end.first_ref=1000000000000ULL-layout.max_quote*layout.slots;
  assert(end.matches(scope,73,f.strategy.max_sequence,f.slots));
  ++end.first_ref;
  assert(!end.matches(scope,73,f.strategy.max_sequence,f.slots));
  for (auto n:{0ULL,99999999999ULL,1000000000000ULL,~0ULL}) {
    end=layout;
    end.first_ref=n;
    assert(!end.matches(scope,73,65,f.slots));
  }
  end=layout;
  end.max_quote=UINT64_MAX;
  assert(!end.matches(scope,73,UINT64_MAX,f.slots));
  end=layout;
  end.first_plan=UINT64_MAX;
  assert(!end.matches(scope,73,65,f.slots));
  for (int change=0;change<30;++change) {
    Fixture b;
    auto& a=b.control;
    auto& q=b.snapshot;
    use_numbered_requests(b);
    auto& proof=*a.numbered;
    const auto first=layout.first_ref;
    const auto second=first+130;
    auto expected=Recovery::Incomplete;
    switch (change) {
      case 0: expected=Recovery::Ready; break;
      case 1: b.issue(); break; // two conflicting representations
      case 2: ++proof.range.config_version; break;
      case 3: ++proof.range.scope.account_id; break;
      case 4: ++proof.range.max_quote; break;
      case 5: ++proof.range.slots; break;
      case 6: ++b.slots.back().reservation_id; break; // unused slot
      case 7: proof.sources.pop_back(); break;
      case 8: proof.sources.front().references[0]=first; break;
      case 9: proof.sources.front().references[0]=first-1; break;
      case 10: proof.sources.front().references[0]=first+65*64; break;
      case 11: ++proof.sources.front().session; break;
      case 12: q.orders.front().client.order_ref.erase(0,1); break;
      case 13: proof.cancels.emplace(first+1,991); ++a.request_count; break;
      case 14: proof.cancels.emplace(second,991); break;
      case 15: proof.sources.push_back({21,28,{}}); break;
      case 16: ++proof.range.first_order; break;
      case 17: proof.sources.front().references[0]=first+2; break;
      case 18: proof.sources.front().references.push_back(second); break;
      case 19: proof.range.first_ref=0; break;
      case 20:
        // Restore an actual cancel using only its sparse independent association.
        proof.cancels.emplace(second,991);
        ++a.request_count;
        q.orders.front().working=0;
        q.orders.front().status=State::Cancelled;
        q.position->frozen_margin=0;
        q.funds=CounterFundsV1{127,77,50,0,0,0,5};
        expected=Recovery::Ready;
        break;
      case 21: // One session delivered its independent references out of order.
        proof.sources={{21,28,{second,first}}};
        q.orders.back().client.session=28;
        std::ranges::reverse(q.orders);
        expected=Recovery::Ready;
        break;
      case 22: // Two fully matched session keys still cannot claim one numbered quote.
        proof.sources.front().references[0]=first;
        q.orders.front().client.order_ref=q.trades.front().order_ref=std::to_string(first);
        expected=Recovery::StateMismatch;
        break;
      case 23: // Distinct numbered slots for the same quote.
        proof.sources.back().references[0]=second-1;
        q.orders.back().client.order_ref=q.trades[1].order_ref=q.trades[2].order_ref=
            std::to_string(second-1);
        expected=Recovery::StateMismatch;
        break;
      case 24: // Counter agrees with itself but substituted a different request.
        q.orders.front().client.order_ref=q.trades.front().order_ref=std::to_string(second-1);
        break;
      case 25:
        proof.sources.back().session=q.orders.back().client.session=28;
        break;
      case 26:
        proof.cancels.emplace(second,0);
        ++a.request_count;
        break;
      case 27:
        q.trades.front().order_ref=std::to_string(first);
        expected=Recovery::StateMismatch;
        break;
      case 28:
        q.orders.front().confirmed=false;
        break;
      case 29: // Issuer validation must still precede duplicate query detection.
        proof.sources.back().references.clear();
        q.orders.front().client=q.orders.back().client;
        break;
    }
    auto next=b.session();
    SimulatedCounterV1 venue(scope,12,64,512);
    CounterSendFenceV1 sender(scope,42,CounterSendFenceV1::OriginalIssuer{});
    CounterRecoveryV1 claim(a,sender);
    const auto result=claim.restore(next,q,nullptr,&venue);
    const bool ok=expected==Recovery::Ready;
    assert(result==expected && bool(claim.receiver_permit())==ok);
    if (!ok) {
      assert(!next.healthy() && venue.facts().empty());
      continue;
    }
    assert(next.position_lots()==5 && next.reserved_lots()==(change==20?0:3));
    // Legacy single-lane references carry no independent strategy identity.
    assert(!claim.strategy_for_order(q.account,q.orders.front().client,q.orders.front().order_sys_id));
    assert(!claim.strategy_for_trade(q.account,q.trades.front()));
    const auto fill=claim.known_fill(q.account,q.trades.front());
    assert(fill && fill->plan.order_id==904 && fill->plan.plan_id==88 &&
           fill->quote_sequence==3 && fill->plan.risk_token==2);
    assert(next.retire_gateway());
  }
}

// Independent issuer and query fixtures use the same original session. The
// two orders have the same price, side and quantity. The earlier order was
// issued by the later directory entry and has two executions.
struct StrategyFixture : Fixture {
  using Entry=CounterStrategyInstanceV1;
  static constexpr std::array entries{Entry{11,101,4},Entry{17,202,9}};
  CounterReferenceRangeV1 range=numbering();

  explicit StrategyFixture(bool enumeration=false) {
    range.strategy_count=entries.size();
    auto& a=control;
    auto& q=snapshot;
    a.strategy_directory=CounterStrategyDirectoryV1::make(range,21,28,entries,slots);
    assert(a.strategy_directory);
    a.issued_strategy_binding=a.strategy_directory->binding();
    const auto first=range.first_ref+1,second=range.first_ref+260;
    requests.clear();
    if (enumeration) {
      a.enumerated.emplace(CounterEnumerationV1{
          range,21,28,a.cut,a.query_requests[0],a.query_requests[1],true,true,true,{}});
    } else {
      auto& proof=a.numbered.emplace();
      proof.range=range;
      proof.sources={{21,28,{first,second}}};
    }
    q.orders.back().client.session=28;
    q.orders.back().client.order_ref=q.trades[1].order_ref=q.trades[2].order_ref=std::to_string(first);
    q.orders.front().client.order_ref=q.trades.front().order_ref=std::to_string(second);
    a.login.maximum_ref=q.login.maximum_ref=q.orders.front().client.order_ref;
  }

  void revise() {
    auto updated=entries;
    ++updated.back().revision;
    control.strategy_directory=CounterStrategyDirectoryV1::make(range,21,28,updated,slots);
    assert(control.strategy_directory);
  }
};

void only_verified_original_keys_publish_strategy_assignments() {
  enum Case { Valid,DirectoryMissing,BothMissing,BindingMissing,ChangedRevision,WrongSession,
              WrongRange,WrongTrade,RewrittenNumber,End };
  for (bool enumeration:{false,true}) for (int change=Valid;change<End;++change) {
    StrategyFixture f(enumeration);
    auto& a=f.control;
    auto& q=f.snapshot;
    const auto& first=q.orders.back();
    auto& second=q.orders.front();
    switch (change) {
      case Valid: q.trades.push_back(q.trades[1]); break;
      case DirectoryMissing: a.strategy_directory.reset(); break;
      case BothMissing: a.strategy_directory.reset(); a.issued_strategy_binding.clear(); break;
      case BindingMissing: a.issued_strategy_binding.clear(); break;
      case ChangedRevision: f.revise(); break;
      case WrongRange: case WrongSession: {
        auto r=f.range;
        if (change==WrongRange) ++r.first_ref;
        a.strategy_directory=CounterStrategyDirectoryV1::make(
            r,21,change==WrongSession ? 29 : 28,f.entries,f.slots);
        assert(a.strategy_directory);
        a.issued_strategy_binding=a.strategy_directory->binding();
        break;
      }
      case WrongTrade: q.trades.front().order_ref=first.client.order_ref; break;
      case RewrittenNumber:
        // Only the independent list can disprove a consistent rewrite to
        // another valid strategy number by an untrusted source.
        if (enumeration) continue;
        second.client.order_ref=q.trades.front().order_ref=std::to_string(f.range.first_ref+261);
        a.login.maximum_ref=q.login.maximum_ref=second.client.order_ref;
        break;
    }
    auto owner=f.session();
    CounterRecoveryV1 claim(a);
    const auto unpublished=[&] {
      assert(!claim.strategy_for_order(q.account,first.client,first.order_sys_id));
      assert(!claim.strategy_for_trade(q.account,q.trades[1]) && !claim.receiver_permit());
    };
    unpublished();
    const auto result=claim.restore(owner,q);
    if (change!=Valid) {
      assert(result==(change==WrongTrade ? Recovery::StateMismatch : Recovery::Incomplete));
      assert(!owner.healthy());
      unpublished();
      continue;
    }
    assert(result==Recovery::Ready && !claim.receiver_permit());
    assert(claim.strategy_for_order(q.account,first.client,first.order_sys_id)==f.entries[1]);
    assert(claim.strategy_for_order(q.account,second.client,second.order_sys_id)==f.entries[0]);
    for (std::size_t i=0;i<q.trades.size();++i) {
      const auto& t=q.trades[i];
      assert(claim.replay_fill(owner,q.account,t)==Status::Replay);
      assert(claim.strategy_for_trade(q.account,t)==f.entries[i==0 ? 0 : 1]);
    }
    assert(owner.position_lots()==5 && owner.reserved_lots()==3);
    auto account=q.account;
    ++account.trading_day;
    assert(!claim.strategy_for_order(account,first.client,first.order_sys_id));
    assert(!claim.strategy_for_trade(account,q.trades[1]));
    auto key=first.client;
    ++key.session;
    assert(!claim.strategy_for_order(q.account,key,first.order_sys_id));
    assert(!claim.strategy_for_order(q.account,first.client,second.order_sys_id));
    auto trade=q.trades[1];
    trade.order_ref=second.client.order_ref;
    assert(!claim.strategy_for_trade(q.account,trade));
    trade=q.trades[1];
    ++trade.price_ticks;
    assert(!claim.strategy_for_trade(q.account,trade));
  }
}

// Two consecutive submits in different strategy lanes, with identical
// economics. Only the original client keys and the issued directory assign them.
struct BatchFixture : StrategyFixture {
  static constexpr std::string_view ids="0123456789ABCDEFGHIJKLMNOPQRSTUV";
  static_assert(ids.size()==MemorySidecarV1::max_batch);
  BatchFixture() : StrategyFixture(true) {
    auto& q=snapshot;
    strategy.lots=control.strategy.lots=16;
    for (auto& o:orders) o.lots=16;
    control.max_lots=control.trade_count=32;
    control.opening.balance=352;
    control.login.maximum_ref=q.login.maximum_ref=q.orders.front().client.order_ref=
        std::to_string(range.first_ref+130);
    for (auto& o:q.orders) {
      o.lots=o.filled=16;
      o.working=0;
      o.status=State::Filled;
    }
    q.trades.clear();
    for (std::size_t i=0;i<ids.size();++i) {
      const auto& o=q.orders[1-i%2];
      q.trades.push_back({o.order_sys_id,o.client.order_ref,std::string(1,ids[i]),buy,1,99,true});
    }
    q.position=CounterPositionV1{32,0,0,0,0,0,320,0};
    q.funds=CounterFundsV1{320,0,320,0,0,0,32};
  }
  auto session() const {
    return InMemoryExecutionV1(this->scope,control.max_lots,stream,31,initial,orders,slots,64,
                               strategy,reference,MemoryProtectionV1{20241128,0,0,73});
  }
};

void recover_strategy_fills_after_a_lost_batch_ack() {
  using Step=MemorySidecarStepV1;
  char directory[]="/tmp/gt337-batch-XXXXXX";
  assert(::mkdtemp(directory));
  const auto path=std::filesystem::path(directory)/"facts";
  std::string issued;
  {
    BatchFixture f;
    issued=f.control.issued_strategy_binding;
    auto prior=f.session();
    SimulatedCounterV1 empty(scope,32,1,1);
    constexpr CounterQueryScopeV1 account{1,10,7,99,20241128,31,90,7,42};
    assert(empty.fence_and_close({0,0,1,0,account}));
    assert(prior.start_empty(empty,99)==Recovery::Ready);
    std::array<Fact,2> sent{};
    for (std::size_t i=0;i<sent.size();++i) {
      assert(prior.try_route(f.quote(i+1),105+i,sent[i])==Status::HandedOff);
      const auto ref=f.control.strategy_directory->reference(sent[i],1-i,f.entries[1-i]);
      assert(ref && std::to_string(*ref)==f.snapshot.orders[1-i].client.order_ref);
    }
    for (std::size_t i=0;i<f.ids.size();++i) {
      const auto& order=sent[i%2];
      const Fact fill{0,Kind::Fill,order.plan,order.quote_sequence,i+2,720+i,
                      static_cast<std::uint64_t>(f.ids[i]),0,1,99};
      assert(prior.try_report(scope,fill)==Status::ReportApplied);
    }
    // One confirmed submit, one fully synced but unacknowledged batch,
    // and a final fill that never reached the writer.
    std::thread writer([&] {
      unsigned syncs=0;
      MemorySidecarV1 log(path,scope,Mode::CreateNew,{&syncs,nullptr,
          [](void* context,int fd) noexcept {
            assert(::fsync(fd)==0);
            if (++*static_cast<unsigned*>(context)==1) return 0;
            errno=EIO;
            return -1;
          }});
      assert(log.consume_one(prior)==Step::Stored);
      assert(log.consume_batch(prior,MemorySidecarV1::max_batch)==Step::Failed);
      assert(!log.healthy() && log.consume_one(prior)==Step::Failed && syncs==2);
    });
    writer.join();
    assert(prior.sidecar_failed() && prior.delivered()==1 && prior.pending()==33);
  }
  for (bool full:{false,true}) {
    BatchFixture f;
    f.control.issued_strategy_binding=issued;
    f.control.minimum_local_delivery=full ? 34 : 1;
    auto& q=f.snapshot;
    std::ranges::reverse(q.trades);
    auto owner=f.session();
    CounterRecoveryV1 claim(f.control);
    {
      MemorySidecarV1 log(path,scope,Mode::RecoverExisting);
      assert(log.healthy() && log.facts().size()==(full ? 34 : 33));
      const auto reject=[&](BatchFixture& invalid,Recovery expected) {
        invalid.control.issued_strategy_binding=issued;
        invalid.control.minimum_local_delivery=34;
        auto held=invalid.session();
        CounterRecoveryV1 blocked(invalid.control);
        assert(blocked.restore(held,invalid.snapshot,&log)==expected);
        assert(!held.healthy() && !blocked.account_cut(q.account) && !blocked.receiver_permit());
        assert(!blocked.strategy_for_trade(q.account,q.trades.front()));
      };
      if (!full) {
        BatchFixture short_prefix;
        reject(short_prefix,Recovery::PrefixConflict);
      } else {
        BatchFixture missing,changed,swapped;
        missing.control.strategy_directory.reset();
        changed.revise();
        // Keep the position, funds, order quantities and prices identical.
        auto& trades=swapped.snapshot.trades;
        std::swap(trades[0].trade_id,trades[1].trade_id);
        reject(missing,Recovery::Incomplete);
        reject(changed,Recovery::Incomplete);
        reject(swapped,Recovery::PrefixConflict);
      }
      assert(claim.restore(owner,q,&log)==Recovery::Ready && !claim.receiver_permit());
      assert(owner.delivered()==log.facts().size());
      Fact out{};
      assert(owner.try_route(f.quote(5),109,out)==Status::Unavailable && out==Fact{});
      for (std::size_t i=0;i<q.orders.size();++i) {
        const auto& o=q.orders[i];
        assert(claim.strategy_for_order(q.account,o.client,o.order_sys_id)==f.entries[i]);
      }
      for (const auto& t:q.trades) {
        assert(claim.strategy_for_trade(q.account,t)==f.entries[t.order_sys_id=="7" ? 1 : 0]);
        assert(claim.replay_fill(owner,q.account,t)==Status::Replay);
      }
      assert(owner.position_lots()==32 && owner.reserved_lots()==0);
      assert(owner.pending()==(full ? 0 : 1));
    }
    if (!full) {
      std::thread drain([&] {
        MemorySidecarV1 log(path,scope,Mode::RecoverExisting);
        assert(log.consume_one(owner)==Step::Stored && log.consume_one(owner)==Step::Empty);
      });
      drain.join();
    }
  }
  std::filesystem::remove_all(directory);
}

void superseding_grant_cannot_reassign_existing_fills() {
  StrategyFixture foreign;
  auto denied=foreign.session();
  CounterSendFenceV1 unused(scope,42,CounterSendFenceV1::OriginalIssuer{});
  SimulatedCounterV1 empty(scope,12,64,512);
  CounterRecoveryV1 view(foreign.control,unused);
  assert(view.restore(denied,foreign.snapshot,nullptr,&empty)==Recovery::ScopeMismatch);
  assert(!view.receiver_permit() && !denied.healthy());
  const auto original_login=[](StrategyFixture& fixture) {
    auto& login=fixture.control.login;
    login.front=21;
    login.session=28;
    fixture.snapshot.login=login;
  };
  StrategyFixture a;
  original_login(a);
  auto owner=a.session();
  CounterSendFenceV1 sender(scope,42,CounterSendFenceV1::OriginalIssuer{});
  SimulatedCounterV1 venue(scope,12,64,512);
  CounterRecoveryV1 first(a.control,sender);
  assert(first.restore(owner,a.snapshot,nullptr,&venue)==Recovery::Ready && owner.retire_gateway());
  for (bool rewrite:{true,false}) {
    StrategyFixture f(true);
    original_login(f);
    auto& auth=f.control;
    auth.retired_epoch=43;
    auth.exclusive_epoch=44;
    if (rewrite) {
      // Self-consistent replacement, but the retired grant still binds
      // every earlier execution to its original strategy revision.
      f.revise();
      auth.issued_strategy_binding=auth.strategy_directory->binding();
    }
    auto next=f.session();
    SimulatedCounterV1 gateway(scope,12,64,512);
    CounterRecoveryV1 claim(auth,sender);
    const auto result=claim.restore(next,f.snapshot,nullptr,&gateway);
    const auto& trade=f.snapshot.trades[1];
    if (rewrite) {
      assert(result==Recovery::StateMismatch && !next.healthy() && !claim.receiver_permit());
      assert(!claim.strategy_for_trade(auth.account,trade) && gateway.facts().empty());
      assert(!claim.strategy_for_order(auth.account,f.snapshot.orders.back().client,trade.order_sys_id));
    } else {
      assert(result==Recovery::Ready && claim.receiver_permit());
      assert(claim.strategy_for_trade(auth.account,trade)==f.entries[1]);
      assert(next.retire_gateway());
    }
  }
}

// The original session differs from the new login. Only an explicit closed
// enumeration may supply the missing submit list. There is no local prefix.
void enumerated_queries_require_a_closed_original_session() {
  enum Case { Complete,Cancelled,Denied,MissingList,MixedList,MixedNumbers,
              Submissions,Trades,StillInFlight,Cut,OrderRequest,TradeRequest,LastPage,
              OrderCount,TradeCount,RequestCount,Front,Session,Config,QuoteRange,
              TooShort,Padded,NonDigit,Outside,Future,InvalidSlot,WrongTrade,
              DuplicateTrade,Conflict,MissingCancel,OtherCancel,NoDenial,End };
  for (int change=Complete;change<End;++change) {
    Fixture f;
    auto& a=f.control;
    auto& q=f.snapshot;
    auto& e=a.enumerated.emplace(CounterEnumerationV1{
        numbering(),21,28,a.cut,a.query_requests[0],a.query_requests[1],true,true,true,{}});
    const auto first=e.range.first_ref,second=first+130;
    auto& later=q.orders.front();
    auto& filled=q.orders.back();
    filled.client.session=e.session;
    filled.client.order_ref=q.trades[1].order_ref=q.trades[2].order_ref=std::to_string(first);
    // Keep the order and trade in agreement even on a malformed reference.
    const auto returned=[&](const std::string& ref) {
      later.client.order_ref=q.trades[0].order_ref=ref;
    };
    returned(std::to_string(second));
    a.login.maximum_ref=q.login.maximum_ref=later.client.order_ref;
    f.requests.clear();
    switch (change) {
      case Complete: break;
      case MissingList: a.enumerated.reset(); break;
      case MixedList:
        f.issue();
        f.requests.front().client=filled.client;
        f.requests.back().client=later.client;
        break;
      case MixedNumbers:
        a.numbered.emplace().range=e.range;
        a.numbered->sources={{e.front,e.session,{first,second}}};
        break;
      case Submissions: e.all_submissions=false; break;
      case Trades: e.all_trades=false; break;
      case StillInFlight: e.prior_requests_final=false; break;
      case Cut: --e.cut; break;
      case OrderRequest: e.order_request=e.trade_request; break;
      case TradeRequest: e.trade_request=e.order_request; break;
      case LastPage: q.ends[1].complete=false; break;
      case OrderCount: ++a.order_count; break;
      case TradeCount: ++a.trade_count; break;
      case RequestCount: ++a.request_count; break;
      case Front: ++e.front; break;
      case Session: ++filled.client.session; break;
      case Config: ++e.range.config_version; break;
      case QuoteRange: --e.range.max_quote; break;
      case TooShort: returned("10000000130"); break;
      case Padded: returned("0100000000130"); break;
      case NonDigit: returned("10000000013x"); break;
      case Outside: returned(std::to_string(first+e.range.slots*e.range.max_quote)); break;
      case Future: returned(std::to_string(first+4*64+2)); break;
      case InvalidSlot: returned(std::to_string(first+2*64+3)); break;
      case WrongTrade: q.trades.front().order_ref=filled.client.order_ref; break;
      case DuplicateTrade: case Conflict:
        q.trades.push_back(q.trades.front());
        if (change==Conflict) --q.trades.back().price_ticks;
        break;
      case Cancelled: case MissingCancel: case OtherCancel:
        later.working=0;
        later.status=State::Cancelled;
        q.position->frozen_margin=0;
        q.funds=CounterFundsV1{127,77,50,0,0,0,5};
        if (change!=MissingCancel) {
          e.cancels.emplace(change==OtherCancel ? second-1 : second,991);
          ++a.request_count;
        }
        break;
      case Denied: case NoDenial:
        e.cancels.emplace(first,991);
        ++a.request_count;
        if (change==Denied)
          a.final_cancel_rejections=CounterAuthorityV1::CancelRejectionBatch{
              a.account,a.cut,true,{{991,{filled.client,filled.order_sys_id}}}};
        break;
    }
    auto owner=f.session();
    SimulatedCounterV1 venue(scope,12,64,512);
    CounterSendFenceV1 sender(scope,42,CounterSendFenceV1::OriginalIssuer{});
    CounterRecoveryV1 claim(a,sender);
    const auto result=claim.restore(owner,q,nullptr,&venue);
    const auto permit=claim.receiver_permit();
    Fact request{};
    if (change!=Complete && change!=Cancelled && change!=Denied && change!=DuplicateTrade) {
      const auto expected=change==WrongTrade || change==Conflict ?
          Recovery::StateMismatch : Recovery::Incomplete;
      assert(result==expected && !permit && !owner.healthy() && !owner.pending());
      assert(owner.try_route(f.quote(5),109,request)!=Status::HandedOff &&
             request==Fact{} && venue.facts().empty());
      continue;
    }
    assert(result==Recovery::Ready && permit && !owner.delivered() && venue.orders().size()==2);
    assert(venue.orders()[0].submit.plan.order_id==902 && venue.orders()[1].submit.plan.order_id==904);
    assert(venue.orders()[0].cancel_request_id==(change==Denied ? 991 : 0));
    assert(venue.orders()[1].cancel_request_id==(change==Cancelled ? 991 : 0));
    for (const auto& t:q.trades) assert(claim.replay_fill(owner,q.account,t)==Status::Replay);
    assert(owner.position_lots()==5 && owner.reserved_lots()==(change==Cancelled ? 0 : 3));
    assert(owner.try_route(f.quote(4),108,request)==Status::Unavailable && request==Fact{});
    assert(owner.try_route(f.quote(5),109,request)==Status::HandedOff && request.plan.plan_id==90);
    std::thread receiver([&] {
      Fact item{};
      assert(venue.bind_receiver(permit) && venue.try_receive(109,item)==Receive::Accepted &&
             item==request && venue.try_receive(109,item)==Receive::Empty);
    });
    receiver.join();
    assert(owner.retire_gateway());
  }
}

// Stop at the second query row, after indexing the entire issuer record but
// before projecting any routes. Vary only the size of the independent set.
RestoreAllocations issuer_scratch(bool numbered,std::size_t count,std::size_t fail_at=0) {
  Fixture f;
  auto& a=f.control;
  auto& q=f.snapshot;
  const auto range=numbering();
  a.last_quote=a.request_count=a.order_count=count;
  a.requests.clear();
  if (numbered) {
    a.numbered.emplace().range=range;
    a.numbered->sources={{21,19,{}}};
  }
  q.orders.front()=q.orders.back();
  q.orders.resize(count);
  for (auto i=count;i-- > 0;) {
    const auto ref=range.first_ref+i*range.slots+i;
    if (numbered) a.numbered->sources.front().references.push_back(ref);
    else a.requests.push_back({{21,19,std::to_string(ref)},301+i,902+i,1,802+i,86+i,i+1,0});
  }
  auto owner=f.session();
  CounterRecoveryV1 claim(a);
  RestoreAllocations allocations{0,0,fail_at};
  probe=&allocations;
  const auto result=claim.restore(owner,q);
  probe=nullptr;
  assert(result==(fail_at ? Recovery::Capacity : Recovery::StateMismatch));
  assert(!owner.healthy() && !owner.pending() && !claim.receiver_permit());
  auto other=f.session();
  assert(claim.restore(other,q)==Recovery::Claimed);
  return allocations;
}

void issuer_index_has_bounded_scratch() {
  for (bool numbered:{false,true}) {
    constexpr auto count=Fixture::count;
    const auto small=issuer_scratch(numbered,2);
    const auto large=issuer_scratch(numbered,count);
    for (std::size_t i=1;i<=large.calls;++i) issuer_scratch(numbered,count,i);
    const auto width=sizeof(void*)+(numbered ? sizeof(std::uint64_t) : 0);
    assert(large.bytes<=small.bytes+(count-2)*width);
  }
}

void ordinary_queries_rebuild_without_a_report_stream() {
  Fixture f;
  auto next=f.session();
  f.snapshot.trades.push_back(f.snapshot.trades.front());
  CounterRecoveryV1 claim(f.control);
  assert(claim.restore(next,f.snapshot)==Recovery::Ready);
  assert(next.position_lots()==5 && next.reserved_lots()==3);
  assert(next.delivered()==0 && next.pending()>=5);
  const auto late=claim.known_fill(f.snapshot.account,f.snapshot.trades.front());
  assert(late && late->plan.plan_id==88 && late->lots==1 && late->price_ticks==99);
  assert(next.try_report(scope,*late)==Status::Replay && next.position_lots()==5);
  Fact out{};
  assert(next.try_route(f.quote(4),108,out)==Status::Unavailable && out==Fact{});
  assert(next.try_route(f.quote(5),109,out)==Status::HandedOff);
  assert(out.plan.plan_id==90 && out.quote_sequence==5 && next.reserved_lots()==7);
  assert(next.try_route(f.quote(6),110,out)==Status::RiskRejected && out==Fact{});
  assert(next.reserved_lots()==7);
  auto other=f.session();
  assert(claim.restore(other,f.snapshot)==Recovery::Claimed);
  assert(!other.reserved_lots());
  CounterRecoveryV1 alias(f.control);
  auto third=f.session();
  assert(alias.restore(third,f.snapshot)==Recovery::Claimed);
  assert(!other.healthy() && !third.healthy());
  auto changed=f.snapshot.trades[0];
  ++changed.lots;
  assert(!claim.known_fill(f.snapshot.account,changed));
  auto mismatch=f.snapshot.account;
  mismatch.unit="X";
  assert(!claim.known_fill(mismatch,f.snapshot.trades[0]));
  f.control.account=mismatch;
  assert(claim.known_fill(f.snapshot.account,f.snapshot.trades[0])==late);
  assert(!claim.known_fill(mismatch,f.snapshot.trades[0]));
  auto quiet=f.quote(7);
  quiet.ask_ticks=105;
  assert(next.try_route(quiet,111,out)==Status::NoSignal && out==Fact{});
  assert(next.try_cancel(88,991,out)==Status::CancelRequested);
  const Fact residual{0,Kind::Fill,late->plan,3,6,204,239,0,1,99};
  assert(next.try_report(scope,residual)==Status::ReportApplied);
  assert(next.try_report(scope,residual)==Status::Replay);
  assert(next.position_lots()==6 && next.reserved_lots()==6);
  assert(next.try_route(f.quote(8),112,out)==Status::RiskRejected && out==Fact{});
  // Live state has advanced and the one funded submission was consumed.
  const auto* historical=claim.account_cut(f.snapshot.account);
  assert(historical && historical->position.long_today==5 && historical->funds.available==44 &&
         historical->cash_only_order_limit==1 && !claim.receiver_permit());
}

void terminal_orders_only_release_after_independent_confirmation() {
  Fixture f;
  auto& last=f.snapshot.orders.front();
  last.status=State::Cancelled;
  last.working=0;
  f.requests.back().cancel_request_id=951;
  f.control.request_count=3;
  f.snapshot.position->frozen_margin=0;
  f.snapshot.funds=CounterFundsV1{127,77,50,0,0,0,5};
  auto next=f.session();
  CounterRecoveryV1 claim(f.control);
  assert(claim.restore(next,f.snapshot)==Recovery::Ready);
  assert(next.position_lots()==5 && next.reserved_lots()==0 && !next.protected_slots());
  const auto late=claim.known_fill(f.snapshot.account,f.snapshot.trades[0]);
  assert(late && next.try_report(scope,*late)==Status::Replay);
  assert(next.position_lots()==5 && next.reserved_lots()==0);

  Fixture rejected;
  rejected.snapshot.orders[0].status=State::Rejected;
  rejected.snapshot.orders[0].order_sys_id.clear();
  rejected.snapshot.orders[0].filled=rejected.snapshot.orders[0].working=0;
  rejected.snapshot.trades.erase(rejected.snapshot.trades.begin());
  rejected.control.trade_count=2;
  rejected.snapshot.position=CounterPositionV1{4,0,0,0,0,0,40,0};
  rejected.snapshot.funds=CounterFundsV1{128,88,40,0,0,0,4};
  auto other=rejected.session();
  CounterRecoveryV1 refused(rejected.control);
  assert(refused.restore(other,rejected.snapshot)==Recovery::Ready);
  assert(other.position_lots()==4 && other.reserved_lots()==0);
}

void external_identifiers_are_not_numbers_or_truncated_strings() {
  Fixture f;
  auto& trades=f.snapshot.trades;
  trades[0].trade_id="00000Abcd";
  trades[1].trade_id="00000Abcd123456789AZ";
  trades[2].trade_id="00000Abcd123456789AY";
  f.control.extended_trade_ids={{trades[0].trade_id,256},{trades[1].trade_id,512},
                                {trades[2].trade_id,768}};
  std::ranges::reverse(f.requests);
  std::ranges::reverse(f.snapshot.orders);
  auto next=f.session();
  CounterRecoveryV1 claim(f.control);
  assert(claim.restore(next,f.snapshot)==Recovery::Ready && next.position_lots()==5);
  constexpr std::array ids{256U,512U,768U};
  for (std::size_t i=0;i<3;++i) {
    auto mapped=claim.known_fill(f.snapshot.account,trades[i]);
    assert(mapped && mapped->execution_id==ids[i] && next.try_report(scope,*mapped)==Status::Replay);
  }
}

void decimal_trades_keep_short_and_explicit_ids_distinct() {
  Fixture f;
  auto& q=f.snapshot;
  f.control.trade_id_rule=CounterTradeIdRuleV1::Decimal9To16;
  q.trades[0].trade_id="9999999999999999";
  q.trades[2].trade_id="10000000000000000";
  f.control.extended_trade_ids={{q.trades[2].trade_id,256}};
  f.control.detail_request=15;
  q.detail_end=CounterQueryEndV1{15,91,true,0};
  q.open_lots={{q.trades[2].trade_id,3,99},{q.trades[0].trade_id,1,99},{"5",1,98}};
  q.trades.push_back(q.trades.front());
  auto owner=f.session();
  CounterRecoveryV1 claim(f.control);
  assert(claim.restore(owner,q)==Recovery::Ready);
  constexpr auto high=counter_decimal_trade_id_v1("9999999999999999");
  static_assert(high>INT64_MAX);
  constexpr std::array<std::uint64_t,4> ids{high,'5',256,high};
  for (std::size_t i=0;i<ids.size();++i) {
    const auto fact=claim.known_fill(q.account,q.trades[i]);
    assert(fact && fact->execution_id==ids[i]);
    assert(claim.replay_fill(owner,q.account,q.trades[i])==Status::Replay);
  }
  ++q.trades.back().lots;
  assert(claim.replay_fill(owner,q.account,q.trades.back())==Status::ReconcileRequired);
  assert(owner.position_lots()==5 && owner.reserved_lots()==3);
}

void verified_prefix_is_preserved_even_in_a_different_report_order() {
  for (bool decimal:{false,true}) for (std::size_t prefix:{0,1,3}) {
    const auto prepare=[&](Fixture& sample) {
      if (!decimal) return;
      sample.control.trade_id_rule=CounterTradeIdRuleV1::Decimal9To16;
      sample.snapshot.trades[1].trade_id="000000005";
    };
    char directory[]="/tmp/gt337-adapter-XXXXXX";
    assert(::mkdtemp(directory));
    const auto path=std::filesystem::path(directory)/"prefix";
    Fixture f;
    prepare(f);
    auto prior=f.session();
    SimulatedCounterV1 empty(scope,12,1,1);
    constexpr CounterQueryScopeV1 account{1,10,7,99,20241128,31,90,7,42};
    assert(empty.fence_and_close({0,0,1,0,account}));
    assert(prior.start_empty(empty,99)==Recovery::Ready);
    Fact first{};
    assert(prior.try_route(f.quote(1),105,first)==Status::HandedOff);
    const auto id=decimal ? counter_decimal_trade_id_v1("000000005") : '5';
    const Fact fill{0,Kind::Fill,first.plan,1,2,1720,id,0,1,98};
    assert(prior.try_report(scope,fill)==Status::ReportApplied);
    assert(prior.try_report(scope,{0,Kind::Accepted,first.plan,1,3,776})==Status::ReportApplied);
    std::thread writer([&] {
      MemorySidecarV1 log(path,scope,Mode::CreateNew);
      assert(log.healthy());
      for (std::size_t i=0;i<prefix;++i)
        assert(log.consume_one(prior)==MemorySidecarStepV1::Stored);
    });
    writer.join();
    auto next=f.session();
    f.control.minimum_local_delivery=prefix;
    CounterRecoveryV1 claim(f.control);
    {
      MemorySidecarV1 log(path,scope,Mode::RecoverExisting);
      Fixture shorter;
      prepare(shorter);
      shorter.control.minimum_local_delivery=prefix+1;
      CounterRecoveryV1 missing(shorter.control);
      auto held=shorter.session();
      assert(missing.restore(held,shorter.snapshot,&log)==Recovery::PrefixConflict);
      assert(!held.healthy());
      assert(claim.restore(next,f.snapshot,&log)==Recovery::Ready);
      assert(next.delivered()==prefix && next.position_lots()==5 && next.reserved_lots()==3);
      if (prefix==3) {
        assert(claim.known_fill(f.snapshot.account,f.snapshot.trades[1])==fill);
        assert(next.try_report(scope,fill)==Status::Replay);
        for (bool preserve_turnover:{false,true}) {
          Fixture mismatch;
          prepare(mismatch);
          auto& trades=mismatch.snapshot.trades;
          if (preserve_turnover) std::swap(trades[0].price_ticks,trades[1].price_ticks);
          else trades[1].price_ticks=97;
          CounterRecoveryV1 bad(mismatch.control);
          auto blocked=mismatch.session();
          assert(bad.restore(blocked,mismatch.snapshot,&log)==Recovery::PrefixConflict);
          assert(!blocked.healthy() && !blocked.position_lots() &&
                 !blocked.reserved_lots() && !blocked.pending());
        }
      }
    }
    std::thread drain([&] {
      MemorySidecarV1 log(path,scope,Mode::RecoverExisting);
      while (next.pending()) assert(log.consume_one(next)==MemorySidecarStepV1::Stored);
      assert(log.facts().size()==(prefix==3?7:6));
    });
    drain.join();
    Fixture restart;
    prepare(restart);
    auto again=restart.session();
    CounterRecoveryV1 restored(restart.control);
    {
      MemorySidecarV1 full(path,scope,Mode::RecoverExisting);
      // A fully synchronized log cannot certify the settlement cut, original
      // report coverage or the exclusive right to send.
      for (int missing=0; missing<4; ++missing) {
        Fixture other;
        prepare(other);
        other.control.minimum_local_delivery=full.facts().size();
        if (missing==0) other.control.unsettled_adjustments.reset();
        if (missing==1) other.control.missing_originals.reset();
        if (missing==2) other.control.old_sender_isolated=false;
        if (missing==3) other.snapshot.ends[0].complete=false;
        CounterSendFenceV1 sender(scope,42,CounterSendFenceV1::OriginalIssuer{});
        SimulatedCounterV1 venue(scope,12,64,512);
        CounterRecoveryV1 blocked(other.control,sender);
        auto fresh=other.session();
        assert(blocked.restore(fresh,other.snapshot,&full,&venue)==Recovery::Incomplete);
        assert(!blocked.receiver_permit() && !fresh.healthy() && venue.facts().empty());
      }
      assert(restored.restore(again,restart.snapshot,&full)==Recovery::Ready);
      assert(!again.pending() && again.position_lots()==5 && again.reserved_lots()==3);
      Fixture changed;
      prepare(changed);
      changed.control.minimum_local_delivery=full.facts().size();
      if (decimal) changed.snapshot.trades[1].trade_id="0000000005";
      else {
        changed.snapshot.trades[1].trade_id="000000005";
        changed.control.extended_trade_ids={{"000000005",'5'}};
      }
      auto unsafe=changed.session();
      CounterRecoveryV1 alias(changed.control);
      assert(alias.restore(unsafe,changed.snapshot,&full)!=Recovery::Ready);
    }
    std::filesystem::remove_all(directory);
  }
}

void verified_account_cut_is_historical_and_scoped() {
  Fixture f;
  auto owner=f.session();
  CounterRecoveryV1 claim(f.control);
  const auto account=f.snapshot.account;
  assert(!claim.account_cut(account));
  assert(claim.restore(owner,f.snapshot)==Recovery::Ready && !claim.receiver_permit());
  // Neither a later caller write nor a different account may relabel the cut.
  f.snapshot={};
  f.control.account={};
  ++f.control.cut;
  ++f.control.margin_per_lot;
  const auto* cut=claim.account_cut(account);
  assert(cut && cut->account==account && cut->cut==91 && cut->cash_only_order_limit==1);
  const auto& p=cut->position;
  assert(p.long_today==5 && !p.short_today && !p.long_prior && !p.short_prior &&
         !p.long_frozen && !p.short_frozen && p.used_margin==50 && p.frozen_margin==30);
  const auto& c=cut->funds;
  assert(c.balance==127 && c.available==44 && c.current_margin==50 && c.frozen_margin==30 &&
         !c.frozen_cash && c.frozen_commission==3 && c.commission==5);
  using A=CounterAccountV1;
  for (const auto key:{&A::broker,&A::investor,&A::unit,&A::exchange,&A::instrument,
                       &A::cash_account,&A::currency,&A::business}) {
    auto other=account;
    (other.*key)+=" ";
    assert(!claim.account_cut(other));
  }
  auto tomorrow=account;
  ++tomorrow.trading_day;
  assert(!claim.account_cut(tomorrow));
}

void insufficient_evidence_never_opens_admission() {
  const auto refuses=[](auto alter) {
    Fixture f;
    auto next=f.session();
    alter(f.control,f.requests,f.snapshot);
    CounterRecoveryV1 claim(f.control);
    assert(claim.restore(next,f.snapshot)!=Recovery::Ready);
    assert(!next.healthy() && !next.reserved_lots() && !next.position_lots() && !next.pending());
    Fact out{};
    assert(next.try_route(f.quote(5),109,out)!=Status::HandedOff && out==Fact{});
    assert(!claim.known_fill(f.snapshot.account,f.snapshot.trades[0]));
    assert(!claim.receiver_permit() && !claim.account_cut(f.snapshot.account));
  };
  using A=CounterAuthorityV1;
  using R=std::vector<CounterRequestV1>;
  using Q=CounterSnapshotV1;
  refuses([](A& a,R&,Q&){a.minimum_local_delivery=1;});
  refuses([](A& a,R&,Q&){a.parent_orders.reset();});
  refuses([](A& a,R&,Q&){a.parent_orders=1;});
  refuses([](A& a,R&,Q&){a.unsettled_adjustments=1;});
  refuses([](A& a,R&,Q&){a.missing_originals=1;});
  refuses([](A&,R&,Q& q){++q.login.session;});
  refuses([](A&,R&,Q& q){++q.login.trading_day;});
  refuses([](A& a,R&,Q& q){a.login.broker=q.login.broker="wrong";});
  refuses([](A& a,R&,Q& q){a.login.maximum_ref=q.login.maximum_ref="";});
  refuses([](A& a,R&,Q&){a.detail_request=15;});
  refuses([](A& a,R&,Q&){a.old_sender_isolated=false;});
  refuses([](A& a,R&,Q&){a.exclusive=false;});
  refuses([](A& a,R&,Q&){a.exclusive_epoch=a.retired_epoch;});
  refuses([](A& a,R&,Q&){a.opening.flat=false;});
  refuses([](A& a,R&,Q&){a.final_cut=false;});
  refuses([](A& a,R&,Q&){a.last_quote=2;});
  refuses([](A& a,R&,Q&){a.quote_barrier=0;});
  refuses([](A& a,R&,Q&){a.config_version=0;});
  refuses([](A& a,R&,Q&){++a.scope.book_id;});
  refuses([](A& a,R&,Q&){++a.strategy.intent_id_base;});
  refuses([](A& a,R&,Q&){a.strategy.lots=0;});
  refuses([](A& a,R&,Q&){++a.request_count;}); // Missing final cancel request.
  refuses([](A& a,R& r,Q&){++a.request_count;r.back().cancel_request_id=951;});
  refuses([](A&,R& r,Q&){r.pop_back();});
  refuses([](A&,R& r,Q&){r.back().plan_id=888;});
  refuses([](A&,R& r,Q&){r.back().client=r.front().client;});
  refuses([](A&,R&,Q& q){q.account.currency="JPY";});
  refuses([](A&,R&,Q& q){q.account.cash_account="investor";});
  // A matching query and grant cannot repurpose another settlement's opening.
  refuses([](A& a,R&,Q& q){a.account.cash_account=q.account.cash_account="different";});
  refuses([](A& a,R&,Q&){a.opening.account.currency="JPY";});
  refuses([](A& a,R&,Q&){--a.opening.account.trading_day;});
  refuses([](A& a,R&,Q&){a.opening.final=false;});
  refuses([](A& a,R&,Q&){a.opening.coverage.batch=18;});
  refuses([](A& a,R&,Q&){a.opening.coverage.closed_day=20241126;});
  refuses([](A& a,R&,Q&){a.required_settlement.batch=a.opening.coverage.batch=0;});
  refuses([](A& a,R&,Q&){
    a.required_settlement.closed_day=a.opening.coverage.closed_day=20240230;
  });
  refuses([](A& a,R&,Q&){
    a.required_settlement.closed_day=a.opening.coverage.closed_day=a.account.trading_day;
  });
  refuses([](A& a,R&,Q&){a.required_settlement.adjusted_through.reset();});
  refuses([](A& a,R&,Q&){a.opening.coverage.adjusted_through.reset();});
  refuses([](A& a,R&,Q&){a.required_settlement.adjusted_through=1;});
  refuses([](A& a,R&,Q&){a.opening.coverage.adjusted_through=1;});
  refuses([](A&,R&,Q& q){q.ends[0].complete=false;});
  refuses([](A&,R&,Q& q){q.ends[1].request_id=990;});
  refuses([](A&,R&,Q& q){++q.ends[2].cut;});
  refuses([](A&,R&,Q& q){q.ends[3].error=7;});
  refuses([](A&,R&,Q& q){q.orders.pop_back();});
  refuses([](A&,R&,Q& q){q.orders[0].confirmed=false;});
  refuses([](A&,R&,Q& q){q.orders[0].order_sys_id="7";});
  refuses([](A&,R&,Q& q){q.orders[0].day_limit_open_speculative=false;});
  refuses([](A&,R&,Q& q){q.orders[0].status=State::Filled;});
  refuses([](A&,R&,Q& q){q.orders[0].status=State::Rejected;});
  refuses([](A&,R&,Q& q){q.orders[0].status=State::Cancelled;});
  refuses([](A& a,R& r,Q&){
    // Fully filled after a cancel attempt: the query lacks the cancel outcome.
    ++a.request_count;
    r.front().cancel_request_id=951;
  });
  refuses([](A& a,R& r,Q& q){
    ++a.request_count;
    r.front().cancel_request_id=951;
    q.orders.back().status=State::Cancelled; // No residual after a full fill.
  });
  refuses([](A&,R&,Q& q){q.trades[0].order_sys_id="7";});
  refuses([](A&,R&,Q& q){q.trades[0].regular_open_speculative=false;});
  refuses([](A&,R&,Q& q){q.trades[0].trade_id="5";});
  refuses([](A&,R&,Q& q){q.trades[0].trade_id="00000Abcd";});
  refuses([](A&,R&,Q& q){q.trades[0].trade_id="000000005";});
  refuses([](A& a,R&,Q&){a.trade_id_rule=static_cast<CounterTradeIdRuleV1>(255);});
  refuses([](A& a,R&,Q& q){
    a.trade_id_rule=CounterTradeIdRuleV1::Decimal9To16;
    q.trades[0].trade_id="000000005";
    a.extended_trade_ids={{"000000005",256}};
  });
  for (auto key:{" 00000005","10000000000000000"})
    refuses([&](A& a,R&,Q& q){
      a.trade_id_rule=CounterTradeIdRuleV1::Decimal9To16;
      q.trades[0].trade_id=key;
    });
  refuses([](A& a,R&,Q& q){
    q.trades[0].trade_id="00000Abcd";
    a.extended_trade_ids={{"00000Abcd",'5'}};
  });
  refuses([](A&,R&,Q& q){q.trades.pop_back();});
  refuses([](A&,R&,Q& q){q.trades[0].price_ticks=101;});
  refuses([](A&,R&,Q& q){q.position.reset();});
  refuses([](A&,R&,Q& q){++q.position->long_today;++q.position->short_today;});
  using P=CounterPositionV1;
  for (const auto field:{&P::long_today,&P::short_today,&P::long_prior,&P::short_prior,
                         &P::long_frozen,&P::short_frozen,&P::used_margin,&P::frozen_margin})
    refuses([field](A&,R&,Q& q){++((*q.position).*field);});
  refuses([](A&,R&,Q& q){q.funds.reset();});
  refuses([](A&,R&,Q& q){q.funds->available-=33;}); // Already frozen.
  using F=CounterFundsV1;
  for (const auto field:{&F::balance,&F::available,&F::current_margin,&F::frozen_margin,
                         &F::frozen_cash,&F::frozen_commission,&F::commission})
    refuses([field](A&,R&,Q& q){++((*q.funds).*field);});
  refuses([](A& a,R&,Q&){a.margin_per_lot=UINT64_MAX;});
}

void an_unresolved_attempt_cannot_fall_back_to_an_empty_start() {
  Fixture f;
  ++f.control.request_count;
  f.requests[1].cancel_request_id=991;
  auto next=f.session();
  CounterRecoveryV1 pending(f.control);
  assert(pending.restore(next,f.snapshot)==Recovery::Incomplete);
  assert(!next.reserved_lots() && !next.position_lots());
  SimulatedCounterV1 empty(scope,12,1,1);
  constexpr CounterQueryScopeV1 account{1,10,7,99,20241128,31,90,7,42};
  assert(empty.fence_and_close({0,0,1,0,account}));
  assert(next.start_empty(empty,104)!=Recovery::Ready);
  char directory[]="/tmp/gt337-held-XXXXXX";
  assert(::mkdtemp(directory));
  {
    MemorySidecarV1 local(std::filesystem::path(directory)/"facts",scope,Mode::CreateNew);
    assert(local.healthy() && local.restore_owner(next,empty,104)!=Recovery::Ready);
  }
  std::filesystem::remove_all(directory);
  Fact out{};
  assert(next.try_route(f.quote(5),109,out)!=Status::HandedOff && out==Fact{});
}

void zero_cash_and_free_trading_require_explicit_terms() {
  for (int missing=0; missing<3; ++missing) {
    Fixture f;
    f.control.order_count=f.control.request_count=f.control.trade_count=0;
    f.requests.clear();
    f.snapshot.orders.clear();
    f.snapshot.trades.clear();
    f.snapshot.position=CounterPositionV1{};
    f.snapshot.funds=CounterFundsV1{};
    f.control.opening.balance=0;
    f.control.fee_per_lot=0;
    if (missing==1) f.control.opening.balance={};
    if (missing==2) f.control.fee_per_lot={};
    auto owner=f.session();
    CounterSendFenceV1 sender(scope,42,CounterSendFenceV1::OriginalIssuer{});
    SimulatedCounterV1 venue(scope,12,64,512);
    CounterRecoveryV1 claim(f.control,sender);
    const auto result=claim.restore(owner,f.snapshot,nullptr,&venue);
    Fact out{};
    if (missing) {
      assert(result==Recovery::Incomplete && !owner.healthy() && !claim.receiver_permit());
      assert(!claim.account_cut(f.snapshot.account));
    } else {
      assert(result==Recovery::Ready && claim.receiver_permit());
      assert(claim.account_cut(f.snapshot.account)->cash_only_order_limit==0);
      assert(owner.try_route(f.quote(5),109,out)==Status::RiskRejected);
      assert(owner.retire_gateway());
    }
    assert(out==Fact{} && venue.facts().empty() && !owner.pending());
  }
}

void empty_queries_cannot_reset_the_quote_or_skip_funds() {
  Fixture f;
  f.control.order_count=f.control.request_count=f.control.trade_count=0;
  f.snapshot.orders.clear();
  f.snapshot.trades.clear();
  f.snapshot.position=CounterPositionV1{};
  f.snapshot.funds=CounterFundsV1{43,43,0,0,0,0,0};
  f.control.opening.balance=43;
  auto next=f.session();
  f.requests.clear();
  CounterRecoveryV1 claim(f.control);
  assert(claim.restore(next,f.snapshot)==Recovery::Ready);
  assert(next.healthy() && next.position_lots()==0 && next.reserved_lots()==0);
  assert(claim.restore(next,f.snapshot)==Recovery::Unavailable && next.healthy());
  Fact out{};
  assert(next.try_route(f.quote(4),108,out)==Status::Unavailable && out==Fact{});
  assert(next.try_route(f.quote(5),109,out)==Status::RiskRejected && out==Fact{});
  assert(next.reserved_lots()==0 && !next.pending());
}

void a_recovered_account_must_match_the_pinned_currency_and_rules() {
  for (int change=0;change<5;++change) {
    Fixture f;
    if (change==0) f.reference.currency.code="JPY";
    if (change==1) f.reference.currency.minor_units=0;
    if (change==2) ++f.reference.currency.revision;
    if (change==3) ++f.reference.instrument.price_tick.coefficient;
    if (change==4) ++f.control.config_version;
    auto next=f.session();
    CounterRecoveryV1 claim(f.control);
    assert(next.healthy() && claim.restore(next,f.snapshot)==Recovery::ScopeMismatch);
    assert(!next.healthy());
  }
}

void detail_matches_each_open_trade_and_cost() {
  for (int change=0;change<=5;++change) {
    Fixture f;
    f.control.detail_request=15;
    f.snapshot.detail_end=CounterQueryEndV1{15,91,true,0};
    f.snapshot.open_lots={{"003",3,99},{" 5",1,99},{"5",1,98}};
    if (change==1) f.snapshot.open_lots[1].price_ticks=98;
    if (change==2) f.snapshot.open_lots[1].trade_id="5";
    if (change==3) f.snapshot.open_lots[0].lots=4;
    if (change==4) f.snapshot.detail_end->cut=90;
    if (change==5) f.snapshot.open_lots.pop_back();
    auto owner=f.session();
    CounterRecoveryV1 claim(f.control);
    assert((claim.restore(owner,f.snapshot)==Recovery::Ready)==(change==0));
  }
}

void mismatched_replays_block_new_risk_but_preserve_emergency_cancels() {
  Fixture f;
  auto next=f.session();
  CounterRecoveryV1 claim(f.control);
  assert(claim.restore(next,f.snapshot)==Recovery::Ready);
  auto trade=f.snapshot.trades.front();
  assert(claim.replay_fill(next,f.snapshot.account,trade)==Status::Replay);
  ++trade.lots;
  assert(claim.replay_fill(next,f.snapshot.account,trade)==Status::ReconcileRequired);
  Fact out{};
  assert(next.try_route(f.quote(5),109,out)==Status::ReconcileRequired && out==Fact{});
  assert(next.try_cancel(88,3341,out)==Status::CancelRequested);
  assert(next.position_lots()==5 && next.reserved_lots()==3);
}

enum class SealedConflict { LateFill,ReservedEvent,Zero,BeforeFirst,PastLast };

void sealed_cancellation_does_not_block_a_different_live_cancel(SealedConflict fault) {
  Fixture f;
  // The first order traded one lot, then cancelled three before the cut.
  f.snapshot.orders.back().status=State::Cancelled;
  f.snapshot.orders.back().filled=1;
  f.snapshot.trades.pop_back();
  f.control.trade_count=2;
  f.requests.front().cancel_request_id=951;
  f.control.request_count=3;
  f.snapshot.position=CounterPositionV1{2,0,0,0,0,0,20,30};
  f.snapshot.funds=CounterFundsV1{130,77,20,30,0,3,2};
  auto next=f.session();
  SimulatedCounterV1 venue(scope,12,64,512);
  CounterSendFenceV1 sender(scope,42,CounterSendFenceV1::OriginalIssuer{});
  CounterRecoveryV1 claim(f.control,sender);
  assert(claim.restore(next,f.snapshot,nullptr,&venue)==Recovery::Ready);
  const auto old=claim.known_fill(f.snapshot.account,f.snapshot.trades.back());
  assert(old && next.try_report(scope,*old)==Status::Replay);
  const auto count=venue.facts().size();
  const auto seq=venue.facts().back().source_sequence+1;
  Fact conflict{0,Kind::Fill,old->plan,1,seq,871,872,0,1,99};
  // A malformed report header cannot hide the contradiction with a sealed
  // cancellation. Report slots start at source sequence two.
  if (fault==SealedConflict::ReservedEvent) conflict.event_id=f.initial.event_id;
  if (fault==SealedConflict::Zero) conflict.source_sequence=0;
  if (fault==SealedConflict::BeforeFirst) conflict.source_sequence=1;
  if (fault==SealedConflict::PastLast)
    conflict.source_sequence=2+f.slots.size()*(f.strategy.lots+2);
  Fact cancel{},confirm{},late{};
  std::binary_semaphore ready{0},resume{0};
  std::thread receiver([&] {
    assert(venue.bind_receiver(claim.receiver_permit()));
    assert(venue.record(scope,*old));
    assert(!venue.record(scope,conflict));
    assert(venue.facts().size()==count && venue.position_lots()==2);
    ready.release();
    assert(resume.try_acquire_for(std::chrono::seconds(5)));
    Fact received{};
    assert(venue.try_receive(0,received)==Receive::Accepted && received==cancel);
    confirm={0,Kind::Cancelled,cancel.plan,3,seq,881,0,991,3};
    assert(venue.record(scope,confirm));
    // The live cancellation is still exposed to genuine late fills.
    late={0,Kind::Fill,cancel.plan,3,seq+1,882,883,0,1,99};
    assert(venue.record(scope,late));
  });
  assert(ready.try_acquire_for(std::chrono::seconds(5)));
  Fact out{};
  assert(next.try_route(f.quote(5),109,out)==Status::ReconcileRequired && out==Fact{});
  assert(next.first_anomaly()==conflict);
  assert(next.try_cancel(88,991,cancel)==Status::CancelRequested);
  resume.release();
  receiver.join();
  assert(next.try_report(scope,confirm)==Status::ReportApplied);
  assert(next.try_report(scope,late)==Status::ReportApplied);
  assert(next.position_lots()==3 && next.reserved_lots()==2);
  assert(next.try_route(f.quote(5),109,out)==Status::ReconcileRequired && out==Fact{});
  assert(next.first_anomaly()==conflict);
  assert(next.retire_gateway());
  constexpr CounterQueryScopeV1 account{1,10,7,99,20241128,31,90,7,42};
  constexpr std::array rows{CounterOrderQueryV1{902,buy,100,4,1,0,State::Cancelled},
                            CounterOrderQueryV1{904,buy,100,4,2,0,State::Cancelled}};
  assert(!venue.fence_and_close({2,count+3,seq+1,3,account},rows));
}

void non_reports_and_busy_delivery_do_not_isolate_the_recovered_account() {
  Fixture f;
  auto owner=f.session();
  SimulatedCounterV1 venue(scope,12,64,512);
  CounterSendFenceV1 sender(scope,42,CounterSendFenceV1::OriginalIssuer{});
  CounterRecoveryV1 claim(f.control,sender);
  assert(claim.restore(owner,f.snapshot,nullptr,&venue)==Recovery::Ready);
  const auto count=venue.facts().size();
  const auto seq=venue.facts().back().source_sequence+1;
  const auto submit=venue.orders().front().submit;
  const Fact bad{0,Kind::Fill,submit.plan,submit.quote_sequence,seq,f.initial.event_id,872,0,1,99};
  Fact cancel{},confirm{},fresh{};
  std::binary_semaphore bound{0},pending{0},confirmed{0},sent{0};
  std::thread receiver([&] {
    assert(venue.bind_receiver(claim.receiver_permit()));
    bound.release();
    assert(pending.try_acquire_for(std::chrono::seconds(5)));
    confirm={0,Kind::Cancelled,cancel.plan,3,seq,881,0,991,3};
    // Neither a bad header nor a real confirmation may overtake its request.
    assert(!venue.record(scope,bad) && !venue.record(scope,confirm));
    Fact received{};
    assert(venue.try_receive(0,received)==Receive::Accepted && received==cancel);
    auto other=scope;
    ++other.account_id;
    assert(!venue.record(other,bad));
    // These are exact command echoes, not reports from the external stream.
    assert(!submit.source_sequence && !cancel.source_sequence);
    assert(!venue.record(scope,submit) && !venue.record(scope,cancel));
    assert(venue.facts().size()==count+1 && venue.record(scope,confirm));
    confirmed.release();
    assert(sent.try_acquire_for(std::chrono::seconds(5)));
    assert(venue.try_receive(109,received)==Receive::Accepted && received==fresh);
  });
  assert(bound.try_acquire_for(std::chrono::seconds(5)));
  assert(!venue.record(scope,bad)); // Same account, wrong thread, empty queue.
  assert(owner.try_cancel(88,991,cancel)==Status::CancelRequested);
  pending.release();
  assert(confirmed.try_acquire_for(std::chrono::seconds(5)));
  assert(owner.try_report(scope,confirm)==Status::ReportApplied);
  assert(owner.try_route(f.quote(5),109,fresh)==Status::HandedOff && !owner.first_anomaly());
  sent.release();
  receiver.join();
  assert(owner.retire_gateway());
}

void sell_recovery_checks_price_and_short_bucket() {
  constexpr auto sell=contracts::Side::Sell;
  for (int bad=0;bad<3;++bad) {
    Fixture f;
    f.strategy.side=f.control.strategy.side=sell;
    for (auto& order:f.orders) order.side=sell;
    for (auto& order:f.snapshot.orders) order.side=sell;
    for (auto& trade:f.snapshot.trades) {
      trade.side=sell;
      trade.price_ticks=101;
    }
    if (bad!=1) f.snapshot.position=CounterPositionV1{0,5,0,0,0,0,50,30};
    if (bad==2) f.snapshot.trades[0].price_ticks=99;
    auto next=f.session();
    CounterRecoveryV1 claim(f.control);
    assert((claim.restore(next,f.snapshot)==Recovery::Ready)==!bad);
    if (!bad) assert(next.position_lots()==-5 && next.reserved_lots()==3);
  }
}

void consecutive_takeovers_do_not_reuse_a_send_epoch() {
  Fixture a,b;
  auto first=a.session(),second=b.session();
  SimulatedCounterV1 one(scope,12,64,512),two(scope,12,64,512);
  CounterSendFenceV1 sender(scope,42,CounterSendFenceV1::OriginalIssuer{});
  CounterRecoveryV1 claim(a.control,sender);
  assert(claim.restore(first,a.snapshot,nullptr,&one)==Recovery::Ready);
  const auto reject=[&](std::uint64_t previous,std::uint64_t grant) {
    Fixture replay;
    replay.control.retired_epoch=previous;
    replay.control.exclusive_epoch=grant;
    CounterRecoveryV1 duplicate(replay.control,sender);
    auto denied=replay.session();
    assert(duplicate.restore(denied,replay.snapshot,nullptr,&two)==Recovery::Claimed);
    assert(!denied.healthy() && !denied.pending() && !duplicate.receiver_permit());
    assert(two.facts().empty());
  };
  reject(43,44); // First sender is still live.
  assert(first.retire_gateway());
  reject(42,43); // New proof object with a previously consumed grant.
  reject(42,44); // A larger target does not fix an old predecessor.
  b.control.retired_epoch=43;
  b.control.exclusive_epoch=44;
  CounterRecoveryV1 successor(b.control,sender);
  assert(successor.restore(second,b.snapshot,nullptr,&two)==Recovery::Ready);
  assert(second.protected_scope()==scope && second.position_lots()==5);
  Fact sent{};
  assert(first.try_route(a.quote(5),109,sent)==Status::Unavailable && sent==Fact{});
  assert(second.try_route(b.quote(5),109,sent)==Status::HandedOff);
  std::thread receiver([&] {
    assert(!two.bind_receiver(claim.receiver_permit()));
    assert(two.bind_receiver(successor.receiver_permit()));
    Fact observed{};
    assert(two.try_receive(109,observed)==Receive::Accepted && observed==sent && two.try_receive(109,observed)==Receive::Empty);
  });
  receiver.join();
  assert(second.retire_gateway());
  Fixture missing;
  CounterRecoveryV1 projection(missing.control);
  auto blocked=missing.session();
  SimulatedCounterV1 unused(scope,12,64,512);
  assert(projection.restore(blocked,missing.snapshot,nullptr,&unused)==Recovery::ScopeMismatch);
  assert(!blocked.pending() && !blocked.healthy() && !projection.receiver_permit());
}

void advance(Fixture& f,bool newer=true) {
  f.control.retired_epoch=43;
  f.control.exclusive_epoch=44;
  if (newer) {
    ++f.control.cut;
    for (auto& end:f.snapshot.ends) ++end.cut;
  }
}

void deny_successor(Fixture& f,CounterSendFenceV1& sender) {
  auto cold=f.session();
  SimulatedCounterV1 venue(scope,12,64,512);
  CounterRecoveryV1 successor(f.control,sender);
  assert(successor.restore(cold,f.snapshot,nullptr,&venue)!=Recovery::Ready);
  assert(!cold.healthy() && !cold.pending() && !successor.receiver_permit());
  assert(venue.facts().empty() && !cold.position_lots() && !cold.reserved_lots());
}

void settlement_is_final_and_pinned_across_handoffs() {
  // Settlement has included adjustment 9 in the final opening (122+10).
  // Neither the first restore nor a second grant may apply it again.
  auto adjusted=[](Fixture& f) {
    f.control.required_settlement.adjusted_through=9;
    f.control.opening.coverage.adjusted_through=9;
    f.control.opening.balance=122+10;
  };
  Fixture f;
  adjusted(f);
  CounterSendFenceV1 sender(scope,42,CounterSendFenceV1::OriginalIssuer{});
  auto first=f.session();
  SimulatedCounterV1 one(scope,12,64,512);
  CounterRecoveryV1 claim(f.control,sender);
  assert(claim.restore(first,f.snapshot,nullptr,&one)==Recovery::Ready);
  const auto verify=[](const CounterAccountCutV1* cut) {
    assert(cut && cut->funds.balance==127 && cut->funds.available==44 &&
           cut->funds.commission==5 && cut->cash_only_order_limit==1);
  };
  verify(claim.account_cut(f.snapshot.account));
  assert(first.retire_gateway());
  for (int change=0;change<3;++change) {
    Fixture b;
    advance(b);
    adjusted(b);
    auto& a=b.control;
    if (change==0) a.required_settlement.batch=a.opening.coverage.batch=18;
    if (change==1) a.required_settlement.adjusted_through=a.opening.coverage.adjusted_through=8;
    if (change==2) a.required_settlement.adjusted_through=a.opening.coverage.adjusted_through=10;
    deny_successor(b,sender);
  }
  Fixture b;
  advance(b);
  adjusted(b);
  auto next=b.session();
  SimulatedCounterV1 two(scope,12,64,512);
  CounterRecoveryV1 successor(b.control,sender);
  assert(successor.restore(next,b.snapshot,nullptr,&two)==Recovery::Ready);
  verify(successor.account_cut(b.snapshot.account));
  assert(next.retire_gateway());
}

void cover_request(Fixture& f,bool cancel) {
  ++f.control.request_count;
  if (cancel) {
    f.requests.back().cancel_request_id=991;
    f.snapshot.orders.front().working=0;
    f.snapshot.orders.front().status=State::Cancelled;
    f.snapshot.position->frozen_margin=0;
    f.snapshot.funds=CounterFundsV1{127,77,50,0,0,0,5};
  } else {
    ++f.control.order_count;
    f.requests.push_back({{52,77,"010"},305,906,1,806,90,5,0});
    f.snapshot.orders.push_back({f.requests.back().client,"8",buy,100,4,0,4,
                                 State::Working,true,true});
    f.control.last_quote=5;
    f.control.quote_barrier=105;
    f.snapshot.position->frozen_margin=70;
    f.snapshot.funds=CounterFundsV1{127,0,50,70,0,7,5};
  }
}

void pending_requests_cannot_hide_independent_disputes() {
  enum class Case { Total,Proof,Settled,Pending,Duplicate,Consistent };
  for (bool cancel:{false,true}) for (auto issue:{Case::Total,Case::Proof,Case::Settled,
                                                 Case::Pending,Case::Duplicate,Case::Consistent}) {
    Fixture a,b;
    CounterSendFenceV1 sender(scope,42,CounterSendFenceV1::OriginalIssuer{});
    auto first=a.session();
    SimulatedCounterV1 one(scope,12,64,512);
    CounterRecoveryV1 claim(a.control,sender);
    assert(claim.restore(first,a.snapshot,nullptr,&one)==Recovery::Ready);
    const auto last=one.facts().back().source_sequence;
    Fact sent{};
    if (cancel) assert(first.try_cancel(88,991,sent)==Status::CancelRequested);
    else assert(first.try_route(a.quote(5),109,sent)==Status::HandedOff);
    std::thread receiver([&] {
      Fact out{};
      assert(one.bind_receiver(claim.receiver_permit()));
      assert(one.try_receive(109,out)==Receive::Accepted && out==sent);
    });
    receiver.join();
    assert(first.retire_gateway());
    constexpr CounterQueryScopeV1 account{1,10,7,99,20241128,31,90,7,42};
    CounterCoverageV1 cut{one.orders().size(),one.facts().size(),last,5,account};
    CounterAccountProofV1 proof{cut,cut,cut};
    if (issue==Case::Total || issue==Case::Proof) {
      if (issue==Case::Total) ++cut.position;
      else ++proof.position_cut.position;
      assert(!one.fence_and_close(cut,{},issue==Case::Proof ? &proof : nullptr));
    } else {
      std::vector<CounterOrderQueryV1> rows{{902,buy,100,4,4,0,State::Filled},
                                           {904,buy,100,4,1,3,State::Working}};
      if (cancel) rows.back()={904,buy,100,4,1,0,State::Cancelled};
      else rows.push_back({906,buy,100,4,0,4,State::Working});
      if (issue==Case::Settled) --rows.front().limit_price_ticks;
      if (issue==Case::Pending) ++rows.back().lots;
      if (issue==Case::Duplicate) rows.back()=rows.front();
      std::ranges::reverse(rows);
      assert(!one.fence_and_close(cut,rows));
    }
    assert(!one.claim_recovery());
    advance(b);
    cover_request(b,cancel);
    if (issue!=Case::Consistent) deny_successor(b,sender);
    else {
      auto next=b.session();
      SimulatedCounterV1 two(scope,12,64,512);
      CounterRecoveryV1 successor(b.control,sender);
      assert(successor.restore(next,b.snapshot,nullptr,&two)==Recovery::Ready);
    }
  }
}

void every_handoff_covers_the_previous_outbound_requests() {
  // No sidecar or report. The command may have reached the receiver, or
  // both endpoints may already have gone away with a pending delivery.
  for (int mode=0;mode<3;++mode) for (bool cancel:{false,true}) {
    CounterSendFenceV1 sender(scope,42,CounterSendFenceV1::OriginalIssuer{});
    {
      Fixture a;
      auto first=a.session();
      SimulatedCounterV1 one(scope,12,64,512);
      CounterRecoveryV1 claim(a.control,sender);
      assert(claim.restore(first,a.snapshot,nullptr,&one)==Recovery::Ready);
      Fact sent{};
      if (cancel) assert(first.try_cancel(88,991,sent)==Status::CancelRequested);
      else assert(first.try_route(a.quote(5),109,sent)==Status::HandedOff);
      if (mode!=2) {
        std::thread receiver([&] {
          Fact out{};
          assert(one.bind_receiver(claim.receiver_permit()));
          assert(one.try_receive(109,out)==Receive::Accepted && out==sent);
        });
        receiver.join();
      }
      if (mode==0) assert(first.retire_gateway());
      if (mode==2) assert(!first.retire_gateway());
    }
    for (bool newer:{false,true}) {
      Fixture stale;
      advance(stale,newer);
      deny_successor(stale,sender);
    }
    Fixture incomplete;
    advance(incomplete);
    if (cancel) {
      cover_request(incomplete,true);
      incomplete.requests.back().cancel_request_id=992;
    } else {
      incomplete.control.last_quote=5;
      incomplete.control.quote_barrier=105;
    }
    deny_successor(incomplete,sender);
    Fixture same_cut;
    advance(same_cut,false);
    cover_request(same_cut,cancel);
    deny_successor(same_cut,sender);

    Fixture b;
    advance(b);
    cover_request(b,cancel);
    auto next=b.session();
    SimulatedCounterV1 two(scope,12,64,512);
    CounterRecoveryV1 successor(b.control,sender);
    assert(successor.restore(next,b.snapshot,nullptr,&two)==Recovery::Ready);
    assert(next.position_lots()==5 && next.reserved_lots()==(cancel?0:7));
    Fact replay{};
    if (cancel) assert(next.try_cancel(88,991,replay)==Status::Replay);
    else assert(next.try_route(b.quote(5),109,replay)==Status::Unavailable);
    std::thread receiver([&] {
      assert(two.bind_receiver(successor.receiver_permit()));
      Fact out{};
      assert(two.try_receive(109,out)==Receive::Empty);
    });
    receiver.join();
  }
}

void a_silent_quote_also_advances_the_handoff_barrier() {
  Fixture f;
  auto owner=f.session();
  SimulatedCounterV1 one(scope,12,64,512);
  CounterSendFenceV1 sender(scope,42,CounterSendFenceV1::OriginalIssuer{});
  CounterRecoveryV1 claim(f.control,sender);
  assert(claim.restore(owner,f.snapshot,nullptr,&one)==Recovery::Ready);
  auto quiet=f.quote(5);
  quiet.ask_ticks=105;
  Fact out{};
  assert(owner.try_route(quiet,109,out)==Status::NoSignal && owner.retire_gateway());
  for (bool missing_time:{false,true}) {
    Fixture b;
    advance(b);
    if (missing_time) b.control.last_quote=5;
    else b.control.quote_barrier=105;
    deny_successor(b,sender);
  }
  for (bool cancel:{false,true}) {
    Fixture invented;
    advance(invented);
    cover_request(invented,cancel);
    invented.control.last_quote=5;
    invented.control.quote_barrier=105;
    deny_successor(invented,sender);
  }
}

void extra_lot(Fixture& f,char id='x') {
  ++f.control.trade_count;
  f.snapshot.orders.front().filled=2;
  f.snapshot.orders.front().working=2;
  f.snapshot.trades.push_back({" 7","007",std::string(1,id),buy,1,99,true});
  f.snapshot.position=CounterPositionV1{6,0,0,0,0,0,60,20};
  f.snapshot.funds=CounterFundsV1{126,44,60,20,0,2,6};
}

// Keep the retired owner and receiver alive through the next binding only.
// Slots measure provisioned capacity. Only the listed orders were queried.
void generation_peak(std::size_t count,bool measure) {
  std::vector<oms::Order> orders(count);
  std::vector<InMemoryExecutionSlotV1> slots(count);
  for (std::size_t i=0;i<count;++i) {
    orders[i]={1,902+i,1,10,7,99,8,buy};
    slots[i]={301+i,0,0,902+i,1,802+i,86+i};
  }
  CounterSendFenceV1 sender(scope,42,CounterSendFenceV1::OriginalIssuer{});
  std::unique_ptr<InMemoryExecutionV1> prior;
  std::unique_ptr<SimulatedCounterV1> prior_venue;
  MemoryReceiverPermitV1 stale;
  constexpr std::array funds{CounterFundsV1{215,132,50,30,0,3,5},
                             CounterFundsV1{214,88,60,60,0,6,6},
                             CounterFundsV1{214,44,60,100,0,10,6}};
  for (std::size_t i=0;i<3;++i) {
    Fixture f;
    auto& a=f.control;
    auto& q=f.snapshot;
    a.strategy.max_sequence=count+1;
    a.max_lots=20;
    a.opening.balance=220;
    a.retired_epoch+=i;
    a.exclusive_epoch+=i;
    a.cut+=i;
    for (auto& end:q.ends) end.cut=a.cut;
    if (i) extra_lot(f);
    // Independently issued identities for the preceding sends at quotes 5 and 6.
    for (std::size_t j=0;j<i;++j) {
      f.requests.push_back({{52,77,j?"011":"010"},305+j,906+j,1,806+j,90+j,5+j,0});
      q.orders.push_back({f.requests.back().client,j?"9":"8",buy,100,4,0,4,
                          State::Working,true,true});
    }
    a.request_count=a.order_count=2+i;
    a.last_quote+=i;
    a.quote_barrier+=i;
    q.position->frozen_margin=funds[i].frozen_margin;
    q.funds=funds[i];

    // Query data is already available. Include cold owner and gateway allocation.
    const auto elapsed_us=[start=std::chrono::steady_clock::now()] {
      return static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(
          std::chrono::steady_clock::now()-start).count());
    };
    auto owner=std::make_unique<InMemoryExecutionV1>(f.scope,a.max_lots,f.stream,31,
        f.initial,orders,slots,count*8,a.strategy,f.reference,MemoryProtectionV1{20241128,0,0,73});
    auto venue=std::make_unique<SimulatedCounterV1>(scope,a.max_lots,count,count*8);
    CounterRecoveryV1 claim(a,sender);
    assert(claim.restore(*owner,q,nullptr,venue.get())==Recovery::Ready);
    const auto restored_us=elapsed_us();
    const auto permit=claim.receiver_permit();
    assert(permit && venue->orders().size()==a.order_count);
    Fact sent{};
    const auto next=a.last_quote+1;
    if (prior) {
      assert(prior->try_route(f.quote(next),104+next,sent)==Status::Unavailable && sent==Fact{});
      assert(claim.replay_fill(*owner,a.account,q.trades.back())==Status::Replay);
      assert(owner->position_lots()==6 && owner->reserved_lots()==2+4*i);
      assert(prior_venue->position_lots()==6 && prior_venue->reserved_lots()==2+4*i);
    }
    assert(owner->try_route(f.quote(a.last_quote),104+a.last_quote,sent)==Status::Unavailable);
    const auto seq=venue->facts().back().source_sequence+1;
    assert(owner->try_route(f.quote(next),104+next,sent)==Status::HandedOff);
    assert(sent.quote_sequence==next && sent.plan.order_id==901+next);
    long long received_us{};
    std::binary_semaphore received{0},retired{0};
    std::thread receiver([&] {
      if (prior) assert(!venue->bind_receiver(stale));
      assert(venue->bind_receiver(permit));
      Fact item{};
      assert(venue->try_receive(104+next,item)==Receive::Accepted && item==sent && venue->try_receive(104+next,item)==Receive::Empty);
      received_us=elapsed_us();
      received.release();
      if (!i) {
        assert(retired.try_acquire_for(std::chrono::seconds(5)));
        const auto& order=venue->orders()[1].submit;
        const Fact late{0,Kind::Fill,order.plan,3,seq,880,'x',0,1,99};
        assert(venue->record(scope,late));
      }
    });
    assert(received.try_acquire_for(std::chrono::seconds(5)));
    assert(owner->retire_gateway());
    retired.release();
    receiver.join();
    if (measure) {
      // Lifetime process high-water mark, including allocator retention and test data.
      rusage usage{};
      assert(::getrusage(RUSAGE_SELF,&usage)==0);
      auto bytes=static_cast<unsigned long long>(usage.ru_maxrss);
#if defined(__linux__)
      bytes*=1024; // Linux reports KiB. macOS reports bytes.
#endif
      std::printf("generation=%zu live_pairs=%u slots_per_owner=%zu query_orders=%zu "
                  "query_trades=%zu setup_restore_us=%lld setup_to_receive_us=%lld "
                  "process_peak_rss_bytes=%llu\n",
                  i+1,prior?2u:1u,count,q.orders.size(),q.trades.size(),
                  restored_us,received_us,bytes);
    }
    prior=std::move(owner);
    prior_venue=std::move(venue);
    stale=permit;
  }
}

void verified_fills_survive_a_failed_endpoint_bind() {
  for (bool previous:{true,false}) {
    CounterSendFenceV1 sender(scope,previous ? 42 : 43,CounterSendFenceV1::OriginalIssuer{});
    Fixture a;
    auto first=a.session();
    SimulatedCounterV1 one(scope,12,64,512);
    CounterRecoveryV1 claim(a.control,sender);
    if (previous) {
      assert(claim.restore(first,a.snapshot,nullptr,&one)==Recovery::Ready);
      assert(first.retire_gateway());
    }
    {
      Fixture b;
      advance(b);
      extra_lot(b);
      b.control.last_quote=5;
      b.control.quote_barrier=105;
      auto next=b.session();
      SimulatedCounterV1 tiny(scope,12,1,1);
      CounterRecoveryV1 attempt(b.control,sender);
      assert(attempt.restore(next,b.snapshot,nullptr,&tiny)==Recovery::Unavailable);
      assert(!attempt.receiver_permit() && !next.healthy() && tiny.facts().empty());
      assert(!attempt.account_cut(b.snapshot.account));
    }
    // Losing the endpoint cannot turn six verified lots back into five.
    Fixture old;
    advance(old,false);
    deny_successor(old,sender);
    for (int variant=0;variant<6;++variant) {
      Fixture retry;
      advance(retry);
      retry.control.last_quote=5;
      retry.control.quote_barrier=105;
      if (variant!=0) extra_lot(retry,variant==1 ? 'y' : 'x');
      if (variant==2) --retry.snapshot.trades.back().price_ticks;
      if (variant==3) --retry.control.last_quote;
      if (variant==4) --retry.control.quote_barrier;
      if (variant==5) {
        ++retry.control.cut;
        for (auto& end:retry.snapshot.ends) ++end.cut;
        retry.snapshot.trades.back().trade_id="y";
      }
      deny_successor(retry,sender);
    }
    Fixture good;
    advance(good);
    extra_lot(good);
    good.control.last_quote=5;
    good.control.quote_barrier=105;
    auto next=good.session();
    SimulatedCounterV1 venue(scope,12,64,512);
    CounterRecoveryV1 retry(good.control,sender);
    assert(retry.restore(next,good.snapshot,nullptr,&venue)==Recovery::Ready);
    assert(next.position_lots()==6 && next.reserved_lots()==2);
    assert(next.retire_gateway());
  }
}

void replay_dispute_during_binding_stays_with_its_source_until_retry() {
  // Measure the last allocation in a successful bind. On the second pass
  // stop there after the comparison, while the old channel is still closed.
  std::size_t last{};
  for (bool fail:{false,true}) {
    Fixture f;
    auto first=f.session();
    SimulatedCounterV1 one(scope,12,64,512);
    CounterSendFenceV1 sender(scope,42,CounterSendFenceV1::OriginalIssuer{});
    CounterRecoveryV1 claim(f.control,sender);
    assert(claim.restore(first,f.snapshot,nullptr,&one)==Recovery::Ready);
    assert(first.retire_gateway());
    auto changed=f.snapshot.trades.front();
    ++changed.lots;
    AllocationPause pause;
    SimulatedCounterV1 two(scope,12,64,512);
    const auto competing=one.facts().front();
    std::thread binding([&] {
      Fixture b;
      advance(b);
      auto next=b.session();
      CounterRecoveryV1 successor(b.control,sender);
      RestoreAllocations allocations{0,0,last,&pause};
      probe=&allocations;
      const auto result=successor.restore(next,b.snapshot,nullptr,&two);
      probe=nullptr;
      if (!fail) {
        assert(result==Recovery::Ready && successor.receiver_permit());
        last=allocations.calls;
        assert(last);
      } else {
        assert(result==Recovery::Capacity && !successor.receiver_permit());
        assert(!next.healthy() && two.facts().empty());
      }
    });
    if (fail) {
      assert(pause.reached.try_acquire_for(std::chrono::seconds(5)));
      assert(!two.record(scope,competing));
      assert(claim.replay_fill(first,f.control.account,changed)==Status::Unavailable);
      pause.resume.release();
    }
    binding.join();
    if (!fail) continue;
    assert(two.record(scope,competing) && two.facts().size()==1);
    // Rollback reopens the retired channel. A retried conflict must survive
    // both a later exact duplicate and another application for the same term.
    assert(claim.replay_fill(first,f.control.account,changed)==Status::ReconcileRequired);
    assert(claim.replay_fill(first,f.control.account,f.snapshot.trades.front())==Status::Replay);
    Fixture retry;
    advance(retry);
    auto next=retry.session();
    SimulatedCounterV1 gateway(scope,12,64,512);
    CounterRecoveryV1 fresh(retry.control,sender);
    assert(fresh.restore(next,retry.snapshot,nullptr,&gateway)==Recovery::StateMismatch);
    assert(!fresh.receiver_permit() && !next.healthy() && gateway.facts().empty());
  }
}

void retain_late_fills_and_external_identity_until_handoff() {
  Fixture f;
  auto first=f.session();
  SimulatedCounterV1 one(scope,12,64,512);
  CounterSendFenceV1 sender(scope,42,CounterSendFenceV1::OriginalIssuer{});
  CounterRecoveryV1 claim(f.control,sender);
  assert(claim.restore(first,f.snapshot,nullptr,&one)==Recovery::Ready);
  const auto old=claim.known_fill(f.control.account,f.snapshot.trades.front());
  assert(old);
  const auto seq=one.facts().back().source_sequence+1;
  const Fact fill{0,Kind::Fill,old->plan,3,seq,880,'x',0,1,99};
  std::binary_semaphore bound{0},retired{0},reported{0},granted{0};
  std::thread receiver([&] {
    assert(one.bind_receiver(claim.receiver_permit()));
    bound.release();
    assert(retired.try_acquire_for(std::chrono::seconds(5)));
    assert(one.record(scope,fill));
    reported.release();
    assert(granted.try_acquire_for(std::chrono::seconds(5)));
    const Fact later{0,Kind::Fill,old->plan,3,seq+1,881,'y',0,1,99};
    assert(!one.record(scope,later));
  });
  assert(bound.try_acquire_for(std::chrono::seconds(5)));
  assert(first.retire_gateway());
  // A failed bind must leave the retired receiver able to report.
  Fixture failed;
  advance(failed);
  auto refused=failed.session();
  SimulatedCounterV1 tiny(scope,12,1,1);
  CounterRecoveryV1 attempt(failed.control,sender);
  assert(attempt.restore(refused,failed.snapshot,nullptr,&tiny)==Recovery::Unavailable);
  assert(!refused.pending() && !attempt.receiver_permit());
  retired.release();
  assert(reported.try_acquire_for(std::chrono::seconds(5)));
  Fixture missing;
  advance(missing);
  deny_successor(missing,sender);
  // A later report cannot rewrite the already validated cut. The new
  // snapshot must cover it at a strictly later cut, even after bind failure.
  Fixture same_cut;
  advance(same_cut);
  extra_lot(same_cut);
  deny_successor(same_cut,sender);
  const auto add_fill=[](Fixture& b) {
    advance(b);
    ++b.control.cut;
    for (auto& end:b.snapshot.ends) ++end.cut;
    extra_lot(b);
  };
  for (int i=0;i<6;++i) {
    Fixture b;
    add_fill(b);
    switch (i) {
      case 0: b.snapshot.trades.back().trade_id="y"; break;
      case 1: --b.snapshot.trades.back().price_ticks; break;
      case 2: b.requests.back().client.front=b.snapshot.orders.front().client.front=25; break;
      case 3:
        b.snapshot.orders.front().order_sys_id="X";
        b.snapshot.trades.front().order_sys_id=b.snapshot.trades.back().order_sys_id="X";
        break;
      case 4:
        b.control.opening.account.unit=b.control.account.unit=b.snapshot.account.unit="other";
        break;
      case 5: b.snapshot.trades[1].trade_id="005"; break;
    }
    deny_successor(b,sender);
  }
  Fixture b;
  add_fill(b);
  std::ranges::reverse(b.snapshot.trades);
  std::ranges::reverse(b.snapshot.orders);
  b.control.login.session=b.snapshot.login.session=78;
  auto next=b.session();
  SimulatedCounterV1 two(scope,12,64,512);
  CounterRecoveryV1 successor(b.control,sender);
  assert(successor.restore(next,b.snapshot,nullptr,&two)==Recovery::Ready);
  assert(next.position_lots()==6 && next.reserved_lots()==2);
  assert(successor.replay_fill(next,b.control.account,b.snapshot.trades.front())==Status::Replay);
  granted.release();
  receiver.join();
  assert(first.try_report(scope,fill)==Status::ReportApplied && first.position_lots()==6);
  // An already published fill can still drain, but the closed generation
  // can no longer acknowledge a new dispute on behalf of its successor.
  auto changed=f.snapshot.trades.front();
  assert(claim.replay_fill(first,f.control.account,changed)==Status::Replay);
  ++changed.lots;
  assert(claim.replay_fill(first,f.control.account,changed)==Status::Unavailable);
  assert(successor.replay_fill(next,b.control.account,changed)==Status::ReconcileRequired);
  Fact out{};
  assert(next.try_route(b.quote(5),109,out)==Status::ReconcileRequired && out==Fact{});
  assert(next.position_lots()==6 && next.reserved_lots()==2);
}

void settled_cancellation_and_extended_keys_survive_relogin() {
  CounterSendFenceV1 sender(scope,42,CounterSendFenceV1::OriginalIssuer{});
  const auto prepare=[](Fixture& f) {
    cover_request(f,true);
    f.snapshot.trades.front().trade_id="0123456789";
    f.control.extended_trade_ids={{"0123456789",256}};
  };
  {
    Fixture f;
    prepare(f);
    auto owner=f.session();
    SimulatedCounterV1 one(scope,12,64,512);
    CounterRecoveryV1 claim(f.control,sender);
    assert(claim.restore(owner,f.snapshot,nullptr,&one)==Recovery::Ready);
    assert(owner.retire_gateway());
  }
  Fixture alias;
  prepare(alias);
  advance(alias);
  alias.snapshot.trades.front().trade_id="1234567890";
  alias.control.extended_trade_ids={{"1234567890",256}};
  deny_successor(alias,sender);
  Fixture late;
  prepare(late);
  advance(late);
  ++late.control.trade_count;
  late.snapshot.trades.push_back({" 7","007","X",buy,1,99,true});
  late.snapshot.orders.front().filled=2;
  late.snapshot.position=CounterPositionV1{6,0,0,0,0,0,60,0};
  late.snapshot.funds=CounterFundsV1{126,66,60,0,0,0,6};
  deny_successor(late,sender);
}

void short_ids_cannot_hide_a_change_in_the_issued_trade_rule() {
  for (bool decimal:{false,true}) {
    Fixture a,b,c;
    (decimal ? a : b).control.trade_id_rule=CounterTradeIdRuleV1::Decimal9To16;
    CounterSendFenceV1 sender(scope,42,CounterSendFenceV1::OriginalIssuer{});
    auto first=a.session();
    SimulatedCounterV1 one(scope,12,64,512);
    CounterRecoveryV1 claim(a.control,sender);
    assert(claim.restore(first,a.snapshot,nullptr,&one)==Recovery::Ready);
    assert(first.retire_gateway());
    advance(b);
    deny_successor(b,sender);
    advance(c);
    c.control.trade_id_rule=a.control.trade_id_rule;
    auto next=c.session();
    SimulatedCounterV1 two(scope,12,64,512);
    CounterRecoveryV1 successor(c.control,sender);
    assert(successor.restore(next,c.snapshot,nullptr,&two)==Recovery::Ready);
    assert(next.retire_gateway());
  }
}

void previously_verified_local_evidence_cannot_disappear() {
  std::array<Fact,2> certified{};
  char directory[]="/tmp/gt337-handoff-XXXXXX";
  assert(::mkdtemp(directory));
  const auto path=std::filesystem::path(directory);
  {
    Fixture a;
    auto owner=a.session();
    CounterRecoveryV1 reconstruction(a.control);
    assert(reconstruction.restore(owner,a.snapshot)==Recovery::Ready);
    std::thread writer([&] {
      MemorySidecarV1 log(path/"original",scope,Mode::CreateNew);
      MemorySidecarV1 other(path/"substitute",scope,Mode::CreateNew);
      for (int i=0;i<2;++i) {
        assert(log.consume_one(owner)==MemorySidecarStepV1::Stored);
        auto row=log.facts().back();
        certified[i]=row;
        if (i==1) row.event_id=888;
        assert(other.append(row));
      }
    });
    writer.join();
  }
  // A private stream with no replacement gateway must not retain the
  // complete venue reservation to check the first two delivered records.
  {
    Fixture a;
    auto next=a.session();
    {
      SimulatedCounterV1 venue(scope,12,64,8192);
      MemorySidecarV1 original(path/"original",scope,Mode::RecoverExisting);
      MemorySidecarV1 log(path/"private",scope,Mode::CreateNew);
      for (const auto& fact:original.facts()) assert(log.append(fact));
      assert(log.facts().size()==2);
      for (auto fact:log.facts()) {
        fact.delivery_sequence=0;
        assert(venue.record(scope,fact));
      }
      const auto& order=venue.orders().front();
      const auto& plan=order.submit.plan;
      constexpr CounterQueryScopeV1 account{1,10,7,99,20241128,31,90,7,42};
      const std::array rows{CounterOrderQueryV1{plan.order_id,plan.side,plan.limit_price_ticks,
          plan.lots,order.filled,plan.lots-order.filled,State::Working}};
      assert(venue.fence_and_close({1,2,2,static_cast<std::int64_t>(order.filled),account},rows));
      assert(log.restore_owner(next,venue,104)==Recovery::Ready);
      retained_slots=venue.facts().data();
      assert(retained_slots);
      auto later=log.facts().back();
      ++later.delivery_sequence;
      ++later.source_sequence;
      later.event_id=901;
      ++later.execution_id;
      assert(log.append(later) && log.facts().size()==3);
    }
    assert(!retained_slots);
    std::thread bind([&] {
      MemorySidecarV1 writer(path/"original",scope,Mode::RecoverExisting);
      assert(writer.consume_one(next)==MemorySidecarStepV1::Empty);
    });
    bind.join();
  }
  // Neither the two confirmed records nor the temporary counter's complete
  // reservation (four events per order plus three fills) needs a second array.
  for (const auto count:{2u,11u}) {
    Fixture a;
    auto next=a.session();
    CounterSendFenceV1 guard(scope,42,CounterSendFenceV1::OriginalIssuer{});
    {
      SimulatedCounterV1 venue(scope,12,64,512);
      const auto slots=venue.facts().data();
      CounterRecoveryV1 attempt(a.control,guard);
      MemorySidecarV1 log(path/"original",scope,Mode::RecoverExisting);
      RestoreAllocations usage{};
      usage.watched_bytes=count*sizeof(Fact);
      probe=&usage;
      const auto result=attempt.restore(next,a.snapshot,&log,&venue);
      probe=nullptr;
      assert(result==Recovery::Ready && usage.calls && !usage.matches);
      assert(venue.facts().data()==slots && venue.facts().size()==6);
      assert(next.retire_gateway());
    }
    // The source is gone. Equal length and equal balances cannot excuse
    // substitution of a single report ID when the writer first joins.
    std::thread writer([&] {
      MemorySidecarV1 changed(path/"substitute",scope,Mode::RecoverExisting);
      assert(changed.healthy() && changed.consume_one(next)==MemorySidecarStepV1::Failed);
      assert(next.delivered()==2 && next.pending()==4 && next.sidecar_failed());
    });
    writer.join();
  }
  // Even the first failed bind has to remember an observed local prefix.
  CounterSendFenceV1 retry(scope,42,CounterSendFenceV1::OriginalIssuer{});
  for (int i=0;i<4;++i) {
    Fixture a;
    auto next=a.session();
    SimulatedCounterV1 venue(scope,12,i==0?1:64,512);
    CounterRecoveryV1 attempt(a.control,retry);
    MemorySidecarV1 log(path/(i==2?"substitute":"original"),scope,Mode::RecoverExisting);
    const auto result=attempt.restore(next,a.snapshot,i==1?nullptr:&log,&venue);
    assert(result==(i==0 ? Recovery::Unavailable :
                    i==3 ? Recovery::Ready : Recovery::PrefixConflict));
    assert(bool(attempt.receiver_permit())==(i==3));
    if (i==3) assert(next.retire_gateway());
  }
  CounterSendFenceV1 sender(scope,42,CounterSendFenceV1::OriginalIssuer{});
  {
    Fixture a;
    a.control.minimum_local_delivery=2;
    a.control.confirmed_delivery.emplace(CounterAuthorityV1::DeliveryArchive{
        scope,a.control.account,42,2,certified});
    auto first=a.session();
    SimulatedCounterV1 one(scope,12,64,512);
    CounterRecoveryV1 claim(a.control,sender);
    MemorySidecarV1 log(path/"original",scope,Mode::RecoverExisting);
    assert(claim.restore(first,a.snapshot,&log,&one)==Recovery::Ready);
    assert(first.retire_gateway());
  }
  Fixture missing;
  advance(missing);
  deny_successor(missing,sender);
  for (bool changed:{true,false}) {
    Fixture b;
    advance(b);
    auto second=b.session();
    SimulatedCounterV1 two(scope,12,64,512);
    CounterRecoveryV1 successor(b.control,sender);
    MemorySidecarV1 log(path/(changed?"substitute":"original"),scope,Mode::RecoverExisting);
    const auto result=successor.restore(second,b.snapshot,&log,&two);
    assert(result==(changed?Recovery::PrefixConflict:Recovery::Ready));
    assert(bool(successor.receiver_permit())==!changed);
  }
  std::filesystem::remove_all(path);
}

// A retained archive can outlive the trading machine. It is a source
// of exact original records, never local queue credit or send permission.
void independent_archive(const std::filesystem::path& path) {
  using Step=MemorySidecarStepV1;
  MemorySidecarV1 peer(path/"original",scope,Mode::RecoverExisting);
  const auto rows=peer.facts();
  assert(rows.size()==7 && rows.back().event_id==880);
  using Archive=CounterAuthorityV1::DeliveryArchive;
  // Observing seven local rows pins their identity. It cannot upgrade
  // the six independently confirmed rows to seven on a later request.
  for (const bool failed:{false,true}) {
    CounterSendFenceV1 sender(scope,43,CounterSendFenceV1::OriginalIssuer{});
    for (int n=0;n<3;++n) {
      Fixture f;
      advance(f);
      extra_lot(f);
      auto& a=f.control;
      a.retired_epoch=failed || n==0 ? 43 : 44;
      a.exclusive_epoch=a.retired_epoch+1;
      a.minimum_local_delivery=n==1 ? 7 : 6;
      if (n==0) a.confirmed_delivery.emplace(Archive{scope,a.account,43,6,rows.first(6)});
      CounterRecoveryV1 claim(a,sender);
      auto owner=f.session();
      SimulatedCounterV1 venue(scope,12,failed && !n ? 1 : 64,512);
      MemorySidecarV1 local(path/"changed",scope,Mode::RecoverExisting);
      const auto result=claim.restore(owner,f.snapshot,&local,&venue);
      if (n==1) assert(result==Recovery::PrefixConflict && !claim.receiver_permit());
      else if (!n && failed) assert(result==Recovery::Unavailable && !claim.receiver_permit());
      else assert(result==Recovery::Ready && owner.retire_gateway());
    }
  }
  enum Case { CountOnly,Changed,Self,Short,WrongScope,WrongAccount,WrongEpoch,MissingLocal,
              FewerCertified,Conflict,Fresh,Partial,Longer,DifferentOriginal,MissingOriginal };
  for (auto test:{CountOnly,Changed,Self,Short,WrongScope,WrongAccount,WrongEpoch,MissingLocal,
                  FewerCertified,Conflict,Fresh,Partial,Longer,DifferentOriginal,MissingOriginal}) {
    Fixture f;
    advance(f);
    extra_lot(f);
    auto& a=f.control;
    const bool disk=test==CountOnly || test==Changed || test==Self || test==Partial ||
                    test==FewerCertified || test==Longer;
    const auto file=path/(test==Partial ? "short" : test==Longer ? "rebuilt" : "changed");
    const auto delivered=!disk ? 0U : test==Partial ? 6U : 7U;
    if (disk) a.minimum_local_delivery=delivered;
    if (test==MissingLocal) a.minimum_local_delivery=1;
    auto& proof=a.confirmed_delivery.emplace(Archive{scope,a.account,43,7,rows});
    if (test==CountOnly) a.confirmed_delivery.reset();
    if (test==Short) proof.facts=rows.first(6);
    if (test==WrongScope) ++proof.scope.feed_epoch;
    if (test==WrongAccount) proof.account.cash_account+="x";
    if (test==WrongEpoch) --proof.retired_epoch;
    if (test==FewerCertified || test==Longer) {
      proof.through=6;
      proof.facts=rows.first(6);
      if (test==Longer) a.minimum_local_delivery=6;
    }
    if (test==Conflict) f.snapshot.trades.back().price_ticks=98;
    // A replacement issuer with no local disk must pin the actual ordered
    // originals, including the last confirmed item.
    CounterControllerCutV1 receipt{scope,a.account,43,a.cut,a.last_quote,a.quote_barrier,
        a.receiver_barrier_ns,a.issued_strategy_binding,a.issued_parent_binding,
        std::vector<MemoryRouteFactV1>{rows.begin(),rows.end()},{}};
    if (test==Longer || test==FewerCertified) receipt.confirmed->pop_back();
    if (test==DifferentOriginal) ++receipt.confirmed->back().event_id;
    if (test==MissingOriginal) a.confirmed_delivery.reset();
    CounterSendFenceV1 fresh(scope,43,CounterSendFenceV1::RebuiltIssuer{std::move(receipt)});
    CounterRecoveryV1 claim(a,fresh);
    auto owner=f.session();
    SimulatedCounterV1 venue(scope,12,64,512);
    std::optional<MemorySidecarV1> local;
    if (disk) local.emplace(file,scope,Mode::RecoverExisting);
    if (test==Self) proof.facts=local->facts();
    const auto result=claim.restore(owner,f.snapshot,local ? &*local : nullptr,&venue);
    local.reset();
    if (test!=Fresh && test!=Partial && test!=Longer) {
      assert(result==Recovery::PrefixConflict && !claim.receiver_permit() && !owner.healthy());
      assert(venue.facts().empty() && !owner.pending() && !claim.account_cut(a.account));
      continue;
    }
    assert(result==Recovery::Ready && claim.receiver_permit());
    assert(owner.delivered()==delivered && owner.pending()==7-delivered && !owner.queued());
    assert(venue.facts().size()==7 && venue.facts().back().event_id==880);
    assert(owner.position_lots()==6 && owner.reserved_lots()==2);
    assert(claim.replay_fill(owner,a.account,f.snapshot.trades.back())==Status::Replay);
    assert(owner.retire_gateway());
    if (test==Longer) continue;
    // Before the new writer starts, a second takeover must already
    // require all seven independently confirmed rows, even on a fresh disk.
    Fixture missing;
    advance(missing);
    extra_lot(missing);
    missing.control.retired_epoch=44;
    missing.control.exclusive_epoch=45;
    auto other=missing.session();
    CounterRecoveryV1 next(missing.control,fresh);
    SimulatedCounterV1 spare(scope,12,64,512);
    assert(next.restore(other,missing.snapshot,nullptr,&spare)==Recovery::PrefixConflict);
    assert(!next.receiver_permit() && !other.healthy());
    const auto output=test==Fresh ? path/"rebuilt" : file;
    std::thread writer([&] {
      MemorySidecarV1 log(output,scope,test==Fresh ? Mode::CreateNew : Mode::RecoverExisting);
      assert(log.consume_batch(owner,7)==Step::Stored);
    });
    writer.join();
    MemorySidecarV1 checked(output,scope,Mode::RecoverExisting);
    assert(owner.delivered()==7 && !owner.pending() && std::ranges::equal(rows,checked.facts()));
  }
}

// A writer may first join after cold startup, or extend an existing prefix.
// Independent queries can recover the same economics with a different report
// order. The same issuer must also preserve the exact acknowledged delivery.
void live_acks_survive_a_second_takeover(bool partial,bool failed_before_ack) {
  using Step=MemorySidecarStepV1;
  char directory[]="/tmp/gt337-live-acks-XXXXXX";
  assert(::mkdtemp(directory));
  const auto path=std::filesystem::path(directory);
  CounterSendFenceV1 sender(scope,42,CounterSendFenceV1::OriginalIssuer{});
  const auto attempt=[&](const char* file,Recovery expected) {
    Fixture b;
    advance(b);
    extra_lot(b);
    auto next=b.session();
    SimulatedCounterV1 venue(scope,12,expected==Recovery::Unavailable?1:64,512);
    CounterRecoveryV1 claim(b.control,sender);
    if (file) {
      MemorySidecarV1 log(path/file,scope,Mode::RecoverExisting);
      assert(log.healthy());
      assert(claim.restore(next,b.snapshot,&log,&venue)==expected);
    } else assert(claim.restore(next,b.snapshot,nullptr,&venue)==expected);
    if (expected!=Recovery::Ready) {
      assert(!claim.receiver_permit() && !next.healthy() && venue.facts().empty());
      assert(!next.pending() && !claim.account_cut(b.snapshot.account));
    } else {
      assert(claim.receiver_permit() && next.delivered()==7 && !next.pending());
      assert(next.position_lots()==6 && next.reserved_lots()==2);
      assert(claim.replay_fill(next,b.control.account,b.snapshot.trades.back())==Status::Replay);
      assert(next.retire_gateway());
    }
  };
  if (partial) {
    Fixture seed;
    auto owner=seed.session();
    CounterRecoveryV1 query(seed.control);
    assert(query.restore(owner,seed.snapshot)==Recovery::Ready);
    std::thread writer([&] {
      MemorySidecarV1 log(path/"original",scope,Mode::CreateNew);
      assert(log.consume_one(owner)==Step::Stored);
    });
    writer.join();
  }
  {
    Fixture a;
    auto first=a.session();
    SimulatedCounterV1 venue(scope,12,64,512);
    CounterRecoveryV1 claim(a.control,sender);
    if (partial) {
      MemorySidecarV1 log(path/"original",scope,Mode::RecoverExisting);
      assert(claim.restore(first,a.snapshot,&log,&venue)==Recovery::Ready);
    } else assert(claim.restore(first,a.snapshot,nullptr,&venue)==Recovery::Ready);
    assert(first.delivered()==(partial?1u:0u) && venue.facts().size()==6);
    const Fact fill{0,Kind::Fill,venue.orders().back().submit.plan,3,6,880,'x',0,1,99};
    std::thread receiver([&] {
      assert(venue.bind_receiver(claim.receiver_permit()) && venue.record(scope,fill));
    });
    receiver.join();
    assert(first.try_report(scope,fill)==Status::ReportApplied);
    if (failed_before_ack) {
      // A failed bind leaves the retired writer responsible for its stream.
      assert(first.retire_gateway());
      attempt(partial?"original":nullptr,Recovery::Unavailable);
    }
    std::thread writer([&] {
      MemorySidecarV1 log(path/"original",scope,partial?Mode::RecoverExisting:Mode::CreateNew);
      assert(log.consume_batch(first,7)==Step::Stored);
      assert(first.delivered()==7 && !first.pending());
      MemorySidecarV1 shorter(path/"short",scope,Mode::CreateNew);
      MemorySidecarV1 changed(path/"changed",scope,Mode::CreateNew);
      for (auto row:log.facts()) {
        if (row.delivery_sequence<7) assert(shorter.append(row));
        else {
          assert(row.event_id==880 && row.execution_id=='x');
          row.event_id=881;
        }
        assert(changed.append(row));
      }
      assert(shorter.facts().size()==6 && changed.facts().size()==7);
    });
    writer.join();
    if (!failed_before_ack) assert(first.retire_gateway());
  }
  // The old owner, gateway and writer have all gone away. The authority
  // provides no additional minimum, even on a retry after a failed bind.
  for (bool retry:{false,true}) {
    if (retry) attempt("original",Recovery::Unavailable);
    attempt(nullptr,Recovery::PrefixConflict);
    attempt("short",Recovery::PrefixConflict);
    attempt("changed",Recovery::PrefixConflict);
  }
  attempt("original",Recovery::Ready);
  if (!partial && !failed_before_ack) independent_archive(path);
  std::filesystem::remove_all(path);
}

// The storage thread can still be in the first data sync when a retired
// sender is replaced. Its queue stays drainable after the handoff.
void takeover_does_not_wait_for_unconfirmed_storage() {
  char directory[]="/tmp/gt337-stalled-handoff-XXXXXX";
  assert(::mkdtemp(directory));
  const auto path=std::filesystem::path(directory)/"facts";
  CounterSendFenceV1 sender(scope,42,CounterSendFenceV1::OriginalIssuer{});
  Fixture a,b;
  auto first=a.session();
  SimulatedCounterV1 one(scope,12,64,512);
  CounterRecoveryV1 claim(a.control,sender);
  assert(claim.restore(first,a.snapshot,nullptr,&one)==Recovery::Ready);
  struct Stall {
    std::binary_semaphore reached{0},resume{0};
    static int sync(void* p,int fd) noexcept {
      auto& s=*static_cast<Stall*>(p);
      s.reached.release();
      assert(s.resume.try_acquire_for(std::chrono::seconds(10)));
      return ::fsync(fd);
    }
  } stall;
  std::thread writer([&] {
    MemorySidecarV1 log(path,scope,Mode::CreateNew,{&stall,nullptr,Stall::sync});
    assert(log.consume_batch(first,6)==MemorySidecarStepV1::Stored);
    assert(log.facts().size()==6);
  });
  assert(stall.reached.try_acquire_for(std::chrono::seconds(10)));
  assert(!first.delivered() && first.pending()==6 && first.retire_gateway());
  advance(b);
  auto next=b.session();
  SimulatedCounterV1 two(scope,12,64,512);
  CounterRecoveryV1 successor(b.control,sender);
  assert(successor.restore(next,b.snapshot,nullptr,&two)==Recovery::Ready);
  Fact sent{};
  assert(next.try_route(b.quote(5),109,sent)==Status::HandedOff);
  std::thread receiver([&] {
    Fact got{};
    assert(two.bind_receiver(successor.receiver_permit()));
    assert(two.try_receive(109,got)==Receive::Accepted && got==sent);
    assert(two.try_receive(109,got)==Receive::Empty);
  });
  receiver.join();
  assert(!first.delivered() && !next.delivered() && next.pending()==7);
  stall.resume.release();
  writer.join();
  assert(first.delivered()==6 && !first.pending());
  assert(!next.delivered() && next.pending()==7 && next.retire_gateway());

  // A late acknowledgement belongs to the retired generation alone.
  Fixture c;
  advance(c);
  ++c.control.retired_epoch;
  ++c.control.exclusive_epoch;
  ++c.control.cut;
  for (auto& end:c.snapshot.ends) ++end.cut;
  cover_request(c,false);
  auto last=c.session();
  SimulatedCounterV1 three(scope,12,64,512);
  CounterRecoveryV1 third(c.control,sender);
  assert(third.restore(last,c.snapshot,nullptr,&three)==Recovery::Ready);
  assert(last.position_lots()==5 && last.reserved_lots()==7 && last.retire_gateway());
  std::filesystem::remove_all(directory);
}

// One or both live commands reached storage while the receiver was idle.
// Neither the gateway's six recovered rows nor the order of its plan slots
// identifies the relative positions of these two confirmed commands.
void pending_commands_keep_their_delivery_order(bool cancel_first,std::size_t received,
                                               std::size_t confirmed) {
  char directory[]="/tmp/gt337-pending-acks-XXXXXX";
  assert(::mkdtemp(directory));
  const auto path=std::filesystem::path(directory);
  CounterSendFenceV1 sender(scope,42,CounterSendFenceV1::OriginalIssuer{});
  Fact sent{},cancel{};
  {
    Fixture a;
    auto first=a.session();
    SimulatedCounterV1 venue(scope,12,64,512);
    CounterRecoveryV1 claim(a.control,sender);
    assert(claim.restore(first,a.snapshot,nullptr,&venue)==Recovery::Ready);
    if (cancel_first) assert(first.try_cancel(88,991,cancel)==Status::CancelRequested);
    assert(first.try_route(a.quote(5),109,sent)==Status::HandedOff);
    if (!cancel_first) assert(first.try_cancel(88,991,cancel)==Status::CancelRequested);
    std::thread writer([&] {
      MemorySidecarV1 log(path/"original",scope,Mode::CreateNew);
      assert(log.consume_batch(first,confirmed)==MemorySidecarStepV1::Stored);
    });
    writer.join();
    assert(first.delivered()==confirmed && first.pending()==8-confirmed && venue.facts().size()==6);
    if (received) {
      std::thread receiver([&] {
        assert(venue.bind_receiver(claim.receiver_permit()));
        for (std::size_t i=0;i<received;++i) {
          Fact got{};
          assert(venue.try_receive(109,got)==SimulatedCounterV1::Receive::Accepted);
          assert(got==((i==0)==cancel_first ? cancel : sent));
        }
      });
      receiver.join();
    }
    assert(first.retire_gateway()==(received==2));
  }
  MemorySidecarV1 original(path/"original",scope,Mode::RecoverExisting);
  const auto facts=original.facts();
  assert(facts.size()==confirmed && (facts[6].kind==Kind::CancelRequest)==cancel_first);
  const auto attempt=[&](MemorySidecarV1& file,Recovery expected) {
    Fixture b;
    advance(b);
    cover_request(b,true);
    cover_request(b,false);
    b.snapshot.position->frozen_margin=40;
    b.snapshot.funds=CounterFundsV1{127,33,50,40,0,4,5};
    auto next=b.session();
    SimulatedCounterV1 venue(scope,12,64,512);
    CounterRecoveryV1 claim(b.control,sender);
    assert(claim.restore(next,b.snapshot,&file,&venue)==expected);
    if (expected==Recovery::Ready) {
      assert(claim.receiver_permit() && next.delivered()==confirmed && next.pending()==10-confirmed);
      assert(next.position_lots()==5 && next.reserved_lots()==4 && next.retire_gateway());
    } else assert(!claim.receiver_permit() && !next.healthy() && venue.facts().empty());
  };
  MemorySidecarV1 shorter(path/"short",scope,Mode::CreateNew);
  MemorySidecarV1 swapped(path/"swapped",scope,Mode::CreateNew);
  for (const auto& fact:facts.first(6)) assert(shorter.append(fact) && swapped.append(fact));
  attempt(shorter,Recovery::PrefixConflict);
  auto seventh=cancel_first ? sent : cancel;
  seventh.delivery_sequence=7;
  assert(swapped.append(seventh));
  if (confirmed==8) {
    assert(shorter.append(facts[6]));
    attempt(shorter,Recovery::PrefixConflict);
    auto eighth=facts[6];
    eighth.delivery_sequence=8;
    assert(swapped.append(eighth));
  }
  attempt(swapped,Recovery::PrefixConflict);
  attempt(original,Recovery::Ready);
  std::filesystem::remove_all(path);
}

void private_terms_cannot_override_query_authority() {
  Fixture f;
  CounterSendFenceV1 sender(scope,42,CounterSendFenceV1::OriginalIssuer{});
  SimulatedCounterV1 wrong(scope,12,64,512,CounterFundingV1{1,100,2});
  auto owner=f.session();
  CounterRecoveryV1 claim(f.control,sender);
  assert(claim.restore(owner,f.snapshot,nullptr,&wrong)==Recovery::ScopeMismatch);
  assert(!owner.healthy() && !claim.receiver_permit() && wrong.facts().empty());

  Fixture retry,changed;
  auto next=retry.session();
  SimulatedCounterV1 clean(scope,12,64,512);
  CounterRecoveryV1 valid(retry.control,sender);
  assert(valid.restore(next,retry.snapshot,nullptr,&clean)==Recovery::Ready);
  assert(next.retire_gateway());
  advance(changed);
  ++changed.requests.back().quote_sequence;
  deny_successor(changed,sender);
}

void inconsistent_account_evidence_cannot_be_reset_by_a_new_epoch() {
  for (int scenario=0;scenario<6;++scenario) {
    Fixture f,b;
    if (!scenario) {
      for (auto* a:{&f,&b}) {
        a->requests.clear();
        a->control.order_count=a->control.request_count=a->control.trade_count=0;
        a->snapshot.orders.clear();
        a->snapshot.trades.clear();
        a->snapshot.position=CounterPositionV1{};
        a->snapshot.funds=CounterFundsV1{132,132,0,0,0,0,0};
      }
    }
    CounterSendFenceV1 sender(scope,42,CounterSendFenceV1::OriginalIssuer{});
    auto owner=f.session();
    SimulatedCounterV1 one(scope,12,64,512);
    CounterRecoveryV1 claim(f.control,sender);
    assert(claim.restore(owner,f.snapshot,nullptr,&one)==Recovery::Ready);
    if (!scenario) {
      const ems::RoutePlanV1 plan{86,100,1,10,902,1,802,7,99,4,1,buy,100,31};
      std::thread receiver([&] {
        assert(one.bind_receiver(claim.receiver_permit()));
        assert(!one.record(scope,{0,Kind::Fill,plan,1,2,770,771,0,1,99}));
      });
      receiver.join();
      Fact out{};
      assert(owner.try_route(f.quote(5),109,out)==Status::ReconcileRequired && !out.event_id);
    } else if (scenario==1) {
      auto trade=f.snapshot.trades.front();
      ++trade.lots;
      assert(claim.replay_fill(owner,f.control.account,trade)==Status::ReconcileRequired);
    }
    assert(owner.retire_gateway());
    if (scenario>=2) {
      constexpr CounterQueryScopeV1 account{1,10,7,99,20241128,31,90,7,42};
      constexpr std::array rows{CounterOrderQueryV1{902,buy,100,4,4,0,State::Filled},
                                CounterOrderQueryV1{904,buy,100,4,1,3,State::Working}};
      const auto facts=one.facts();
      const CounterCoverageV1 cut{2,facts.size()+(scenario==2),facts.back().source_sequence,
                                  scenario==3 ? 6 : 5,account};
      if (scenario<4) assert(!one.fence_and_close(cut,rows));
      else {
        CounterAccountProofV1 proof{cut,cut,cut};
        if (scenario==4) ++proof.funds_cut.facts;
        if (scenario==5) ++proof.position_cut.position;
        assert(!one.fence_and_close(cut,rows,&proof));
      }
      assert(!one.claim_recovery());
    }
    advance(b);
    deny_successor(b,sender);
  }
}

// The same complete trade set can follow a rejected cancellation or a
// successful cancellation with late fills. A full order is not a cancel ACK.
void fully_filled_after_cancel(Fixture& f) {
  f.requests.back().cancel_request_id=991;
  ++f.control.request_count;
  auto& row=f.snapshot.orders.front();
  row.filled=4;
  row.working=0;
  row.status=State::Filled;
  f.snapshot.trades.push_back({row.order_sys_id,"007","x",buy,3,99,true});
  ++f.control.trade_count;
  f.snapshot.position=CounterPositionV1{8,0,0,0,0,0,80,0};
  f.snapshot.funds=CounterFundsV1{124,44,80,0,0,0,8};
  f.control.final_cancel_rejections=CounterAuthorityV1::CancelRejectionBatch{
      f.control.account,f.control.cut,true,{{991,{f.requests.back().client,row.order_sys_id}}}};
}

// Exercise every ordinary allocation in a valid numbered restore, including
// the final endpoint binding. No partial reconstruction may be published.
void numbered_cancel_and_allocation_failures() {
  std::size_t calls=0;
  for (std::size_t fail_at=0;fail_at<=calls;++fail_at) {
    Fixture f;
    fully_filled_after_cancel(f);
    use_numbered_requests(f);
    auto& a=f.control;
    auto& q=f.snapshot;
    a.numbered->cancels.emplace(numbering().first_ref+130,991);
    a.final_cancel_rejections->by_request.at(991).client=q.orders.front().client;
    q.trades.back().order_ref=q.orders.front().client.order_ref;
    auto owner=f.session();
    CounterSendFenceV1 sender(scope,42,CounterSendFenceV1::OriginalIssuer{});
    SimulatedCounterV1 venue(scope,12,64,512);
    CounterRecoveryV1 claim(a,sender);
    RestoreAllocations allocations{0,0,fail_at};
    probe=&allocations;
    const auto result=claim.restore(owner,q,nullptr,&venue);
    probe=nullptr;
    if (!fail_at) {
      calls=allocations.calls;
      assert(calls && result==Recovery::Ready && claim.receiver_permit());
      assert(venue.orders().back().cancel_request_id==991 && owner.position_lots()==8);
      assert(claim.replay_fill(owner,q.account,q.trades.back())==Status::Replay);
      assert(owner.retire_gateway());
    } else {
      assert(result==Recovery::Capacity && !owner.healthy() && !owner.pending());
      assert(!claim.receiver_permit() && venue.facts().empty());
      assert(!claim.known_fill(q.account,q.trades.back()) && !claim.account_cut(q.account));
    }
  }
}

void confirmed_cancel_rejection_preserves_the_request() {
  Fixture f;
  fully_filled_after_cancel(f);
  std::ranges::reverse(f.requests);
  std::ranges::reverse(f.snapshot.trades);
  auto next=f.session();
  CounterSendFenceV1 sender(scope,42,CounterSendFenceV1::OriginalIssuer{});
  SimulatedCounterV1 venue(scope,12,64,512);
  CounterRecoveryV1 claim(f.control,sender);
  assert(claim.restore(next,f.snapshot,nullptr,&venue)==Recovery::Ready);
  assert(next.position_lots()==8 && next.reserved_lots()==0 && !next.protected_slots());
  assert(next.completed_commands()==2 && venue.orders().size()==2);
  const auto& order=venue.orders().back();
  assert(order.cancel_request_id==991 && !order.cancelled && !order.rejected && order.filled==4);
  const auto history=venue.facts();
  assert(std::ranges::count(history,Kind::CancelRequest,&Fact::kind)==1);
  assert(std::ranges::count(history,Kind::Cancelled,&Fact::kind)==0);
  assert(std::ranges::count(history,Kind::Rejected,&Fact::kind)==0);
  const auto queued=next.pending();
  Fact out{};
  assert(next.try_cancel(88,991,out)==Status::Replay && out==Fact{});
  assert(next.try_cancel(88,992,out)==Status::Unavailable && out==Fact{});
  assert(claim.replay_fill(next,f.snapshot.account,f.snapshot.trades.front())==Status::Replay);
  assert(next.pending()==queued && next.position_lots()==8);
  assert(next.try_route(f.quote(5),109,out)==Status::HandedOff);
  const Fact fresh=out;
  assert(next.try_cancel(fresh.plan.plan_id,991,out)==Status::Unavailable);
  assert(next.try_cancel(fresh.plan.plan_id,992,out)==Status::CancelRequested);
  std::thread receiver([&] {
    assert(venue.bind_receiver(claim.receiver_permit()));
    Fact item{};
    assert(venue.try_receive(109,item)==Receive::Accepted && item==fresh);
    assert(venue.try_receive(109,item)==Receive::Accepted && item==out && venue.try_receive(109,item)==Receive::Empty);
  });
  receiver.join();
  assert(next.retire_gateway());
}

void reject_unmatched_cancel_outcomes() {
  for (int change=0;change<11;++change) {
    Fixture f;
    fully_filled_after_cancel(f);
    auto& rejected=f.control.final_cancel_rejections->by_request;
    switch (change) {
      case 0: rejected.clear(); break;
      case 1: rejected.at(991).client=f.requests.front().client; break; // same ref
      case 2: rejected.at(991).order_sys_id="7"; break; // significant padding
      case 3: f.requests.back().cancel_request_id=992; break;
      case 4: rejected.emplace(992,rejected.at(991)); break;
      case 5: f.requests.back().cancel_request_id=0; --f.control.request_count; break;
      case 6:
        f.snapshot.orders.front().status=State::Working;
        f.snapshot.orders.front().filled=1;
        f.snapshot.orders.front().working=3;
        --f.control.trade_count;
        f.snapshot.trades.pop_back();
        f.snapshot.position=CounterPositionV1{5,0,0,0,0,0,50,30};
        f.snapshot.funds=CounterFundsV1{127,44,50,30,0,3,5};
        break;
      case 7:
        f.snapshot.orders.front().status=State::Cancelled;
        f.snapshot.orders.front().filled=1;
        --f.control.trade_count;
        f.snapshot.trades.pop_back();
        f.snapshot.position=CounterPositionV1{5,0,0,0,0,0,50,0};
        f.snapshot.funds=CounterFundsV1{127,77,50,0,0,0,5};
        break;
      case 8: f.snapshot.orders.front().confirmed=false; break;
      case 9: ++f.snapshot.funds->available; break;
      case 10: f.requests.front().cancel_request_id=991; ++f.control.request_count; break;
    }
    CounterSendFenceV1 sender(scope,42,CounterSendFenceV1::OriginalIssuer{});
    deny_successor(f,sender);
  }
}

// Equal balances, request IDs and order keys do not make a denial
// portable across account boundaries or independent query cuts.
void cancel_denials_require_independent_coverage() {
  enum Case { OtherCash,OtherUnit,OtherDay,Stale,Future,Partial,Missing,Reverified };
  for (auto change:{OtherCash,OtherUnit,OtherDay,Stale,Future,Partial,Missing,Reverified}) {
    Fixture f;
    auto& a=f.control;
    auto& q=f.snapshot;
    if (change==Reverified) advance(f);
    fully_filled_after_cancel(f);
    switch (change) {
      case OtherCash: a.final_cancel_rejections->account.cash_account="other"; break;
      case OtherUnit: a.final_cancel_rejections->account.unit="other"; break;
      case OtherDay: --a.final_cancel_rejections->account.trading_day; break;
      case Stale: advance(f); break;
      case Future: ++a.final_cancel_rejections->cut; break;
      case Partial: a.final_cancel_rejections->complete=false; break;
      case Missing: a.final_cancel_rejections.reset(); break;
      case Reverified: break;
    }
    auto cold=f.session();
    SimulatedCounterV1 venue(scope,12,64,512);
    CounterSendFenceV1 sender(scope,a.retired_epoch,CounterSendFenceV1::OriginalIssuer{});
    CounterRecoveryV1 claim(a,sender);
    const auto result=claim.restore(cold,q,nullptr,&venue);
    if (change==Reverified) {
      assert(result==Recovery::Ready && claim.receiver_permit());
      const auto* cut=claim.account_cut(q.account);
      assert(cut && cut->cut==92 && cut->funds.available==44 && cut->funds.balance==124);
      assert(venue.orders().back().cancel_request_id==991 && cold.retire_gateway());
    } else {
      assert(result==Recovery::Incomplete && !claim.receiver_permit() && !cold.healthy());
      assert(!claim.account_cut(q.account) && !claim.known_fill(q.account,q.trades.back()));
      assert(!cold.pending() && venue.facts().empty());
    }
  }
}

// Both histories end with the same fills and balances. A confirmed cancel
// for the remaining three lots must never be relabelled as a rejection.
void cancel_outcome_must_match_the_sidecar_and_the_retired_gateway() {
  enum class History { AttemptOnly,Confirmed,NoAttempt };
  for (auto outcome:{History::AttemptOnly,History::Confirmed,History::NoAttempt}) {
    Fixture a;
    CounterSendFenceV1 sender(scope,42,CounterSendFenceV1::OriginalIssuer{});
    auto first=a.session();
    SimulatedCounterV1 one(scope,12,64,512);
    CounterRecoveryV1 claim(a.control,sender);
    assert(claim.restore(first,a.snapshot,nullptr,&one)==Recovery::Ready);
    const auto original=one.orders().back().submit;
    const auto before=one.facts().size();
    auto sequence=one.facts().back().source_sequence+1;
    Fact request{},confirmation{},last{};
    if (outcome!=History::NoAttempt)
      assert(first.try_cancel(88,991,request)==Status::CancelRequested);
    std::thread receiver([&] {
      assert(one.bind_receiver(claim.receiver_permit()));
      Fact observed{};
      if (outcome!=History::NoAttempt)
        assert(one.try_receive(0,observed)==Receive::Accepted && observed==request);
      assert(one.try_receive(0,observed)==Receive::Empty);
      if (outcome==History::Confirmed) {
        confirmation={0,Kind::Cancelled,original.plan,3,sequence++,801,0,991,3};
        assert(one.record(scope,confirmation));
      }
      last={0,Kind::Fill,original.plan,3,sequence,802,'x',0,3,99};
      assert(one.record(scope,last));
    });
    receiver.join();
    if (outcome==History::Confirmed)
      assert(first.try_report(scope,confirmation)==Status::ReportApplied);
    assert(first.try_report(scope,last)==Status::ReportApplied);
    assert(first.position_lots()==8 && first.reserved_lots()==0 && first.retire_gateway());

    // Use only the retired receiver evidence on one path. The other path
    // starts from a new issuer with a verified disk prefix, no prior link.
    Fixture b;
    advance(b);
    fully_filled_after_cancel(b);
    auto next=b.session();
    SimulatedCounterV1 two(scope,12,64,512);
    CounterRecoveryV1 successor(b.control,sender);
    const bool accepted=outcome==History::AttemptOnly;
    const auto restored=successor.restore(next,b.snapshot,nullptr,&two);
    assert((restored==Recovery::Ready)==accepted);
    assert(bool(successor.receiver_permit())==accepted);
    if (accepted) {
      assert(next.position_lots()==8 && !next.protected_slots() && next.retire_gateway());
      for (bool omit_request:{true,false}) {
        Fixture c;
        fully_filled_after_cancel(c);
        advance(c);
        c.control.retired_epoch=44;
        c.control.exclusive_epoch=45;
        c.control.final_cancel_rejections.reset();
        if (omit_request) {
          c.requests.back().cancel_request_id=0;
          --c.control.request_count;
        }
        deny_successor(c,sender);
      }
    } else assert(!next.healthy() && !next.pending() && two.facts().empty());

    char directory[]="/tmp/gt337-cancel-rejection-XXXXXX";
    assert(::mkdtemp(directory));
    const auto path=std::filesystem::path(directory)/"sidecar";
    const auto count=first.pending();
    {
      std::thread writer([&] {
        MemorySidecarV1 log(path,scope,Mode::CreateNew);
        for (std::size_t i=0;i<count;++i)
          assert(log.consume_one(first)==MemorySidecarStepV1::Stored);
      });
      writer.join();
    }
    assert(first.delivered()==one.facts().size());
    // Short valid prefixes stop before the attempt or before the final fill.
    // Negative prefixes must include the contradictory observation itself.
    const auto first_prefix=accepted ? before :
        outcome==History::Confirmed ? before+2 : one.facts().size();
    MemorySidecarV1 disk(path,scope,Mode::RecoverExisting);
    assert(disk.healthy() && disk.facts().size()==one.facts().size());
    MemorySidecarV1 local(std::filesystem::path(directory)/"copy",scope,Mode::CreateNew);
    for (std::size_t prefix=first_prefix;prefix<=one.facts().size();++prefix) {
      Fixture q;
      advance(q);
      fully_filled_after_cancel(q);
      q.control.minimum_local_delivery=prefix;
      if (prefix) q.control.confirmed_delivery.emplace(CounterAuthorityV1::DeliveryArchive{
          scope,q.control.account,43,prefix,disk.facts().first(prefix)});
      auto cold=q.session();
      SimulatedCounterV1 venue(scope,12,64,512);
      CounterSendFenceV1 issuer(scope,43,CounterSendFenceV1::OriginalIssuer{});
      CounterRecoveryV1 recovered(q.control,issuer);
      for (std::size_t i=local.facts().size();i<prefix;++i) assert(local.append(disk.facts()[i]));
      const auto status=recovered.restore(cold,q.snapshot,&local,&venue);
      const auto expected=accepted ? Recovery::Ready :
          outcome==History::Confirmed ? Recovery::PrefixConflict : Recovery::StateMismatch;
      assert(status==expected);
      if (!accepted) {
        assert(!cold.healthy() && !cold.pending() && !recovered.receiver_permit());
        assert(venue.facts().empty());
      } else {
        assert(cold.position_lots()==8 && cold.reserved_lots()==0 && cold.delivered()==prefix);
        assert(venue.orders().back().cancel_request_id==991);
        for (std::size_t i=0;i<prefix;++i) {
          auto fact=venue.facts()[i];
          fact.delivery_sequence=i+1;
          assert(local.facts()[i]==fact);
        }
      }
    }
    std::filesystem::remove_all(directory);
  }
}

void cold_start_only() {
  Fixture f;
  auto next=f.session(8,MemoryProtectionV1{20241128,0,0,73}.as_storage_control());
  CounterRecoveryV1 claim(f.control);
  {
    runtime::HotPathIoScopeV1 hot;
    assert(claim.restore(next,f.snapshot)==Recovery::Unavailable);
  }
  std::thread other([&] {assert(claim.restore(next,f.snapshot)==Recovery::Unavailable);});
  other.join();
  assert(next.healthy());
  assert(claim.restore(next,f.snapshot)==Recovery::Capacity);
  assert(!next.position_lots() && !next.reserved_lots() && !next.pending());
}
} // namespace
int main(int argc,char** argv) {
  if (argc==2 && std::string_view(argv[1])=="--generation-peak") {
    generation_peak(16384,true);
    return 0;
  }
  if (argc!=1) return 2;
  compare_recovery_contracts();
  numbered_queries_recover_slots_and_quote_gaps();
  only_verified_original_keys_publish_strategy_assignments();
  recover_strategy_fills_after_a_lost_batch_ack();
  superseding_grant_cannot_reassign_existing_fills();
  enumerated_queries_require_a_closed_original_session();
  issuer_index_has_bounded_scratch();
  ordinary_queries_rebuild_without_a_report_stream();
  external_identifiers_are_not_numbers_or_truncated_strings();
  decimal_trades_keep_short_and_explicit_ids_distinct();
  terminal_orders_only_release_after_independent_confirmation();
  verified_prefix_is_preserved_even_in_a_different_report_order();
  verified_account_cut_is_historical_and_scoped();
  insufficient_evidence_never_opens_admission();
  an_unresolved_attempt_cannot_fall_back_to_an_empty_start();
  zero_cash_and_free_trading_require_explicit_terms();
  settlement_is_final_and_pinned_across_handoffs();
  empty_queries_cannot_reset_the_quote_or_skip_funds();
  a_recovered_account_must_match_the_pinned_currency_and_rules();
  detail_matches_each_open_trade_and_cost();
  mismatched_replays_block_new_risk_but_preserve_emergency_cancels();
  sell_recovery_checks_price_and_short_bucket();
  non_reports_and_busy_delivery_do_not_isolate_the_recovered_account();
  pending_requests_cannot_hide_independent_disputes();
  for (auto fault:{SealedConflict::LateFill,SealedConflict::ReservedEvent,SealedConflict::Zero,
                   SealedConflict::BeforeFirst,SealedConflict::PastLast})
    sealed_cancellation_does_not_block_a_different_live_cancel(fault);
  consecutive_takeovers_do_not_reuse_a_send_epoch();
  generation_peak(64,false);
  every_handoff_covers_the_previous_outbound_requests();
  a_silent_quote_also_advances_the_handoff_barrier();
  verified_fills_survive_a_failed_endpoint_bind();
  replay_dispute_during_binding_stays_with_its_source_until_retry();
  retain_late_fills_and_external_identity_until_handoff();
  settled_cancellation_and_extended_keys_survive_relogin();
  short_ids_cannot_hide_a_change_in_the_issued_trade_rule();
  previously_verified_local_evidence_cannot_disappear();
  takeover_does_not_wait_for_unconfirmed_storage();
  for (bool cancel_first:{false,true}) for (auto received:{0u,1u,2u})
    for (auto confirmed:{7u,8u})
      pending_commands_keep_their_delivery_order(cancel_first,received,confirmed);
  for (bool partial:{false,true}) for (bool failed:{false,true})
    live_acks_survive_a_second_takeover(partial,failed);
  private_terms_cannot_override_query_authority();
  inconsistent_account_evidence_cannot_be_reset_by_a_new_epoch();
  confirmed_cancel_rejection_preserves_the_request();
  numbered_cancel_and_allocation_failures();
  reject_unmatched_cancel_outcomes();
  cancel_denials_require_independent_coverage();
  cancel_outcome_must_match_the_sidecar_and_the_retired_gateway();
  cold_start_only();
}
