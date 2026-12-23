#ifdef NDEBUG
#undef NDEBUG
#endif
#include <gtrader/execution_projection/order_carry_v1.hpp>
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

int main() {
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
