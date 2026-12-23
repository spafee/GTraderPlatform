#ifdef NDEBUG
#undef NDEBUG
#endif
#include <gtrader/execution_projection/order_carry_v1.hpp>
#include <gtrader/execution_projection/generation_issuer_v1.hpp>
#include "in_memory_execution_fixture.hpp"
#include <semaphore>
#include <thread>
#include <iostream>
#include <cassert>
#include <sys/wait.h>
#include <unistd.h>
#include <cstdlib>
#include <vector>

namespace {
using namespace gtrader;
using namespace execution_projection;
using Fact=MemoryRouteFactV1;
using Kind=MemoryRouteKindV1;
using Carry=OrderCarryV1;
using Mode=MemorySidecarOpenModeV1;
using Correction=execution::ExecutionCorrectionV2;
constexpr auto buy=contracts::Side::Buy;
constexpr MemoryScopeV1 scope{1,10,7,99,31,90,7,42,20241128,300,20,3,7};
constexpr ems::RoutePlanV1 plan{86,100,1,10,902,1,802,7,99,10,1,buy,100,31};
constexpr Fact submit{1,Kind::Submit,plan,1,0,301,0,0,10};
constexpr Carry::Origin origin{scope,submit,91,43,10,1};

Correction replace() {
  return {901,1,7,91,43,1,1001,702,{1,7,31,501},0,1,execution::CorrectionKindV2::Replace,
          {1,91,7,43,901},{1,90,7,42,702},contracts::ReplacementTradeV2{10,99,buy,902,1,2,98}};
}
}

