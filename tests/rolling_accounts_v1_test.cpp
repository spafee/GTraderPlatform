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

void daily() {
  Book book;
  using Index=std::pair<U,U>;
  auto settle=[&](U day,U generation,Book::Tariff tariff,
                  std::vector<Line> events,I price,Book::Rounding rounding=Book::Rounding::HalfUp,
                  U protected_today=0) {
    auto p=batch(generation,day,std::move(events));
    auto snapshot=std::make_unique<Replay::JointHandoff>(*p.cut);
    auto& t=snapshot->accounts.front().terms;
    t.margin_per_lot=tariff.risk_margin;
    t.fee_per_lot=tariff.reserve_fee();
    p.cut=std::move(snapshot);
    std::vector<Index> order;
    for (U i=0;i<p.cut->lines.size();++i) order.emplace_back(0,i);
    auto close=mark;
    close.price_ticks=price;
    return book.settle_day(std::array{&p},std::array{close},order,
                           {tariff,201,2,rounding},protected_today);
  };
  Book::Tariff first{9,2,10,100,110,3,7,5};
  assert(settle(10,1,first,{trade(1,Side::Buy,1,100),trade(2,Side::Buy,1,100)},105));
  auto s=*book.statement();
  assert(s.opening==10000 && s.prior_lots==0 && s.opened==2 && !s.close_today &&
         !s.close_yesterday && s.position==2 && s.mtm_pnl==100 && s.commission==6 &&
         s.used_margin==201 && s.balance==10094 && s.available==9893);
  assert(book.accounts().at(2).unrealized==0 && book.open_layers()==1);
  assert(!settle(10,2,first,{},105)); // no second mark for the same day
  Book::Tariff second{10,2,11,110,120,4,8,6};
  auto lines=std::vector{trade(1,Side::Sell,1,110),trade(2,Side::Buy,1,110),
                         trade(3,Side::Sell,1,110),trade(4,Side::Sell,1,110),
                         trade(5,Side::Sell,1,110)};
  auto missing=second;
  missing.close_yesterday.reset();
  assert(!settle(11,2,missing,lines,103));
  assert(*book.statement()==s); // absent approval cannot mutate day one
  assert(settle(11,2,second,lines,103,Book::Rounding::HalfEven));
  s=*book.statement();
  // Marked 105 is yesterday's cost, not the original 100. The two old
  // closes earn 100, one same-day close is flat, and a new short earns 70.
  assert(s.opening==10094 && s.prior_lots==2 && s.prior_ticks==105 &&
         s.opened==2 && s.close_yesterday==2 && s.close_today==1 && s.position==-1 &&
         s.commission==28 && s.closed_pnl==100 && s.mtm_pnl==70 &&
         s.used_margin==100 && s.balance==10236 && s.available==10136);
  assert(book.accounts().at(2).unrealized==0);
  Book::Tariff third{11,2,12,108,150,8,7,6};
  assert(settle(12,3,third,{},108));
  s=*book.statement();
  assert(s.position==-1 && s.mtm_pnl==-50 && s.balance==10186 && s.commission==0 &&
         s.used_margin==101);
  assert(!book.apply(batch(4,13,{}),std::array{mark}));

  // The manager's aggregate proof is limited to fixed-price long FIFO.
  // A mixed short ledger is never relabelled as a supported one.
  const auto half_up=Book::Rounding::HalfUp,half_even=Book::Rounding::HalfEven;
  const Book::RevisionDay short_side{3,11,{third,201,2,half_up},120};
  assert(!book.revised(0,std::array{short_side}));

  book=Book{};
  assert(settle(10,1,first,{trade(1,Side::Buy,1,100),trade(2,Side::Buy,1,100)},105));
  assert(settle(11,2,second,{trade(1,Side::Sell,1,110)},103,half_even));
  const auto original=book.accounts().at(2);
  assert(original.balance==10118 && book.revision()==0);
  // A signed adjustment to day one changes only its closing margin. On
  // day two the additional lots earn exactly one day's mark difference.
  std::array quantity{Book::RevisionDay{1,9,{first,201,2,half_up},105,2},
                      Book::RevisionDay{2,10,{second,201,2,half_even},103}};
  const auto more=book.revised(0,quantity);
  assert(more && more->position(2,3,4)==3 && more->open_layers()==1);
  const auto& start=more->closings().front().row;
  const auto& tip=*more->statement();
  assert(start.balance==10094 && start.commission==6 && start.opened==2 &&
         start.position==4 && start.used_margin==402 && start.adjustment==2);
  assert(tip.prior_lots==4 && tip.close_yesterday==1 && tip.mtm_pnl==-60 &&
         tip.balance==10078 && tip.used_margin==302 && tip.available==9776 &&
         tip.position==3 && !tip.adjustment);
  quantity[1].adjustment=1;
  assert(!more->revised(1,quantity)); // first day only
  quantity[1].adjustment=0;
  quantity[0].adjustment=-4;
  assert(!more->revised(1,quantity)); // the actual prior close would go short
  quantity[0].adjustment=-3;
  const auto fewer=more->revised(1,quantity);
  assert(fewer && !fewer->open_layers() && fewer->position(2,3,4)==0 &&
         fewer->closings().front().row.adjustment==-1 && !fewer->statement()->used_margin);
  quantity[0].adjustment=1;
  const auto restored=fewer->revised(2,quantity);
  assert(restored && restored->accounts().at(2)==original && restored->position(2,3,4)==1);
  for (auto bad:{INT64_MIN,INT64_MAX,Book::position_limit,-Book::position_limit}) {
    quantity[0].adjustment=bad;
    assert(!book.revised(0,quantity));
  }
  auto changed=first;
  changed.version=19;
  changed.open_fee=5;
  const std::array updates{Book::RevisionDay{1,9,{changed,201,2,half_up},108},
                           Book::RevisionDay{2,10,{second,201,2,half_even},103}};
  const auto corrected=book.revised(0,updates);
  assert(corrected && corrected->revision()==1 && book.accounts().at(2)==original);
  const auto ledger=corrected->closings();
  assert(ledger.size()==2 && ledger[0].row.balance==10150 && ledger[0].row.commission==10);
  const auto& final=ledger[1].row;
  assert(final.opening==10150 && final.prior_ticks==108 && final.closed_pnl==20 &&
         final.mtm_pnl==-50 && final.balance==10114 && final.available==10014);
  const Book::Account fixed{10150,-30,0,6,100,0,0,10114,10114,10014,2,1};
  assert(corrected->accounts().at(2)==fixed && !corrected->revised(0,updates));
  for (U i=0;i<9;++i) {
    auto bad=updates;
    switch (i) {
    case 0: ++bad[0].through; break;
    case 1: ++bad[1].mark_ticks; break;
    case 2: ++bad[0].previous_version; break;
    case 3: ++bad[0].terms.tariff.fill_ticks; break;
    case 4: ++bad[1].terms.tariff.version; break;
    case 5: bad[0].mark_ticks=INT64_MAX; break;
    case 6: bad[0].terms.tariff.open_fee=INT64_MAX/2+1; break;
    case 7: ++bad[0].terms.tariff.account; break;
    case 8: bad[0].terms.denominator=0; break;
    }
    assert(!book.revised(0,bad) && book.accounts().at(2)==original);
  }
  assert(!book.revised(0,std::span(updates).first(1)));
  book=*corrected;
  // Revalue the tip itself. The next close must use that new cost, not 103.
  auto fix=updates[1];
  fix.mark_ticks=101;
  const auto second_edit=book.revised(1,std::array{fix});
  assert(second_edit && second_edit->statement()->balance==10094);
  book=*second_edit;
  assert(settle(12,3,third,{trade(1,Side::Sell,1,108)},104));
  assert(book.statement()->closed_pnl==70 && book.statement()->balance==10158 &&
         book.statement()->position==0 && book.revision()==2);
  auto third_edit=short_side;
  third_edit.terms.tariff.close_yesterday.reset();
  assert(!book.revised(2,std::array{third_edit}));
  third_edit.terms.tariff.close_yesterday=3;
  const auto flat=book.revised(2,std::array{third_edit});
  assert(flat && flat->statement()->balance==10161 && flat->open_layers()==0);
  book=*flat;
  third.day=13;
  ++third.version;
  assert(settle(13,4,third,{},109));
  assert(book.statement()->prior_ticks==120 && book.statement()->opening==10161 &&
         book.statement()->balance==10161 && !book.statement()->commission);
  // Re-open a flat ledger from adjustment only. A sell already executed as
  // close-today must retain its fee and cost despite the new prior lots.
  const auto revived=book.revised(3,std::array{
      Book::RevisionDay{4,third.version,{third,201,2,half_up},109,4}});
  assert(revived && revived->statement()->position==4 && revived->statement()->balance==10161 &&
         revived->statement()->commission==0 && revived->open_layers()==1);
  book=*revived;
  ++third.day;
  ++third.version;
  assert(settle(14,5,third,{trade(1,Side::Buy,1,108),trade(2,Side::Sell,1,108)},
                110,half_up,1));
  assert(book.statement()->position==4 && book.statement()->prior_lots==4 &&
         !book.statement()->close_yesterday && book.statement()->close_today==1 &&
         book.statement()->used_margin==402 && book.statement()->commission==15 &&
         book.statement()->closed_pnl==0 && book.statement()->mtm_pnl==40);
  ++third.day;
  ++third.version;
  assert(settle(15,6,third,{trade(1,Side::Sell,1,108),trade(2,Side::Sell,1,108)},110));
  assert(book.accounts().at(2).closed_lots>book.accounts().at(2).opened_lots &&
         book.statement()->position==2 && book.statement()->used_margin==201);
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
  daily();
}
