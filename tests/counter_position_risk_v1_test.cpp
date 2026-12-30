#ifdef NDEBUG
#undef NDEBUG
#endif
#include <gtrader/execution_projection/counter_position_risk_v1.hpp>
#include <cassert>
#include <cstdio>
#if defined(__linux__) || defined(__APPLE__)
#include <sys/resource.h>
#endif

namespace {
using namespace gtrader::execution_projection;
using namespace gtrader::execution_projection::counter;
using Risk=CounterPositionRiskV1;
using Kind=MemoryRouteKindV1;
using Rule=Risk::CloseRule;

Binding binding(Vendor vendor=Vendor::Ctp) {
  return {vendor,{1,10,7,99,31,90,7,42,20241128,300,20,3,7},
      {{1,1,"CNY",2},{2,1,"Asia/Shanghai"},{1,10,300,1},
       {7,99,1,1,2,{2,1},{1,0},{10,0}}},
      Id("9999"),Id("user"),Id("A"),Id("A"),Id("SHFE"),Id("rb"),Id("rb2501"),Id("CNY")};
}

struct RequestData {
  Scope scope;
  Side side;
  Offset offset;
  U order,lots,segment{7};

  bool reserve(Risk& r) const {
    return r.reserve(scope,segment,order,side,offset,lots);
  }
  Report report(Kind kind,U seq,U n=0) const {
    const U id=order*100+seq;
    const auto price=side==Side::Buy ? 99 : 101;
    Report r{};
    r.ticket.segment=segment;
    r.ticket.order=order;
    r.scope=scope;
    r.fact={0,kind,{order+1,order+2,scope.tenant_id,scope.account_id,order,1,order+3,
        scope.venue_id,scope.instrument_id,lots,order+4,side,100,scope.venue_session_id},
        1,seq,id,kind==Kind::Fill ? id : 0,kind==Kind::Cancelled ? id : 0,n,
        kind==Kind::Fill ? price : 0};
    r.reference=Id("R");
    r.system=Id("S");
    r.execution=kind==Kind::Fill ? Id("T") : Id{};
    r.offset=offset;
    return r;
  }
};

gtrader::execution::ExecutionCorrectionV2 correction(const Report& original,U id,U n,U revision=1) {
  using namespace gtrader::execution;
  const auto& s=original.scope;
  ExecutionCorrectionV2 c{id,s.tenant_id,s.venue_id,91,43,revision,id+1,original.fact.event_id,
    {s.tenant_id,s.venue_id,s.venue_session_id,original.fact.execution_id},
    revision-1,revision,n ? CorrectionKindV2::Replace : CorrectionKindV2::Reverse,
    {s.tenant_id,91,s.partition_key,43,id},
    {s.tenant_id,s.producer_id,s.partition_key,s.epoch,original.fact.event_id},{}};
  if (n) c.replacement=gtrader::contracts::ReplacementTradeV2{
    s.account_id,s.instrument_id,original.fact.plan.side,original.ticket.order,1,n,
    original.fact.price_ticks};
  return c;
}

void sharing_and_finality() {
  auto b=binding();
  auto second=b.scope;
  ++second.producer_id;
  Risk r(b,{4,5,2,3,Rule::YesterdayFirst},6,16,{&second,1});
  RequestData first{b.scope,Side::Sell,Offset::Close,1,6};
  RequestData other{second,Side::Sell,Offset::CloseToday,2,4};
  assert(r.matches(b) && first.reserve(r) && !first.reserve(r));
  auto held=r.position(Direction::Long);
  assert(held.frozen_today==1 && held.frozen_yesterday==5 && held.available()==3);
  assert(!other.reserve(r));
  other.lots=3;
  assert(other.reserve(r) && !r.position(Direction::Long).available());
  assert(r.apply(first.report(Kind::Accepted,2)));
  auto fill=first.report(Kind::Fill,3,2);
  assert(r.apply(fill) && r.apply(fill));
  assert(r.apply(first.report(Kind::Cancelled,4,4)));
  auto pending=r.position(Direction::Long);
  assert(pending.yesterday==3 && pending.frozen_yesterday==3 && pending.frozen_today==4);
  assert(!r.confirm(b.scope,7,1,{104,2,4,true,false}));
  assert(!r.confirm(second,7,1,{104,2,4,true,true}));
  assert(!r.confirm(b.scope,7,1,{104,2,3,true,true}));
  // A late fill belongs to the original order until a closed cut proves finality.
  assert(r.apply(first.report(Kind::Fill,5,1)));
  assert(!r.confirm(b.scope,7,1,{104,2,4,true,true}));
  assert(r.confirm(b.scope,7,1,{105,3,5,true,true}));
  assert(r.confirm(b.scope,7,1,{105,3,5,true,true}));
  auto done=r.position(Direction::Long);
  assert(done.available_today()==1 && done.available_yesterday()==2 && done.frozen_today==3);
  assert(r.apply(other.report(Kind::Rejected,2)));
  assert(r.position(Direction::Long)==done);
  assert(r.confirm(second,7,2,{202,0,2,true,true}));
  assert(r.position(Direction::Long).available()==6);
}

void capabilities_and_identity() {
  const auto b=binding();
  Risk r(b,{1,2,3,4,Rule::Explicit},8,8);
  assert(!r.can_reserve(b.scope,Side::Sell,Offset::Close,1));
  assert(!r.can_reserve(b.scope,Side::Sell,Offset::Unknown,1));
  assert(!r.can_reserve(b.scope,Side::Sell,Offset::Net,1));
  assert(!r.can_reserve(b.scope,Side::Sell,Offset::CloseToday,2));
  assert(!r.can_reserve(b.scope,Side::Buy,Offset::CloseToday,0));
  RequestData a{b.scope,Side::Buy,Offset::CloseYesterday,5,4};
  for (auto member:{&Scope::account_id,&Scope::trading_day,&Scope::instrument_id,
                    &Scope::producer_id,&Scope::venue_session_id,&Scope::book_id}) {
    auto alien=a;
    ++(alien.scope.*member);
    assert(!alien.reserve(r));
  }
  assert(a.reserve(r));
  assert(r.position(Direction::Short).available_today()==3 &&
         !r.position(Direction::Short).available_yesterday());
  auto wrong=a.report(Kind::Accepted,2);
  ++wrong.scope.producer_id;
  assert(!r.apply(wrong));
  auto alien=b;
  alien.investor=Id("B");
  assert(!r.matches(alien));
  auto tap=binding(Vendor::Tap);
  Risk offshore(tap,{4,1,0,0,Rule::TodayFirst},8,8);
  assert(!offshore.can_reserve(tap.scope,Side::Sell,Offset::CloseYesterday,1));
  assert(offshore.reserve(tap.scope,7,1,Side::Sell,Offset::Close,3));
  assert(offshore.position(Direction::Long).frozen_today==3);
  for (auto vendor:{Vendor::Ibkr,Vendor::Cqg,Vendor::Fix}) {
    auto overseas=binding(vendor);
    Risk open_only(overseas,{4,1,0,0,Rule::TodayFirst},8,8);
    assert(!open_only.can_reserve(overseas.scope,Side::Sell,Offset::Close,1));
    assert(!open_only.can_reserve(overseas.scope,Side::Sell,Offset::CloseToday,1));
  }
}

void correction_and_rollover() {
  auto b=binding();
  Risk r(b,{3,2,0,0,Rule::Explicit},6,8);
  RequestData a{b.scope,Side::Sell,Offset::CloseToday,7,3};
  assert(a.reserve(r) && r.apply(a.report(Kind::Accepted,2)));
  auto fill=a.report(Kind::Fill,3,3);
  assert(r.apply(fill) && !r.position(Direction::Long).today);
  auto next=b;
  ++next.scope.trading_day;
  assert(r.rollover(next) && !r.rollover(b));
  assert(!r.can_reserve(b.scope,Side::Buy,Offset::Open,1));
  auto replace=correction(fill,800,2);
  assert(r.correct(b.scope,7,7,replace) && r.correct(b.scope,7,7,replace));
  auto p=r.position(Direction::Long);
  assert(p.yesterday==3 && p.frozen_yesterday==1 && !p.today && p.available()==2);
  auto reverse=correction(fill,801,0,2);
  assert(r.correct(b.scope,7,7,reverse) && r.correct(b.scope,7,7,reverse));
  assert(r.correct(b.scope,7,7,replace));
  assert(r.position(Direction::Long).frozen_yesterday==3);
  assert(!r.confirm(b.scope,7,7,{800,2,6,true,true}));
  assert(r.confirm(b.scope,7,7,{801,0,7,true,true}));
  assert(r.correct(b.scope,7,7,reverse));
  assert(r.position(Direction::Long).available_yesterday()==5);
  auto foreign=reverse;
  ++foreign.target_source_key.producer_id;
  assert(!r.correct(b.scope,7,7,foreign));
  assert(r.position(Direction::Long).available_yesterday()==5);
}

void crossed_day_and_exhaustion() {
  auto b=binding();
  Risk r(b,{},3,5);
  RequestData a{b.scope,Side::Sell,Offset::Open,1,5};
  assert(a.reserve(r) && r.apply(a.report(Kind::Accepted,2)));
  auto fill=a.report(Kind::Fill,3,1);
  assert(r.apply(fill));
  auto before=r.position(Direction::Short);
  assert(before.today==1 && before.pending_open==4);
  auto next=b;
  ++next.scope.trading_day;
  assert(r.rollover(next));
  assert(r.apply(a.report(Kind::Fill,4,2)) && r.apply(fill));
  auto p=r.position(Direction::Short);
  assert(p.yesterday==3 && !p.today && p.pending_open==2);
  assert(!r.can_reserve(next.scope,Side::Buy,Offset::CloseYesterday,2));
  // Corrections cannot steal a remaining slot from the original executions.
  assert(!r.correct(b.scope,7,1,correction(fill,901,0)) && r.frozen());
  assert(r.position(Direction::Short)==p);
  assert(r.apply(a.report(Kind::Fill,5,1)) && r.apply(a.report(Kind::Fill,6,1)));
  assert(r.position(Direction::Short).yesterday==5);
}

void correction_after_reuse() {
  // A fresh strategy can consume a *confirmed* cancellation. Correcting
  // the old fill must restore its own quantity without touching the new hold.
  auto b=binding();
  Risk r(b,{7,0,0,0,Rule::Explicit},3,12);
  RequestData first{b.scope,Side::Sell,Offset::CloseToday,1,7};
  RequestData next{b.scope,Side::Sell,Offset::CloseToday,2,4};
  assert(first.reserve(r) && r.apply(first.report(Kind::Accepted,2)));
  auto fill=first.report(Kind::Fill,3,3);
  assert(r.apply(fill) && r.apply(first.report(Kind::Cancelled,4,4)));
  assert(r.confirm(b.scope,7,1,{104,3,4,true,true}));
  assert(next.reserve(r) && r.position(Direction::Long).frozen_today==4);
  auto reverse=correction(fill,900,0);
  assert(r.correct(b.scope,7,1,reverse) && r.correct(b.scope,7,1,reverse));
  assert(r.position(Direction::Long).today==7 && r.position(Direction::Long).frozen_today==7);
  assert(!r.confirm(b.scope,7,1,{104,3,4,true,true}));
  assert(r.confirm(b.scope,7,1,{900,0,8,true,true}));
  assert(r.position(Direction::Long).frozen_today==4 && r.position(Direction::Long).available()==3);
  assert(r.apply(next.report(Kind::Accepted,5)) && r.apply(next.report(Kind::Fill,6,4)));
  assert(r.position(Direction::Long).today==3 && !r.position(Direction::Long).frozen_today);
}

void wrong_issuer_and_invalid_capacity() {
  auto b=binding();
  Risk r(b,{},1,5);
  RequestData a{b.scope,Side::Buy,Offset::Open,8,4};
  assert(r.reserve(a.scope,7,a.order,a.side,a.offset,a.lots,73));
  auto ack=a.report(Kind::Accepted,2);
  assert(!r.apply(ack));
  ack.ticket.issuer=73;
  assert(r.apply(ack));
  auto fill=a.report(Kind::Fill,3,4);
  fill.ticket.issuer=73;
  assert(r.apply(fill));
  assert(r.position(Direction::Long).today==4 && !r.position(Direction::Long).pending_open);
  auto bad=correction(fill,400,2);
  ++bad.replacement->account_id;
  assert(!r.correct(b.scope,7,a.order,bad) && r.position(Direction::Long).today==4);
  Risk overflow(b,{1,UINT64_MAX,0,0,Rule::Explicit},1,1);
  assert(overflow.frozen() && !a.reserve(overflow));
  Risk no_space(b,{},1,0);
  assert(no_space.frozen() && !a.reserve(no_space));
}

void thirty_five_fills() {
  auto b=binding();
  Risk r(b,{4,31,0,0,Rule::TodayFirst},3,35);
  RequestData a{b.scope,Side::Sell,Offset::Close,1,35};
  assert(a.reserve(r) && r.apply(a.report(Kind::Accepted,2)));
  assert(!r.can_reserve(b.scope,Side::Buy,Offset::Open,1));
  for (U i=1;i<=35;++i) {
    auto t=a.report(Kind::Fill,i+2,1);
    assert(r.apply(t) && r.apply(t));
    auto bkt=r.position(Direction::Long);
    assert(bkt.today==(i>=4 ? 0 : 4-i) && bkt.today+bkt.yesterday==35-i);
    assert(!bkt.available() && bkt.frozen_today+bkt.frozen_yesterday==35-i);
  }
  assert(!r.frozen());
}

void competing_closes() {
  constexpr U lanes=64,rounds=64,n=lanes*rounds;
  const auto b=binding();
  std::array<Scope,lanes> scopes;
  for (U i=0;i<lanes;++i) {
    scopes[i]=b.scope;
    scopes[i].partition_key+=i;
    scopes[i].feed_partition+=i;
  }
  Risk risk(b,{n/2,n/2,0,0},n+2,n+2,std::span(scopes).subspan(1));
  const auto close=[&](U id) {
    return RequestData{scopes[(id-1)%lanes],Side::Sell,
                       id%2 ? Offset::CloseToday : Offset::CloseYesterday,id,1};
  };
  for (U i=1;i<=n;++i) assert(close(i).reserve(risk));
  auto& inventory=risk.position(Direction::Long);
  assert(!inventory.available() && !close(n+1).reserve(risk) && !close(n+2).reserve(risk));
  auto a=close(1),z=close(2);
  assert(risk.apply(a.report(Kind::Accepted,2)) && risk.apply(a.report(Kind::Cancelled,3,1)));
  assert(risk.apply(z.report(Kind::Rejected,2)) && !inventory.available());
  assert(!risk.confirm(z.scope,7,1,{103,0,3,true,true}));
  assert(risk.confirm(a.scope,7,1,{103,0,3,true,true}));
  assert(!close(n+2).reserve(risk) && close(n+1).reserve(risk));
  assert(risk.confirm(a.scope,7,1,{103,0,3,true,true}) && !inventory.available());
  assert(risk.confirm(z.scope,7,2,{202,0,2,true,true}) && close(n+2).reserve(risk));
  assert(!inventory.available() && !risk.frozen());
}

void interleaved_ownership() {
  const auto b=binding(Vendor::Ibkr);
  auto other=b.scope;
  ++other.producer_id;
  Risk risk(b,{},128,128,{&other,1});
  for (U i=0;i<128;++i) {
    const auto& scope=i%2 ? other : b.scope;
    const Ticket t{7,1+(i%2)*1000+i/2,90+i%2};
    assert(risk.reserve(scope,t.segment,t.order,Side::Buy,Offset::Open,1,t.issuer));
    assert(risk.owns(scope,t) && !risk.owns(i%2 ? b.scope : other,t));
    assert(!risk.owns(scope,{8,t.order,t.issuer}));
    assert(!risk.owns(scope,{7,t.order,t.issuer+1}));
    assert(risk.owns(b.scope,{7,1,90}));
  }
  assert(!risk.frozen() && risk.position(Direction::Long).pending_open==128);
}

void prefault_preserves_reservations() {
  const auto b=binding(Vendor::Fix);
  for (std::size_t warm:{0ULL,1ULL,3ULL,1000000ULL}) {
    Risk risk(b,{},3,16,{},warm);
    const auto& position=risk.position(Direction::Long);
    assert(!risk.frozen() && !position.pending_open);
    for (U i=1;i<=3;++i) {
      const Ticket ticket{7,i,123};
      assert(!risk.owns(b.scope,ticket));
      assert(risk.reserve(b.scope,7,i,Side::Buy,Offset::Open,4,123));
      assert(risk.owns(b.scope,ticket) && !risk.owns(b.scope,{7,i,234}));
      assert(!risk.reserve(b.scope,7,i,Side::Buy,Offset::Open,4,123));
      assert(position.pending_open==4*i);
    }
    assert(!risk.can_reserve(b.scope,Side::Buy,Offset::Open,1));
    assert(!risk.frozen() && position.pending_open==12);
  }
}

// Keep both books alive to avoid page reuse between measurements. The
// allocator and operating system control fault counts, never pass/fail.
void reservation_first_write() {
  constexpr U n=4000;
  const auto b=binding(Vendor::Fix);
  Risk cold(b,{},n,4*n),prepared(b,{},n,4*n,{},n);
  const auto faults=[]() -> long {
#if defined(__linux__) || defined(__APPLE__)
    rusage usage{};
#if defined(__linux__)
    constexpr auto target=RUSAGE_THREAD;
#else
    constexpr auto target=RUSAGE_SELF;
#endif
    if (!getrusage(target,&usage)) return usage.ru_minflt;
#endif
    return -1;
  };
  const auto exercise=[&](Risk& risk) {
    const auto start=faults();
    for (U i=1;i<=n;++i)
      assert(risk.reserve(b.scope,7,i,Side::Buy,Offset::Open,4,123));
    const auto end=faults();
    assert(!risk.frozen() && risk.position(Direction::Long).pending_open==4*n);
    assert(!risk.can_reserve(b.scope,Side::Buy,Offset::Open,1));
    for (U i=1;i<=n;++i) assert(risk.owns(b.scope,{7,i,123}));
    return start>=0 && end>=start ? end-start : -1L;
  };
  const auto baseline=exercise(cold);
  const auto warmed=exercise(prepared);
  if (baseline>=0 && warmed>=0)
    std::printf("reservation_samples=%zu cold_minor=%ld prepared_minor=%ld\n",
                size_t(n),baseline,warmed);
}

void tap_net_inventory() {
  const auto b=binding(Vendor::Tap);
  const Risk::Initial initial{0,0,1,2,Rule::NetYesterdayFirst};
  Risk r(b,initial,8,32);
  assert(!r.frozen());
  const auto longs=[&]{return r.position(Direction::Long);};
  const auto shorts=[&]{return r.position(Direction::Short);};
  RequestData buy{b.scope,Side::Buy,Offset::Net,1,4};
  RequestData sell{b.scope,Side::Sell,Offset::Net,2,2};
  Risk gross(b,{},8,32);
  assert(!buy.reserve(gross));
  for (auto offset:{Offset::Open,Offset::Close,Offset::CloseToday,Offset::CloseYesterday})
    assert(!r.can_reserve(b.scope,Side::Buy,offset,1));
  assert(Risk(binding(),initial,8,32).frozen());
  assert(Risk(b,{1,0,0,2,Rule::NetYesterdayFirst},8,32).frozen());
  Risk max(b,{0,UINT64_MAX,0,0,Rule::NetYesterdayFirst},8,32);
  assert(!max.frozen() && !buy.reserve(max) && !max.frozen());
  Risk high(b,{UINT64_MAX,0,0,0,Rule::NetYesterdayFirst},8,32);
  assert(sell.reserve(high));
  assert(high.apply(sell.report(Kind::Accepted,2)));
  assert(high.apply(sell.report(Kind::Fill,3,2)));
  assert(!high.can_reserve(b.scope,Side::Buy,Offset::Net,1) && !high.frozen());
  assert(buy.reserve(r) && sell.reserve(r));
  assert((shorts()==Risk::Buckets{1,2,1,2,2}) && longs().pending_open==1);
  assert(r.apply(buy.report(Kind::Accepted,2)) && r.apply(sell.report(Kind::Accepted,3)));
  auto first=buy.report(Kind::Fill,4,2);
  assert(r.apply(first) && r.apply(first));
  assert((shorts()==Risk::Buckets{1,0,1,0,2}) && longs().pending_open==1);
  // The sell arrives before the rest of the buy. Reassign the outstanding
  // buy to the newly opened shorts without creating simultaneous holdings.
  auto opposite=sell.report(Kind::Fill,5,2);
  assert(r.apply(opposite));
  assert((shorts()==Risk::Buckets{3,0,2,0,0}) && longs()==Risk::Buckets{});
  const auto second=buy.report(Kind::Fill,6,2);
  assert(r.apply(second));
  assert((shorts()==Risk::Buckets{1}) && longs()==Risk::Buckets{});
  const auto bust=correction(opposite,900,0);
  assert(r.correct(b.scope,7,2,bust) && r.correct(b.scope,7,2,bust));
  assert((longs()==Risk::Buckets{1,0,1}) && shorts().pending_open==1);
  assert(r.correct(b.scope,7,1,correction(first,901,0)));
  assert((shorts()==Risk::Buckets{1,0,1,0,2}) && longs().pending_open==1);
  auto next=b;
  ++next.scope.trading_day;
  ++next.scope.venue_session_id;
  assert(r.rollover(next) && (shorts()==Risk::Buckets{0,1,0,1,2}));
  // Old-day correction changes the opening balance, never today's turnover.
  assert(!r.correct(next.scope,7,1,correction(second,902,4)));
  assert(r.correct(b.scope,7,1,correction(second,902,4)));
  assert((longs()==Risk::Buckets{0,1,0,1}) && shorts().pending_open==1);
  RequestData fresh{next.scope,Side::Sell,Offset::Net,3,3,8};
  assert(fresh.reserve(r) && r.apply(fresh.report(Kind::Accepted,2)));
  assert(r.apply(fresh.report(Kind::Fill,3,2)));
  assert((shorts()==Risk::Buckets{1,0,0,0,3}) && longs()==Risk::Buckets{});
  assert(r.apply(fresh.report(Kind::Cancelled,4,1)) && shorts().pending_open==3);
  assert(r.confirm(next.scope,8,3,{304,2,4,true,true}) && shorts().pending_open==2);
}

void conflicting_replay() {
  auto b=binding();
  Risk r(b,{},3,8);
  RequestData a{b.scope,Side::Buy,Offset::Open,1,5};
  assert(a.reserve(r) && r.apply(a.report(Kind::Accepted,2)));
  auto fill=a.report(Kind::Fill,3,2);
  assert(r.apply(fill) && r.apply(fill));
  ++fill.fact.lots;
  assert(!r.apply(fill) && r.frozen());
  assert(r.position(Direction::Long).today==2 && r.position(Direction::Long).pending_open==3);
  assert(!r.can_reserve(b.scope,Side::Buy,Offset::Open,1));
}
}

int main() {
  sharing_and_finality();
  capabilities_and_identity();
  assert(capabilities(Vendor::Tap).supports(Offset::Net));
  for (auto v:{Vendor::Ctp,Vendor::Fix,Vendor::Cqg,Vendor::Ibkr})
    assert(!capabilities(v).supports(Offset::Net));
  correction_and_rollover();
  crossed_day_and_exhaustion();
  correction_after_reuse();
  wrong_issuer_and_invalid_capacity();
  thirty_five_fills();
  competing_closes();
  interleaved_ownership();
  prefault_preserves_reservations();
  reservation_first_write();
  tap_net_inventory();
  conflicting_replay();
}
