#ifdef NDEBUG
#undef NDEBUG
#endif
#include <gtrader/strategy_sim/in_memory_quote_evaluator_v1.hpp>

#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>

namespace gtrader::test {
extern thread_local bool count_owner_allocations;
extern thread_local std::size_t owner_allocations,owner_deallocations,owner_allocated_bytes;
}

namespace {
using namespace gtrader;
using namespace strategy_sim;
using Word=std::uint64_t;
using Side=contracts::Side;
using Status=QuoteDecisionStatusV1;
using Reason=QuoteDecisionReasonV1;
using Book=NormalizedTopOfBookV1;
using Evaluator=InMemoryQuoteEvaluatorV1;

constexpr Word count=257;
constexpr Word high=Word{1}<<48;
constexpr std::int64_t limit=high+101;
constexpr QuoteSourceV1 source{1,20,3,7};
const contracts::MarketReferenceV1 reference{
    {1,1,"USD",2},{2,8,"America/New_York"},
    {1,10,300,1},{7,99,1,1,2,{1,2},{1,0},{100,0}}};

StrategyIntentConfigV1 config(Side side) {
  return {source,10,300,7,99,side,limit,high+4,UINT64_MAX-count,count,10};
}

Book book(Word sequence) {
  // Straddle the threshold, touch it on either side, then cross it.
  constexpr std::array bid{-1,-1,0,-2,1},ask{1,0,1,-1,2};
  const auto time=high+sequence*10;
  return {source,sequence,7,99,time,time+2,
          {2,8,sequence<=count/2 ? 20240229U : 20240301U},
          limit+bid[sequence%5],limit+ask[sequence%5],high+sequence,UINT64_MAX-sequence};
}

// Independent expectations for all five price pairs, including the exact
// boundary. Verify every intent field without deriving it from a prior reply.
void check(const QuoteDecisionV1& d,Side side,Word sequence,bool replay) {
  const auto pair=sequence%5;
  const bool signal=side==Side::Buy ? pair==1 || pair==3 : pair==2 || pair==4;
  assert(d.reason==Reason::None && d.intent.has_value()==signal);
  if (!signal) {
    assert(d.status==(replay ? Status::ReplayNoSignal : Status::NoSignal));
    return;
  }
  assert(d.status==(replay ? Status::ReplayCandidate : Status::Candidate));
  const auto& i=*d.intent;
  assert(i.intent_id==UINT64_MAX-(count-sequence) && i.tenant_id==1 &&
         i.account_id==10 && i.book_id==300 && i.venue_id==7 && i.instrument_id==99 &&
         i.side==side && i.limit_price_ticks==limit && i.open_quantity_lots==high+4 &&
         !i.risk_admission_token);
}

void begin_probe() {
  test::owner_allocated_bytes=test::owner_allocations=test::owner_deallocations=0;
  test::count_owner_allocations=true;
}

void end_no_allocations() {
  test::count_owner_allocations=false;
  assert(!test::owner_allocations && !test::owner_deallocations);
}

void reject(Evaluator e,const Book& q,Word now,Reason reason) {
  const auto before=e.seen_count();
  const auto d=e.evaluate(q,now);
  assert(d.status==Status::Unavailable && d.reason==reason && !d.intent);
  assert(!e.healthy() && e.seen_count()==before);
  assert(e.evaluate(book(1),high+15).reason==Reason::Locked);
}

void conflicts(const Evaluator& history,Word sequence) {
  // Even invalid changes to a previously seen quote must report Conflict
  // before any fresh-quote validation. Every copy locks independently.
  using Change=void (*)(Book&);
  constexpr Change changes[]{
    [](Book& q){ ++q.source.tenant; },[](Book& q){ ++q.source.feed; },
    [](Book& q){ ++q.source.partition; },[](Book& q){ ++q.source.epoch; },
    [](Book& q){ q.sequence=q.sequence==1 ? 2 : 1; },
    [](Book& q){ ++q.venue; },[](Book& q){ ++q.instrument; },
    [](Book& q){ ++q.exchange_time_ns; },[](Book& q){ ++q.receive_time_ns; },
    [](Book& q){ ++q.trading_day.calendar_id; },
    [](Book& q){ ++q.trading_day.calendar_revision; },
    [](Book& q){ q.trading_day.yyyymmdd=20240302; },
    [](Book& q){ --q.bid_ticks; },[](Book& q){ ++q.ask_ticks; },
    [](Book& q){ ++q.bid_lots; },[](Book& q){ --q.ask_lots; }
  };
  for (auto change:changes) {
    auto q=book(sequence);
    change(q);
    reject(history,q,0,Reason::Conflict);
  }
}

void exercise(Side side,bool fixed) {
  Evaluator e(config(side),reference);
  assert(e.healthy() && !e.seen_count() && e.reference()==reference);
  if (fixed) {
    begin_probe();
    assert(e.preallocate_history());
    test::count_owner_allocations=false;
    assert(test::owner_allocations==1 && test::owner_allocated_bytes==count*56);
    begin_probe();
  }
  for (Word seq=1;seq<=count;++seq) {
    const auto q=book(seq);
    check(e.evaluate(q,q.receive_time_ns+10),side,seq,false);
    check(e.evaluate(book(1),0),side,1,true);
    assert(e.healthy() && e.seen_count()==seq);
  }
  if (fixed) end_no_allocations();
  begin_probe();
  for (Word seq=count;seq;--seq)
    check(e.evaluate(book(seq),UINT64_MAX),side,seq,true);
  end_no_allocations();
  assert(e.healthy() && e.seen_count()==count);
  for (Word seq:{Word{1},count/2,count}) conflicts(e,seq);
  reject(e,book(count+1),0,Reason::RangeExceeded);
  assert(e.healthy() && !e.preallocate_history() && !e.healthy());
}

void copied_history(bool fixed) {
  Evaluator e(config(Side::Buy),reference);
  if (fixed) assert(e.preallocate_history());
  const auto first=book(1),second=book(2);
  check(e.evaluate(first,first.receive_time_ns),Side::Buy,1,false);
  auto copy=e;
  if (fixed) begin_probe();
  check(copy.evaluate(first,0),Side::Buy,1,true);
  const auto next=copy.evaluate(second,second.receive_time_ns);
  if (fixed) end_no_allocations();
  // Vector copies may retain only the occupied records. A fixed copy
  // without spare capacity must lock instead of allocating on demand.
  if (fixed && next.reason==Reason::RangeExceeded) {
    assert(!copy.healthy() && copy.seen_count()==1 && !next.intent);
  } else {
    check(next,Side::Buy,2,false);
    assert(copy.healthy() && copy.seen_count()==2);
  }
  assert(e.healthy() && e.seen_count()==1);
  check(e.evaluate(second,second.receive_time_ns),Side::Buy,2,false);
}

void validation_order() {
  auto invalid=config(Side::Buy);
  ++invalid.intent_id_base;
  assert(Evaluator(invalid,{}).evaluate({},0).reason==Reason::InvalidConfig);
  assert(Evaluator(config(Side::Buy),{}).evaluate({},0).reason==Reason::InvalidReference);
  Evaluator e(config(Side::Buy),reference);
  const auto first=book(1);
  check(e.evaluate(first,first.receive_time_ns),Side::Buy,1,false);
  Book q{};
  reject(e,q,0,Reason::RangeExceeded);
  q.sequence=3;
  reject(e,q,0,Reason::Gap);
  q.sequence=2;
  reject(e,q,0,Reason::SourceMismatch);
  q.source=source; q.venue=7; q.instrument=99;
  reject(e,q,0,Reason::InvalidTradingDay);
  q.trading_day=first.trading_day;
  reject(e,q,0,Reason::InvalidBook);
  q=book(2);
  q.exchange_time_ns=first.exchange_time_ns-1;
  reject(e,q,q.receive_time_ns+11,Reason::Stale);
  reject(e,q,q.receive_time_ns,Reason::TimeRegression);
  q.exchange_time_ns=first.exchange_time_ns;
  q.receive_time_ns=first.receive_time_ns-1;
  reject(e,q,q.receive_time_ns,Reason::TimeRegression);
  q.receive_time_ns=first.receive_time_ns;
  check(e.evaluate(q,q.receive_time_ns),Side::Buy,2,false);
}
} // namespace

int main() {
  for (bool fixed:{false,true}) {
    exercise(Side::Buy,fixed);
    exercise(Side::Sell,fixed);
    copied_history(fixed);
  }
  validation_order();
}