int main(int argc,char** argv) {
  const bool peer=argc==2 && std::string_view(argv[1])=="--peer";
  assert(argc==1 || peer);
  char directory[]="/tmp/gt-order-carry-XXXXXX";
  assert(::mkdtemp(directory));
  const auto path=std::filesystem::path(directory)/"facts";
  std::vector<Fact> rows;
  std::vector<Correction> corrections;
  const auto append=[&](Fact f) {
    MemorySidecarV1 store(path,scope,rows.empty() ? Mode::CreateNew : Mode::RecoverExisting);
    assert(store.append(f));
    rows.push_back(f);
  };
  append(submit);
  append({2,Kind::Fill,plan,1,2,702,501,0,4,99});
  Carry::Cut partial{2,0,4,6,110,396,0,false,false};
  auto a=Carry::project(origin,path,rows,corrections,partial);
  assert(a);
  // A second complete archive and query agree on the totals but replace
  // the execution identity. They cannot extend the trusted earlier cut.
  auto altered=rows;
  ++altered.back().execution_id;
  const auto other=path.parent_path()/"alternative";
  {
    MemorySidecarV1 archive(other,scope,Mode::CreateNew);
    for (const auto& fact:altered) assert(archive.append(fact));
  }
  assert(Carry::project(origin,other,altered,corrections,partial));
  assert(!Carry::project(origin,other,altered,corrections,partial,&*a));
  append({3,Kind::CancelRequest,plan,1,0,950,0,950,0});
  Carry::Cut cancelling{3,0,4,6,110,396,950,false,false};
  auto b=Carry::project(origin,path,rows,corrections,cancelling,&*a);
  assert(b);
  append({4,Kind::Fill,plan,1,3,703,502,0,2,99});
  append({5,Kind::Cancelled,plan,1,4,704,0,950,4});
  Carry::Cut acknowledged{5,0,6,4,110,594,950,true,false};
  auto c=Carry::project(origin,path,rows,corrections,acknowledged,&*b);
  assert(c);
  auto premature=acknowledged;
  premature.remaining_risk=0;
  premature.charge=66;
  assert(!Carry::project(origin,path,rows,corrections,premature,&*c));
  premature.cancel_final=true;
  auto alternate=Carry::project(origin,path,rows,corrections,premature,&*c);
  assert(alternate);
  append({6,Kind::Fill,plan,1,5,705,503,0,1,99});
  Carry::Cut confirmed{6,0,7,0,77,693,950,true,true};
  assert(!Carry::project(origin,path,rows,corrections,confirmed,&*alternate));
  // Unrelated account state is 20 lots and three frozen. Available cash
  // excluding this order's charge is 130 throughout this isolated cut.
  auto d=Carry::carry(*c,{26,7,20},{27,3,53},path,rows,corrections,confirmed);
  assert(d);
  assert(!Carry::project(origin,path,rows,corrections,acknowledged,&*d));
  corrections.push_back(replace());
  Carry::Cut corrected{6,1,5,0,55,493,950,true,true};
  assert(!Carry::carry(*d,{27,3,53},{25,3,97},path,rows,corrections,corrected));
  assert(!Carry::carry(*d,{27,3,53},{25,2,75},path,rows,corrections,corrected));
  auto e=Carry::carry(*d,{27,3,53},{25,3,75},path,rows,corrections,corrected);
  assert(e);
  auto substituted=corrections;
  ++substituted.front().correction_id;
  assert(Carry::project(origin,path,rows,substituted,corrected,&*d));
  assert(!Carry::project(origin,path,rows,substituted,corrected,&*e));
  corrections.push_back(replace());
  assert(Carry::carry(*e,{25,3,75},{25,3,75},path,rows,corrections,corrected));
  assert(!Carry::carry(*e,{25,3,75},{25,3,97},path,rows,corrections,corrected));
  for (int i=0;i<9;++i) {
    auto bad=replace();
    if (i==0) ++bad.replacement->order_id;
    if (i==1) ++bad.replacement->account_id;
    if (i==2) ++bad.target_source_key.epoch;
    if (i==3) ++bad.target.venue_session_id;
    if (i==4) ++bad.producer_sequence;
    if (i==5) bad.replacement->quantity_lots=9;
    if (i==6) ++bad.source_key.partition_key;
    if (i==7) ++bad.target.execution_id;
    if (i==8) bad.replacement->price_ticks=101;
    const std::array one{bad};
    assert(!Carry::project(origin,path,rows,one,corrected,&*d));
  }
  auto reverse=replace();
  reverse.kind=execution::CorrectionKindV2::Reverse;
  reverse.replacement.reset();
  reverse.source_key.event_id=++reverse.source_event_id;
  ++reverse.correction_id;
  ++reverse.producer_sequence;
  reverse.predecessor_revision=1;
  reverse.revision=2;
  Carry::Cut reversed{6,2,3,0,33,297,950,true,true};
  corrections.push_back(reverse);
  // A fresh process receives the prior cut and independent streams,
  // reopens the original archive and verifies a historical reversal.
  const auto pid=::fork();
  assert(pid>=0);
  if (!pid) {
    assert(Carry::carry(*e,{25,3,75},{23,3,97},path,rows,corrections,reversed));
    ::_exit(0);
  }
  int status{};
  assert(::waitpid(pid,&status,0)==pid && WIFEXITED(status) && !WEXITSTATUS(status));
  auto final=Carry::project(origin,path,rows,corrections,reversed,&*e);
  assert(final);
  // A second independently sequenced order remains partly filled throughout.
  auto second=*a;
  ++second.origin.scope.epoch;
  for (auto& fact:second.history) {
    ++fact.plan.order_id;
    ++fact.plan.reservation_id;
    ++fact.plan.plan_id;
    ++fact.plan.intent_id;
    fact.event_id+=100;
    if (fact.execution_id) fact.execution_id+=100;
  }
  second.origin.submit=second.history.front();
  const contracts::TradingDayV1 tomorrow{2,1,20241129},monday{2,1,20241202};
  const Carry::DayBook close{{2,1,20241128},{10,10,20},{*c,second}};
  const std::array next{*e,second};
  const auto book=Carry::overnight(close,tomorrow,{9,6,75},next);
  assert(book && book->orders.size()==2 && book->orders[0].origin==origin &&
         book->orders[1].cut==partial);
  // Gross limit 19, carried position 9, frozen 6. Exactly four new
  // orders can be granted, even though 75 cash would fund six.
  using Issuer=GenerationIssuerV1;
  auto fresh=scope;
  fresh.trading_day=tomorrow.yyyymmdd;
  ++fresh.venue_session_id;
  fresh.epoch+=2;
  ++fresh.feed_epoch;
  Issuer::Policy gross{fresh,19,0,500,10,1,86,100,902,802,301,3000000,100,99};
  const auto opening=Issuer::overnight_policy(gross,{64},17,close,*book);
  assert(opening && opening->policy.limit==4 && opening->policy.cash==75 &&
         opening->book.orders.size()==2 && opening->policy.slots==64);
  assert(!Issuer::overnight_policy(opening->policy,{64},17,close,*book));
  assert(!Issuer::overnight_policy(gross,{64},0,close,*book));
  for (int i=0;i<4;++i) {
    auto bad=gross;
    if (!i) bad.limit=15;
    if (i==1) ++bad.scope.account_id;
    if (i==2) bad.scope.venue_session_id=scope.venue_session_id;
    if (i==3) ++bad.scope.trading_day;
    assert(!Issuer::overnight_policy(bad,{64},17,close,*book));
  }
  auto restricted=gross;
  restricted.cash=22;
  auto small=Issuer::overnight_policy(restricted,{64},17,close,*book);
  assert(small && small->policy.cash==22);
  const auto log=path.parent_path()/"next-day";
  constexpr auto daily=Issuer::Evidence::TradingDay;
  Issuer manager(log,opening->policy,Issuer::Open::Bootstrap,0,1,nullptr,daily);
  const auto grant=manager.issue();
  assert(grant && grant->count==4 && manager.available()==31);
  auto other_cut=Issuer::overnight_policy(gross,{64},18,close,*book);
  assert(other_cut && !Issuer(log,other_cut->policy,Issuer::Open::Takeover,2,2,nullptr,daily).ready());
  Issuer recovered(log,opening->policy,Issuer::Open::Takeover,2,3,nullptr,daily);
  assert(recovered.ready() && !recovered.issue() && recovered.outstanding()==grant &&
         recovered.available()==31);
  SimulatedCounterV1 empty(fresh,4,1,1);
  assert(empty.fence_and_close({0,0,1,0,{1,10,7,99,20241129,32,90,7,44}}));
  assert(recovered.finish_day({{fresh,0,0},0,75,0,true,true},false,empty));
  auto end=recovered.day_end();
  assert(end && end->available==75 && end->position==0 && end->opening.position==9 &&
         end->opening.reserved==6 && end->opening.cut_id==17);
  Issuer replay(log,opening->policy,Issuer::Open::Takeover,3,4,nullptr,daily);
  assert(replay.ready() && replay.day_end()==end && !replay.issue());
  // A cancel ACK is still exposed until independent finality. A late fill
  // converts one held lot into a position without releasing a cent.
  auto budget=gross;
  budget.limit=24;
  const Carry::DayBook pending{tomorrow,close.balance,close.orders};
  auto initial=Issuer::overnight_policy(budget,{64},30,close,pending);
  assert(initial && initial->policy.limit==4 && initial->policy.cash==20);
  auto late_fill=*d;
  late_fill.cut.cancel_final=false;
  late_fill.cut.remaining_risk=3;
  late_fill.cut.charge=110;
  const Carry::DayBook late_book{tomorrow,{11,9,20},{late_fill,second}};
  const Carry::DayBook cancelled{tomorrow,{11,6,53},{*d,second}};
  const Carry::DayBook reversed_book{tomorrow,{7,6,97},{*final,second}};
  const auto change_log=path.parent_path()/"adjustments";
  Issuer adjust(change_log,initial->policy,Issuer::Open::Bootstrap,0,1,nullptr,daily);
  assert(adjust.adjust_carry(30,31,pending,late_book) && adjust.available()==20 &&
         adjust.opening().position==11 && adjust.opening().reserved==9);
  assert(!adjust.adjust_carry(30,31,pending,late_book));
  auto invalid=cancelled;
  invalid.balance.available+=33;
  assert(!adjust.adjust_carry(31,32,late_book,invalid) && adjust.revision()==2);
  assert(adjust.adjust_carry(31,32,late_book,cancelled) && adjust.available()==53);
  Issuer takeover(change_log,initial->policy,Issuer::Open::Takeover,3,2,nullptr,daily);
  assert(takeover.ready() && takeover.opening().cut_id==32 && takeover.available()==53);
  auto held=takeover.issue();
  assert(held && held->count==4 && takeover.available()==9);
  // Correcting a historical execution upwards cannot silently consume
  // collateral already protecting this grant.
  auto deficit=*book;
  deficit.orders[0].revisions.front().replacement->quantity_lots=6;
  deficit.orders[0].cut.filled=9;
  deficit.orders[0].cut.charge=99;
  deficit.orders[0].cut.notional_ticks=885;
  deficit.balance={13,6,31};
  assert(Carry::revise(cancelled,deficit));
  const auto risk_log=path.parent_path()/"deficit";
  auto risk_policy=Issuer::overnight_policy(budget,{64},32,close,cancelled);
  assert(risk_policy);
  Issuer risk(risk_log,risk_policy->policy,Issuer::Open::Bootstrap,0,1,nullptr,daily);
  assert(risk.issue()==held && !risk.adjust_carry(32,33,cancelled,deficit));
  assert(risk.requires_fence() && !risk.ready() && !risk.available() && risk.revision()==3);
  Issuer stopped(risk_log,risk_policy->policy,Issuer::Open::Takeover,3,2,nullptr,daily);
  assert(stopped.requires_fence() && !stopped.ready() && !stopped.issue() &&
         !stopped.overflow() && !stopped.available() && !stopped.outstanding() &&
         !stopped.adjust_carry(32,34,cancelled,*book));
  // 0: a delayed fill drains before recovery. 1: queued submit is
  // isolated at the receiver. 2: emergency cancellation remains available.
  // 3: remote stop alone fences a queued submit without a local deficit.
  for (int scenario=0;scenario<4;++scenario) {
    using Status=InMemoryExecutionStatusV1;
    using Receive=SimulatedCounterV1::Receive;
    auto journal=path.parent_path()/("live-"+std::to_string(scenario));
    Issuer creator(journal,risk_policy->policy,Issuer::Open::Bootstrap,0,1,nullptr,daily);
    test::MemoryFixture fixture;
    auto owner=creator.prepare_day(fixture.initial,fixture.reference,65,10,5);
    assert(owner);
    const unsigned instance_id=peer && !scenario ? 701 : 700;
    auto guard=creator.bind_window_guard(*owner,instance_id,1000000000);
    assert(!creator.observe_window(702,1));
    // Even a matching challenge cannot authorize a different session,
    // grant, generation, or rollback of the accepted manager term.
    for (unsigned k=0;k<6;++k) {
      WindowGuardV1 probe(Issuer::binding(*held),instance_id,1000000000);
      auto valid=creator.observe_window(instance_id,probe.poll());
      assert(valid && probe.apply(*valid));
      auto next=*valid;
      next.challenge=probe.poll();
      if (k==0) ++next.binding[4];
      if (k==1) ++next.binding[14];
      if (k==2) ++next.incarnation;
      if (k==3) --next.term;
      if (k==4) --next.revision;
      if (k==5) --next.challenge;
      assert(!probe.apply(next) && !probe.permits());
    }
    assert(guard && !guard->permits() && !creator.bind_window_guard(*owner,701,1));
    auto exchange=[&](const Issuer& issuer) {
      if (!peer || scenario) return;
      std::uint64_t instance{},challenge{};
      assert(std::cin>>instance>>challenge);
      assert(instance==701);
      const auto o=issuer.observe_window(instance,challenge);
      assert(o);
      for (auto v:o->binding) std::cout<<v<<' ';
      std::cout<<o->incarnation<<' '<<o->challenge<<' '<<o->term<<' '<<o->revision
               <<' '<<o->cut<<' '<<o->recovery<<' '<<o->allowed<<std::endl;
    };
    auto update=[&](const Issuer& issuer) {
      auto observation=issuer.observe_window(instance_id,guard->poll());
      assert(observation);
      return guard->apply(*observation);
    };
    auto quote=[&](unsigned i) {
      auto q=fixture.quote(i);
      q.source.epoch=fresh.feed_epoch;
      q.trading_day=tomorrow;
      return q;
    };
    const CounterQueryScopeV1 account{1,10,7,99,20241129,32,90,7,44};
    SimulatedCounterV1 start(fresh,4,1,1),venue(fresh,4,64,320);
    assert(start.fence_and_close({0,0,1,0,account}));
    assert(owner->start_empty(start,99)==MemoryRecoveryV1::Ready);
    auto permit=owner->bind_gateway(venue);
    assert(permit);
    Fact sent{},out{},report{};
    assert(owner->try_route(quote(1),105,sent)==Status::ReconcileRequired);
    exchange(creator);
    exchange(creator);
    assert(update(creator) && guard->permits());
    assert(owner->try_route(quote(1),105,sent)==Status::HandedOff);
    std::binary_semaphore bound{0},go{0};
    std::thread receiver([&] {
      assert(venue.bind_receiver(permit));
      Fact item{};
      if (scenario!=1 && scenario!=3) assert(venue.try_receive(106,item)==Receive::Accepted && item==sent);
      bound.release();
      go.acquire();
      if (scenario==1 || scenario==3) {
        assert(venue.try_receive(107,item)==Receive::Isolated && item==Fact{});
      } else if (scenario==2) {
        assert(venue.try_receive(107,item)==Receive::Accepted && item==out);
        report={0,Kind::Cancelled,sent.plan,1,2,704,0,950,1};
        assert(venue.record(fresh,report));
      } else {
        report={0,Kind::Fill,sent.plan,1,2,3000000,1,0,1,99};
        assert(venue.record(fresh,report));
      }
    });
    bound.acquire();
    if (scenario==3) {
      guard->disconnect();
      assert(creator.ready() && !update(creator));
      go.release();
      receiver.join();
      assert(venue.facts().empty() && owner->reserved_lots()==1);
      continue;
    }
    Issuer changed(journal,risk_policy->policy,Issuer::Open::Takeover,2,2,nullptr,daily);
    assert(!creator.ready() && !creator.adjust_carry(32,33,cancelled,deficit));
    assert(!changed.requires_fence());
    assert(!changed.adjust_carry(32,33,cancelled,deficit) && changed.requires_fence());
    assert(owner->try_route(quote(2),106,out)==Status::ReconcileRequired && out==Fact{});
    assert(!creator.observe_window(instance_id,1));
    exchange(changed);
    assert(!update(changed) && !guard->permits());
    if (scenario==2)
      assert(owner->try_cancel(sent.plan.plan_id,950,out)==Status::CancelRequested);
    go.release();
    receiver.join();
    Issuer blocked(journal,risk_policy->policy,Issuer::Open::Takeover,3,3,nullptr,daily);
    assert(blocked.requires_fence() && !blocked.issue());
    auto repaired=reversed_book;
    repaired.orders[0].revisions.front()=deficit.orders[0].revisions.front();
    assert(Carry::revise(deficit,repaired));
    SimulatedCounterV1 blank(fresh,4,1,1);
    assert(blank.fence_and_close({0,0,1,0,account}));
    assert(!blocked.recover_carry(33,34,deficit,repaired,*owner,blank));
    if (scenario==1) {
      assert(venue.facts().empty() && owner->reserved_lots()==1);
      continue;
    }
    assert(owner->try_report(fresh,report)==Status::ReportApplied);
    assert(owner->try_route(quote(2),106,out)==Status::ReconcileRequired);
    if (scenario==2) continue;
    SimulatedCounterV1 proof(fresh,4,1,5);
    assert(proof.record(fresh,sent) && proof.record(fresh,report));
    const std::array filled{CounterOrderQueryV1{902,buy,100,1,1,0,CounterOrderStatusV1::Filled}};
    assert(proof.fence_and_close({1,2,2,1,account},filled));
    assert(!changed.recover_carry(33,34,deficit,repaired,*owner,proof));
    assert(!blocked.recover_carry(32,34,deficit,repaired,*owner,proof));
    assert(!blocked.recover_carry(33,34,deficit,*book,*owner,proof));
    assert(!blocked.recover_carry(33,34,deficit,deficit,*owner,proof) && proof.fenced());
    assert(blocked.recover_carry(33,34,deficit,repaired,*owner,proof));
    assert(!blocked.requires_fence() && blocked.outstanding()==held && !blocked.issue());
    assert(!blocked.recover_carry(33,34,deficit,repaired,*owner,proof));
    Issuer restored(journal,risk_policy->policy,Issuer::Open::Takeover,4,4,nullptr,daily);
    assert(owner->try_route(quote(2),106,out)==Status::ReconcileRequired);
    exchange(restored);
    assert(update(restored) && guard->permits());
    guard->disconnect();
    assert(!update(restored));
    SimulatedCounterV1 again(fresh,4,1,5);
    assert(again.record(fresh,sent) && again.record(fresh,report));
    assert(again.fence_and_close({1,2,2,1,account},filled));
    assert(restored.recover_carry(34,35,repaired,repaired,*owner,again));
    Issuer renewed(journal,risk_policy->policy,Issuer::Open::Takeover,5,5,nullptr,daily);
    assert(update(renewed));
    assert(renewed.ready() && renewed.outstanding()==held && renewed.available()==53 &&
           !renewed.issue() && !renewed.overflow());
    assert(owner->try_route(quote(2),106,out)==Status::HandedOff &&
           out.plan.order_id==sent.plan.order_id+1);
  }
  assert(takeover.adjust_carry(32,33,cancelled,*book) && takeover.available()==31);
  assert(takeover.adjust_carry(33,34,*book,reversed_book) && takeover.available()==53);
  assert(!takeover.adjust_carry(34,35,reversed_book,*book));
  assert(!takeover.adjust_carry(33,34,*book,reversed_book));
  Issuer resumed(change_log,initial->policy,Issuer::Open::Takeover,6,3,nullptr,daily);
  assert(resumed.ready() && resumed.opening().cut_id==34 && resumed.outstanding()==held &&
         resumed.available()==53 && !resumed.issue() && !resumed.overflow());
  SimulatedCounterV1 unused(fresh,4,1,1);
  assert(unused.fence_and_close({0,0,1,0,{1,10,7,99,20241129,32,90,7,44}}));
  assert(resumed.finish_day({{fresh,0,0},0,97,0,true,true},false,unused));
  auto sealed=resumed.day_end();
  assert(sealed && sealed->opening.position==7 && sealed->opening.reserved==6 &&
         sealed->available==97 && !resumed.adjust_carry(34,35,reversed_book,reversed_book));
  Issuer reread(change_log,initial->policy,Issuer::Open::Takeover,7,4,nullptr,daily);
  assert(reread.day_end()==sealed && !reread.issue());
  // The acceptance event reserved before a release must retain its ID
  // across a change of the next grant's financial ceiling.
  Issuer active(path.parent_path()/"active",risk_policy->policy,
                Issuer::Open::Bootstrap,0,1,nullptr,daily);
  assert(active.issue()==held && active.adjust_carry(32,33,cancelled,*book));
  auto one=plan;
  one.lots=1;
  one.expected_venue_session_id=fresh.venue_session_id;
  SimulatedCounterV1 live(fresh,4,1,5);
  assert(live.record(fresh,{0,Kind::Submit,one,1,0,301,0,0,1}));
  assert(live.record(fresh,{0,Kind::Accepted,one,1,2,budget.first_fill+budget.limit}));
  const std::array open_order{CounterOrderQueryV1{902,buy,100,1,0,1,CounterOrderStatusV1::Working}};
  assert(live.fence_and_close({1,2,2,0,{1,10,7,99,20241129,32,90,7,44}},open_order));
  assert(active.finish_day({{fresh,0,1},0,64,1,true,true},true,live));
  const auto result=active.day_end();
  assert(result && result->working.size()==1 && result->opening.reserved==6 &&
         result->opening.position==9 && result->available==64);
  const std::array later{*final,second};
  auto rolled=Carry::overnight(*book,monday,{7,6,97},later);
  assert(rolled && rolled->orders[0].cut==reversed && rolled->orders[1].cut==partial);
  assert(!Carry::overnight(*rolled,monday,{7,6,97},later));
  assert(!Carry::overnight(*book,{2,1,20241131},{7,6,97},later));
  assert(!Carry::overnight(*book,{2,2,20241202},{7,6,97},later));
  assert(!Carry::overnight(*book,monday,{7,6,119},later));
  assert(!Carry::overnight(*book,monday,{7,5,97},later));
  assert(!Carry::overnight(*book,monday,{7,6,97},std::span(later).first(1)));
  assert(!Carry::overnight(*book,monday,{7,6,97},std::array{second,*final}));
  auto duplicate=close;
  duplicate.orders={second,second};
  duplicate.balance={8,12,20};
  assert(!Carry::overnight(duplicate,tomorrow,duplicate.balance,duplicate.orders));
  auto collision=close;
  collision.orders[1].history.back().execution_id=501;
  assert(!Carry::overnight(collision,tomorrow,collision.balance,collision.orders));
  auto edited=later;
  ++edited[1].history.back().execution_id;
  assert(!Carry::overnight(*book,monday,{7,6,97},edited));
  assert(!Carry::overnight(*rolled,{2,1,20241203},{9,6,75},next));
  assert(!Carry::project(origin,path,rows,corrections,corrected,&*final));
  // The old archive is offline. Only a previously trusted cut and a new,
  // independently fenced single-order history can carry the reversal.
  std::filesystem::rename(path,path.parent_path()/"offline");
  SimulatedCounterV1 venue(scope,10,1,14);
  for (auto item:rows) {
    item.delivery_sequence=0;
    assert(venue.record(scope,item));
  }
  const auto settle=[&](Carry::Balance after) {
    return Carry::carry_fenced(*e,{25,3,75},after,venue,corrections,reversed);
  };
  assert(!settle({23,3,97}));
  const std::array query{CounterOrderQueryV1{902,buy,100,10,7,0,CounterOrderStatusV1::Cancelled}};
  assert(venue.fence_and_close({1,6,5,7,{1,10,7,99,20241128,31,90,7,42}},query));
  assert(!settle({23,3,119}));
  auto carried=settle({23,3,97});
  assert(carried && carried->cut==final->cut && !settle({23,3,97}));
  std::filesystem::rename(path.parent_path()/"offline",path);
  corrections.back().predecessor_revision=0;
  corrections.back().revision=1;
  assert(!Carry::project(origin,path,rows,corrections,reversed,&*e));
  corrections={reverse};
  assert(!Carry::project(origin,path,rows,corrections,reversed,&*d));
  corrections.clear();
  ++rows.back().execution_id;
  assert(!Carry::project(origin,path,rows,corrections,confirmed));
  std::filesystem::remove_all(directory);
}
