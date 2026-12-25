#ifdef NDEBUG
#undef NDEBUG
#endif
#include <gtrader/execution_projection/rolling_accounts_v1.hpp>
#include <array>
#include <cassert>

namespace {
using namespace gtrader;
using Book=execution_projection::RollingAccountsV1;
using Replay=execution_projection::MemoryBusinessGroupV1::Replay;
using Side=contracts::Side;
using Line=settlement::SettlementExecutionLineV1;
using U=std::uint64_t;
using I=std::int64_t;

// Synthetic handoff data isolate the financial rules from archive verification.
// 0.05 currency units per tick * 2 units per lot = 10 minor units.
constexpr Book::Mark mark{{3,4,1,5,1,{5,2},{1,0},{2,0}},105};

Line trade(U id,Side side,U n,I price) {
  execution::TradeReportV1 f{};
  f.envelope.tenant_id=1;
  f.envelope.producer_id=6;
  f.envelope.partition_key=7;
  f.envelope.event_id=id;
  f.account_id=2;
  f.venue_id=3;
  f.instrument_id=4;
  f.venue_session_id=8;
  f.order_revision=1;
  f.order_id=f.execution_id=id;
  f.side=side;
  f.quantity_lots=n;
  f.price_ticks=price;
  return {f,9,n,price,{}};
}

Line corrected(U id,U lots,I price) {
  auto line=trade(id,Side::Buy,9,200);
  execution::ExecutionCorrectionV2 change{100+id,1,3,12,1,1,id,id,
      {1,3,8,id},0,1,execution::CorrectionKindV2::Reverse,
      {1,12,7,1,100+id},{1,6,7,9,id},{}};
  if (lots) {
    change.kind=execution::CorrectionKindV2::Replace;
    change.replacement=contracts::ReplacementTradeV2{2,4,Side::Buy,id,1,lots,price};
  }
  assert(settlement::apply_settlement_correction_v1(line,change));
  return line;
}

Replay::Projection batch(U generation,U day,std::vector<Line> lines,U working=0) {
  auto cut=std::make_unique<Replay::JointHandoff>();
  const runtime::ReplayScopeV1 scope{1,11,generation,1};
  cut->origin.cut.scope=scope;
  cut->trading_day=day;
  cut->projection_version=2;
  cut->lines=std::move(lines);
  Replay::Cash cash{};
  cash.working_lots=working;
  for (const auto& line:cut->lines) cash.filled_lots+=line.effective_lots;
  cut->accounts.push_back({{scope,2,{5,1,"CNY",2},10000,100,3},cash,0});
  return {std::move(cut),{},{}};
}

void accounting() {
  Book book;
  std::array marks{mark};
  const auto first=batch(1,10,{corrected(1,2,100),corrected(2,0,0),trade(3,Side::Buy,1,110)});
  assert(book.apply(first,marks));
  // Open 2 @100, 1 @110. Mark 105 gives +100 -50.
  const Book::Account opened{10000,0,50,9,300,0,0,9991,10041,9741,3,0};
  assert(book.accounts().at(2)==opened && book.open_layers()==2);
  assert(!book.apply(first,marks));
  assert(!book.apply(batch(2,9,{}),marks));
  assert(!book.apply(batch(2,10,{}),{}));
  assert(book.accounts().at(2)==opened);
  marks[0].price_ticks=90;
  assert(book.apply(batch(2,10,{}),marks));
  assert(book.accounts().at(2).unrealized==-400 && book.accounts().at(2).commission==9);

  const auto partial=batch(3,11,{trade(4,Side::Sell,2,120)});
  assert(book.apply(partial,marks));
  const Book::Account remaining{10000,400,-200,15,100,0,0,10385,10185,10085,3,2};
  assert(book.accounts().at(2)==remaining);
  // Sell two more: realize -100 on last long and open one short.
  assert(book.apply(batch(4,12,{trade(5,Side::Sell,2,100)}),marks));
  assert(book.position(2,3,4)==-1);
  const Book::Account shorted{10000,300,100,21,100,0,0,10279,10379,10279,4,3};
  assert(book.accounts().at(2)==shorted && book.open_layers()==1);
  assert(book.apply(batch(5,13,{trade(6,Side::Buy,1,105)}),marks));
  assert(book.position(2,3,4)==0);
  const Book::Account flat{10000,250,0,24,0,0,0,10226,10226,10226,4,4};
  assert(book.accounts().at(2)==flat && book.open_layers()==0);
}

void separate_books() {
  Book book;
  auto marks=std::array{mark,mark};
  marks[1].instrument.venue_id=17;
  auto snapshot=batch(1,1,{trade(1,Side::Buy,2,100),trade(2,Side::Sell,1,100),
                            trade(3,Side::Sell,1,110)});
  auto cut=std::make_unique<Replay::JointHandoff>(*snapshot.cut);
  cut->lines[1].original.venue_id=17;
  cut->lines[2].original.account_id=12;
  cut->accounts.front().cash.filled_lots=3;
  auto other=cut->accounts.front();
  other.terms.account=12;
  other.cash.filled_lots=1;
  cut->accounts.push_back(other);
  snapshot.cut=std::move(cut);
  assert(book.apply(snapshot,marks));
  assert(book.position(2,3,4)==2 && book.position(2,17,4)==-1);
  assert(book.position(12,3,4)==-1 && !book.position(77,3,4));
  const auto& a=book.accounts().at(2);
  const auto& b=book.accounts().at(12);
  assert(a.realized==0 && a.unrealized==50 && a.used_margin==300 && a.commission==9);
  assert(b.realized==0 && b.unrealized==50 && b.used_margin==100 && b.commission==3);
  assert(!book.apply(batch(2,2,{}),marks)); // missing second account
}

void provisional() {
  Book book;
  const std::array marks{mark};
  const auto pending=batch(1,10,{trade(1,Side::Buy,1,105)},2);
  assert(!book.apply(pending,marks) && book.accounts().empty());
  auto shadow=book;
  assert(shadow.preview(pending,marks));
  assert(!shadow.preview(pending,marks));
  assert(shadow.preview(batch(2,11,{},1),marks));
  const Book::Account frozen{10000,0,0,3,100,300,9,9997,9997,9588,1,0};
  assert(shadow.accounts().at(2)==frozen);
  assert(!shadow.apply(batch(3,12,{}),marks));
  assert(shadow.accounts().at(2)==frozen && book.accounts().empty());
}

void joint() {
  Book book;
  const std::array marks{mark};
  const auto a=batch(1,10,{trade(1,Side::Buy,1,100),trade(2,Side::Sell,1,110)});
  const auto b=batch(2,11,{trade(3,Side::Buy,1,120),corrected(4,0,0)});
  const std::array cuts{&a,&b};
  using Index=std::pair<U,U>;
  const std::array order{Index{1,0},Index{0,0},Index{0,1},Index{1,1}};
  assert(!book.apply_ordered(cuts,marks,std::span(order).first(3)));
  auto bad=order;
  bad[3]={0,1};
  assert(!book.apply_ordered(cuts,marks,bad));
  bad[3]={2,0};
  assert(!book.apply_ordered(cuts,marks,bad));
  bad=order;
  std::swap(bad[1],bad[2]);
  assert(!book.apply_ordered(cuts,marks,bad));
  assert(!book.apply_ordered(std::array{&b,&a},marks,order));
  assert(book.accounts().empty());
  assert(book.apply_ordered(cuts,marks,order));
  // The later generation opened first. Close 120 at 110, leave 100 marked at 105.
  const Book::Account result{10000,-100,50,9,100,0,0,9891,9941,9841,2,1};
  assert(book.accounts().at(2)==result);
  assert(!book.apply_ordered(cuts,marks,order) && book.accounts().at(2)==result);
}

void limits() {
  Book book(1);
  std::array marks{mark};
  assert(!book.apply(batch(1,1,{trade(1,Side::Buy,1,100),trade(2,Side::Buy,1,101)}),marks));
  const auto pair=batch(1,1,{trade(1,Side::Buy,1,100),trade(2,Side::Buy,1,100)});
  assert(!book.apply(pair,std::array{mark,mark}));
  marks[0].price_ticks=INT64_MAX;
  assert(!book.apply(pair,marks));
  marks[0]=mark;
  marks[0].instrument.price_tick={1,4};
  assert(!book.apply(pair,marks)); // fractional minor unit
  assert(book.accounts().empty());
  marks[0]=mark;
  assert(book.apply(pair,marks) && book.open_layers()==1);
  const auto before=book.accounts();
  marks[0].instrument.revision++;
  assert(!book.apply(batch(2,2,{}),marks));
  assert(book.accounts()==before);
}
}

int main() {
  accounting();
  separate_books();
  provisional();
  joint();
  limits();
}
