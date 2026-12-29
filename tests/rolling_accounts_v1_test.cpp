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
  {
    book=Book(999,Book::maximum_history);
    std::vector<Book::RevisionDay> chain;
    for (U i=0;i<514;++i) {
      auto t=first;
      t.day+=i;
      t.version+=i;
      assert(settle(t.day,i+1,t,{},105));
      chain.push_back({i+1,t.version,{t,201,2,Book::Rounding::HalfUp},I(i?105:106)});
    }
    const auto amended=book.revised(0,chain);
    assert(amended && amended->revision()==1 && book.revision()==0);
    chain.erase(chain.begin()+500);
    assert(!book.revised(0,chain));
    book=Book{};
  }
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

  // Short overnight inventory loses another 120 when the mark rises.
  // Closed trades, fees and margin on the previous date stay unchanged.
  const auto half_up=Book::Rounding::HalfUp,half_even=Book::Rounding::HalfEven;
  const Book::RevisionDay short_side{3,11,{third,201,2,half_up},120};
  const auto short_mark=book.revised(0,std::array{short_side});
  assert(short_mark && short_mark->statement()->position==-1 &&
         short_mark->statement()->mtm_pnl==-170 && short_mark->statement()->balance==10066 &&
         short_mark->position(2,3,4)==-1 && short_mark->statement()->available==9965);

  const std::array cross{Book::RevisionDay{2,10,{second,201,2,half_even},104},
                         Book::RevisionDay{3,11,{third,201,2,half_up},108}};
  const auto flipped=book.revised(0,cross);
  assert(flipped && flipped->closings()[1].row.closed_pnl==100 &&
         flipped->closings()[1].row.mtm_pnl==60 && flipped->statement()->mtm_pnl==-40 &&
         flipped->statement()->balance==10186 && flipped->position(2,3,4)==-1);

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

// Price and quantity corrections change shared capital once. Actual executions
// at distinct prices survive a two-day, multi-key history recomputation.
void portfolio() {
  using End=Book::DayEnd;
  using Edit=Book::RevisionDay;
  const auto mode=Book::Rounding::HalfEven;
  const std::array first{
      End{{10,2,10,100,100,3,7,5,3,4},100,1,mode},
      End{{20,2,10,200,120,4,9,8,17,8},50,1,mode},
      End{{30,12,10,99,90,1,3,2,3,4},75,1,mode}};
  auto second=first;
  for (auto& e:second) { ++e.tariff.day; ++e.tariff.version; }
  auto leg=[](U id,U index,Side side,U n,I price) {
    auto line=trade(id,side,n,price);
    if (index==1) {
      line.original.venue_id=17;
      line.original.instrument_id=8;
    }
    if (index==2) line.original.account_id=12;
    return line;
  };
  auto close=[](Book& book,U day,std::vector<Line> lines,const std::array<End,3>& ends,
                I first_mark,I second_mark) {
    auto p=batch(day,day,std::move(lines));
    auto cut=std::make_unique<Replay::JointHandoff>(*p.cut);
    U other=0;
    std::vector<std::pair<U,U>> order;
    for (const auto& line:cut->lines) {
      order.emplace_back(0,order.size());
      if (line.original.account_id==12) other+=line.effective_lots;
    }
    auto& a=cut->accounts.front();
    a.terms.margin_per_lot=120;
    a.terms.fee_per_lot=9;
    a.cash.filled_lots-=other;
    auto b=a;
    b.terms.account=12;
    b.terms.margin_per_lot=90;
    b.terms.fee_per_lot=3;
    b.cash.filled_lots=other;
    cut->accounts.push_back(b);
    p.cut=std::move(cut);
    std::array marks{mark,mark};
    marks[0].price_ticks=first_mark;
    marks[1].instrument.venue_id=17;
    marks[1].instrument.instrument_id=8;
    marks[1].price_ticks=second_mark;
    return book.settle_day(std::array{&p},marks,order,ends);
  };
  Book book;
  const std::vector day_one{leg(1,0,Side::Buy,3,100),leg(2,2,Side::Buy,4,99),
                            leg(3,1,Side::Buy,2,200),leg(4,0,Side::Buy,2,102)};
  auto bad=first;
  bad[1]=first[0];
  assert(!close(book,10,day_one,bad,105,199) && !book.daily_size());
  assert(close(book,10,day_one,first,105,199) && book.daily_size()==3 &&
         !book.statement() && book.closings().empty());
  assert(book.accounts().at(2).available==9567 && book.accounts().at(12).available==9936);
  const std::vector day_two{leg(5,0,Side::Sell,4,110),leg(6,0,Side::Buy,2,109),
                            leg(7,1,Side::Sell,1,198),leg(8,2,Side::Sell,2,108),
                            leg(9,0,Side::Sell,2,111)};
  assert(close(book,11,day_two,second,108,197));
  const auto a=book.statement({2,3,4}).value();
  assert(a.opening==10167 && a.balance==10361 && a.available==10211 && a.closed_pnl==280 &&
         a.mtm_pnl==-10 && a.commission==38 && a.close_yesterday==5 && a.close_today==1);
  assert(book.statement({2,17,8})->commission==8 && book.accounts().at(12).available==10202);
  const std::array changes{Edit{10,10,first[0],106,2},Edit{11,11,second[0],108},
                           Edit{10,30,first[2],106},Edit{11,31,second[2],108}};
  assert(!book.revised(0,std::span(changes).first(2))); // conflicting mark across accounts
  const auto amended=book.revised(0,changes);
  assert(amended && amended->accounts().at(2).available==10051 &&
         amended->accounts().at(12).available==10202 && amended->position(2,3,4)==3 &&
         amended->position(2,17,8)==1 && amended->statement({2,17,8})->opening==10217);
  const auto corrected=amended->statement({2,3,4}).value();
  assert(corrected.close_yesterday==5 && corrected.close_today==1 &&
         corrected.closed_pnl==230 && corrected.mtm_pnl==30 && corrected.balance==10401);
  auto broken=changes;
  broken[0].adjustment=-1;
  assert(!book.revised(0,broken) && book.accounts().at(2).balance==10361);
  auto excess=changes;
  excess[3].through=7;
  assert(!book.revised(0,excess));
}

void protected_multi_lot() {
  Book book;
  auto close=[&](U day,std::vector<Line> lines,U guarded) {
    auto p=batch(day,day,std::move(lines));
    std::vector<std::pair<U,U>> order;
    for (U i=0;i<p.cut->lines.size();++i) order.emplace_back(0,i);
    return book.settle_day(std::array{&p},std::array{mark},order,
        {{day,2,day,100,100,1,3,2},100,1,Book::Rounding::HalfEven},guarded);
  };
  assert(close(10,{trade(1,Side::Buy,4,100)},0));
  assert(close(11,{trade(2,Side::Buy,1,109),trade(3,Side::Buy,3,110),
                   trade(4,Side::Sell,4,112)},2));
  const auto& s=*book.statement();
  // 2 overnight at 105, then 1 today at 109 and 1 today at 110.
  assert(s.close_yesterday==2 && s.close_today==2 && s.position==4 &&
         s.commission==14 && s.closed_pnl==190 && s.mtm_pnl==-100);
}

// A short carry can be covered and reversed through zero. A reversal fact
// consumes neither commission nor inventory. Repricing both sides never
// converts an original open to an offset, even on a round trip.
void mixed_sides() {
  Book book;
  auto close=[&](U day,std::vector<Line> lines) {
    auto p=batch(day,day,std::move(lines));
    auto cut=std::make_unique<Replay::JointHandoff>(*p.cut);
    cut->accounts.front().terms.fee_per_lot=7;
    p.cut=std::move(cut);
    std::vector<std::pair<U,U>> order;
    for (U i=0;i<p.cut->lines.size();++i) order.emplace_back(0,i);
    const std::array ends{
        Book::DayEnd{{day,2,day,100,100,3,7,5,3,4},100,1,Book::Rounding::HalfEven},
        Book::DayEnd{{day,2,day,100,90,4,5,6,17,8},50,1,Book::Rounding::HalfEven}};
    auto other=mark;
    other.instrument.venue_id=17;
    other.instrument.instrument_id=8;
    return book.settle_day(std::array{&p},std::array{mark,other},order,ends);
  };
  auto long_open=trade(4,Side::Buy,4,100);
  long_open.original.venue_id=17;
  long_open.original.instrument_id=8;
  assert(close(10,{trade(1,Side::Sell,3,100),trade(2,Side::Sell,2,103),
                   corrected(3,0,0),long_open}));
  const Book::Key short_key{2,3,4},long_key{2,17,8};
  const auto first=book.statement(short_key).value();
  assert(first.position==-5 && first.opened==5 && first.commission==15 &&
         first.mtm_pnl==-190 && first.balance==9979 && first.available==9279);
  assert(close(11,{trade(5,Side::Buy,6,98),trade(6,Side::Sell,2,100),corrected(7,0,0)}));
  const auto second=book.statement(short_key).value();
  assert(second.position==-1 && second.opened==2 && second.close_yesterday==5 &&
         second.close_today==1 && second.closed_pnl==370 && second.mtm_pnl==-50 &&
         second.commission==38 && second.balance==10261 && second.available==9961);
  auto original=Book::RevisionDay{10,10,book.closings(short_key).front().terms,102};
  original.terms.tariff.version=20;
  original.terms.tariff.open_fee=4;
  original.terms.numerator=123;
  Book::RevisionDay short_adjust{11,11,book.closings(short_key).back().terms,105};
  const auto history=book.revised(0,std::array{original,short_adjust});
  assert(history);
  const auto& opening=history->closings(short_key).front().row;
  const auto& close_out=history->closings(short_key).back().row;
  assert(opening.mtm_pnl==-40 && opening.commission==20 && opening.used_margin==615 &&
         opening.balance==10124 && opening.available==9309);
  assert(close_out.prior_ticks==102 && close_out.closed_pnl==220 && close_out.mtm_pnl==-50 &&
         close_out.balance==10256 && close_out.available==9956 && close_out.close_yesterday==5 &&
         close_out.close_today==1 && close_out.opened==2 && history->position(2,3,4)==-1);
  // All five overnight lots were covered. More would reclassify a buy-open
  // as a cover. Fewer would erase a close-yesterday. Reject either edit.
  for (I n:{-1,1}) {
    original.adjustment=n;
    assert(!book.revised(0,std::array{original,short_adjust}));
  }
  auto tip=short_adjust;
  tip.mark_ticks=104;
  tip.terms.tariff.version=21;
  tip.terms.tariff.open_fee=4;
  tip.terms.tariff.close_today=3;
  tip.terms.tariff.close_yesterday=4;
  tip.terms.numerator=111;
  const auto repriced=book.revised(0,std::array{tip});
  assert(repriced && repriced->statement(short_key)->closed_pnl==370 &&
         repriced->statement(short_key)->mtm_pnl==-40 && repriced->statement(short_key)->commission==31 &&
         repriced->statement(short_key)->balance==10278 && repriced->accounts().at(2).available==9967);
  tip.terms.tariff.close_today.reset();
  assert(!book.revised(0,std::array{tip}));
  short_adjust.adjustment=2;
  const Book::RevisionDay long_adjust{11,11,book.closings(long_key).back().terms,105,1};
  assert(!book.revised(0,std::array{long_adjust,short_adjust}) && book.revision()==0);
  short_adjust.adjustment=1;
  const auto flat=book.revised(0,std::array{short_adjust});
  assert(flat && flat->position(2,3,4)==0 && flat->accounts().at(2).available==10061);
  short_adjust.adjustment=-1;
  const auto both=book.revised(0,std::array{long_adjust,short_adjust});
  assert(both && both->position(2,17,8)==5 && both->position(2,3,4)==-2 &&
         both->accounts().at(2).available==9811);
  const auto updated=book.revised(0,std::array{long_adjust});
  assert(updated && updated->position(2,17,8)==5 && updated->position(2,3,4)==-1 &&
         updated->accounts().at(2).available==9911);
}

void short_offsets() {
  Book book;
  auto close=[&](U day,std::vector<Line> lines,U guarded) {
    auto p=batch(day,day,std::move(lines));
    std::vector<std::pair<U,U>> order;
    for (U i=0;i<p.cut->lines.size();++i) order.emplace_back(0,i);
    return book.settle_day(std::array{&p},std::array{mark},order,
        {{day,2,day,100,100,1,3,2},100,1,Book::Rounding::HalfEven},guarded);
  };
  assert(close(9,{},0));
  const auto empty=Book::RevisionDay{9,9,book.closings().back().terms,105,-1};
  assert(!book.revised(0,std::array{empty})); // no evidence for either side
  assert(close(10,{trade(1,Side::Sell,4,100)},0));
  assert(close(11,{trade(2,Side::Sell,1,109),trade(3,Side::Sell,3,110),
                   trade(4,Side::Buy,4,112)},2));
  const auto& s=*book.statement();
  assert(s.close_yesterday==2 && s.close_today==2 && s.position==-4 &&
         s.commission==14 && s.closed_pnl==-190 && s.mtm_pnl==100);
  std::array edits{Book::RevisionDay{10,10,book.closings()[1].terms,106,-1},
                   Book::RevisionDay{11,11,book.closings()[2].terms,105}};
  const auto increased=book.revised(0,edits);
  assert(increased && increased->position(2,3,4)==-5 && increased->statement()->balance==9702 &&
         increased->statement()->closed_pnl==-170 && increased->statement()->mtm_pnl==130 &&
         increased->statement()->close_yesterday==2 && increased->statement()->close_today==2);
  edits[0].adjustment=4;
  assert(!increased->revised(1,edits));
  edits[0].adjustment=3;
  const auto reduced=increased->revised(1,edits);
  assert(reduced && reduced->position(2,3,4)==-2 && reduced->statement()->mtm_pnl==100);
  // Carry the revised negative layer into the next ordinary buy-to-cover.
  book=*reduced;
  assert(close(12,{trade(5,Side::Buy,2,104)},0));
  assert(book.statement()->closed_pnl==20 && book.statement()->close_yesterday==2 &&
         !book.statement()->position && !book.open_layers());
  assert(close(13,{trade(6,Side::Sell,1,102),trade(7,Side::Buy,2,102),trade(8,Side::Sell,1,102)},0));
  Book::RevisionDay mixed{13,13,book.closings().back().terms,105,1};
  assert(!book.revised(2,std::array{mixed}));
  mixed.adjustment=-1;
  assert(!book.revised(2,std::array{mixed}));
  mixed.adjustment=0;
  mixed.mark_ticks=112;
  const auto flat=book.revised(2,std::array{mixed});
  assert(flat && !flat->statement()->position && flat->accounts()==book.accounts());
}

void limits() {
  for (U bad:{U(0),U(Book::maximum_history+1)}) {
    bool refused=false;
    try { Book invalid(1,bad); } catch (const std::invalid_argument&) { refused=true; }
    assert(refused);
  }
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

void correct_history() {
  // A cold source can cross the in-memory maximum without retaining days.
  {
    Book tiny(999,3);
    const std::array prices{mark};
    const std::array order{std::pair<U,U>{0,0}};
    const std::array empty=std::array<std::pair<U,U>,0>{};
    Replay::Projection p{};
    const std::array cuts{&p};
    std::array terms{Book::DayEnd{{10,2,10,200,100,3,2,1},100,1,Book::Rounding::HalfUp}};
    Book::HistoryDay row{cuts,prices,empty,terms};
    auto load=[&](U i) {
      terms[0].tariff.version=terms[0].tariff.day=10+i;
      p=batch(i+1,i+10,i ? std::vector<Line>{}:std::vector<Line>{trade(1,Side::Buy,9,200)});
      row.order=i ? std::span<const std::pair<U,U>>(empty) : std::span<const std::pair<U,U>>(order);
      return &row;
    };
    constexpr U count=Book::maximum_history+2;
    for (U i=0;i<count;++i) {
      load(i);
      assert(tiny.settle_day(row.cuts,row.marks,row.order,row.terms));
    }
    std::array chain{*corrected(1,9,198).correction,*corrected(1,6,198).correction,
                     *corrected(1,0,0).correction};
    for (U i=0;i<chain.size();++i) {
      auto& edit=chain[i];
      edit.predecessor_revision=i;
      edit.revision=i+1;
      edit.correction_id+=i;
      edit.producer_sequence+=i;
      edit.source_event_id+=i;
      edit.source_key.event_id+=i;
    }
    auto partial=tiny.corrected_stream(0,count,load,std::span(chain).first(2));
    assert(partial && partial->statement()->position==6);
    auto result=tiny.corrected_stream(0,count,load,chain);
    assert(result && result->closings().size()==3 && !result->statement()->position &&
           tiny.statement()->position==9 && tiny.closings().size()==3);
    assert(!tiny.corrected_stream(0,count,[&](U i){return i==20?nullptr:load(i);},chain));
    auto conflict=chain;
    conflict[1].correction_id=conflict[0].correction_id;
    assert(!tiny.corrected_stream(0,count,load,conflict));
    // Correction identity is scoped by venue session, even when a
    // different producer supplies the next revision.
    ++conflict[1].producer_id;
    ++conflict[1].source_key.producer_id;
    assert(!tiny.corrected_stream(0,count,load,conflict));
    std::swap(chain[0],chain[1]);
    assert(!tiny.corrected_stream(0,count,load,chain));
  }
  auto first=batch(1,10,{trade(1,Side::Buy,9,200)});
  auto second=batch(2,11,{trade(2,Side::Sell,4,104)});
  const std::array a{&first},b{&second};
  const std::array prices{mark};
  const std::array order{std::pair<U,U>{0,0}};
  const std::array d1{Book::DayEnd{{10,2,10,200,100,3,2,1},100,1,Book::Rounding::HalfUp}};
  const std::array d2{Book::DayEnd{{11,2,11,104,100,3,2,1},100,1,Book::Rounding::HalfUp}};
  const std::array days{Book::HistoryDay{a,prices,order,d1},Book::HistoryDay{b,prices,order,d2}};
  // A previously applied correction identity cannot be reused for a new revision.
  {
    auto prior=corrected(1,6,100);
    auto snapshot=batch(1,10,{prior});
    const std::array cuts{&snapshot};
    const std::array history{Book::HistoryDay{cuts,prices,order,d1}};
    Book corrected_book;
    assert(corrected_book.settle_day(cuts,prices,order,d1));
    auto edit=*prior.correction;
    edit.predecessor_revision=1;
    edit.revision=2;
    ++edit.producer_sequence;
    ++edit.source_event_id;
    ++edit.source_key.event_id;
    edit.replacement->quantity_lots=5;
    auto unique=edit;
    ++unique.correction_id;
    assert(corrected_book.corrected_history(0,history,std::array{unique}));
    assert(!corrected_book.corrected_history(0,history,std::array{edit}));
    // The same identity is also forbidden on another execution.
    auto mixed=batch(1,10,{prior,trade(2,Side::Buy,9,200)});
    const std::array mixed_cuts{&mixed};
    const std::array mixed_order{std::pair<U,U>{0,0},std::pair<U,U>{0,1}};
    const std::array mixed_days{Book::HistoryDay{mixed_cuts,prices,mixed_order,d1}};
    Book mixed_book;
    assert(mixed_book.settle_day(mixed_cuts,prices,mixed_order,d1));
    auto other=*corrected(2,5,100).correction;
    other.correction_id=prior.correction->correction_id;
    assert(!mixed_book.corrected_history(0,mixed_days,std::array{other}));
    // A latest-only line at revision two needs the complete prior chain.
    const auto first_edit=*prior.correction;
    assert(settlement::apply_settlement_correction_v1(prior,unique,true));
    auto incomplete=batch(1,10,{prior});
    const std::array incomplete_cuts{&incomplete};
    const std::array incomplete_history{Book::HistoryDay{incomplete_cuts,prices,order,d1}};
    Book incomplete_book;
    assert(incomplete_book.settle_day(incomplete_cuts,prices,order,d1));
    auto third=unique;
    third.predecessor_revision=2;
    third.revision=3;
    third.correction_id+=2;
    ++third.producer_sequence;
    ++third.source_event_id;
    ++third.source_key.event_id;
    assert(!incomplete_book.corrected_history(0,incomplete_history,std::array{third}));
    const std::array evidence{first_edit,unique};
    assert(incomplete_book.corrected_history(0,incomplete_history,std::array{third},evidence));
    assert(!incomplete_book.corrected_history(0,incomplete_history,std::array{third},
                                              std::span(evidence).last(1)));
    auto reused=third;
    reused.correction_id=first_edit.correction_id;
    assert(!incomplete_book.corrected_history(0,incomplete_history,std::array{reused},evidence));
  }
  Book book;
  for (const auto& d:days) assert(book.settle_day(d.cuts,d.marks,d.order,d.terms));
  assert(book.statement()->position==5);
  // A complete external history must replay under the same retention limit
  // as the original book. The corrected book keeps that limit on the next day.
  {
    Book small(999,1);
    for (const auto& d:days) assert(small.settle_day(d.cuts,d.marks,d.order,d.terms));
    const auto corrected_line=corrected(1,6,100);
    const auto edit=*corrected_line.correction;
    const auto result=small.corrected_history(0,days,std::array{edit});
    assert(result && result->closings().size()==1 && result->statement()->position==2);
    assert(small.closings().size()==1 && small.statement()->position==5);
    Book next=*result;
    auto third=batch(3,12,{trade(3,Side::Sell,1,104)});
    auto d3=d2;
    d3[0].tariff.version=12;
    d3[0].tariff.day=12;
    assert(next.settle_day(std::array{&third},prices,order,d3));
    assert(next.closings().size()==1 && next.statement()->position==1);
  }
  for (U lots:{0,2,6}) {
    const auto line=corrected(1,lots,100);
    const std::array edits{*line.correction};
    auto copy=book.corrected_history(0,days,edits);
    auto updated=batch(1,10,{line});
    Book reference;
    assert(reference.settle_day(std::array{&updated},prices,order,d1));
    assert(reference.settle_day(b,prices,order,d2));
    assert(copy && copy->revision()==1 && copy->accounts()==reference.accounts() &&
           copy->statement()==reference.statement() && copy->statement()->position==I(lots)-4);
    assert(!book.corrected_history(1,days,edits) &&
           !book.corrected_history(0,std::span{days}.first(1),edits) &&
           !book.corrected_history(0,days,std::array{edits[0],edits[0]}));
    auto stale=edits;
    ++stale[0].target_source_key.epoch;
    assert(!book.corrected_history(0,days,stale));
    assert(book.statement()->position==5 && first.cut->lines.front().effective_lots==9);
  }
}

// Daily settlement must not guess a post-cutoff tail from a date alone.
// Replaying a different first venue day cannot silently change that boundary,
// even when the generation, terms and every economic total are identical.
void venue_day_boundary() {
  auto first=batch(1,10,{trade(1,Side::Buy,9,200)});
  auto open=batch(2,11,{trade(2,Side::Sell,4,104)});
  auto tail=batch(2,10,{trade(2,Side::Sell,4,104)});
  auto last=batch(3,11,{});
  const std::array prices{mark};
  const std::array order{std::pair<U,U>{0,0}};
  const std::array d1{Book::DayEnd{{10,2,10,200,100,3,2,1},100,1,Book::Rounding::HalfUp}};
  const std::array d2{Book::DayEnd{{11,2,11,104,100,3,2,1},100,1,Book::Rounding::HalfUp}};
  const std::array a{&first};
  const std::array plain{&open,&last},crossed{&tail,&last};
  Book book;
  assert(book.settle_day(a,prices,order,d1));
  const auto initial=book.accounts();
  assert(!book.settle_day(crossed,prices,order,d2) && book.accounts()==initial);
  assert(book.settle_day(plain,prices,order,d2));
  const auto edits=std::array{*corrected(1,6,100).correction};
  std::array days{Book::HistoryDay{a,prices,order,d1},Book::HistoryDay{plain,prices,order,d2}};
  const auto candidate=book.corrected_history(0,days,edits);
  assert(candidate && candidate->statement()->position==2);
  days[1].cuts=crossed;
  assert(!book.corrected_history(0,days,edits));
  assert(book.revision()==0 && book.statement()->position==5 &&
         book.closings().back().first_venue_day==11);
}

void intraday_rates() {
  auto a=batch(1,10,{trade(1,Side::Buy,4,100)});
  auto b=batch(2,10,{trade(2,Side::Sell,2,101),trade(3,Side::Buy,3,100)});
  auto copy=std::make_unique<Replay::JointHandoff>(*b.cut);
  copy->accounts[0].terms.margin_per_lot=120;
  copy->accounts[0].terms.fee_per_lot=7;
  b.cut=std::move(copy);
  const Book::Tariff first{9,2,10,100,100,3,2,1};
  const Book::Tariff updated{10,2,10,100,120,4,7,6};
  Book::DayEnd rule{updated,125,1,Book::Rounding::HalfUp,{first,updated}};
  const std::array cuts{&a,&b};
  const std::array order{std::pair<U,U>{0,0},std::pair<U,U>{1,0},std::pair<U,U>{1,1}};
  Book book;
  auto bad=rule;
  bad.schedule[0].version=11;
  assert(!book.settle_day(cuts,std::array{mark},order,bad));
  bad.schedule.clear();
  assert(!book.settle_day(cuts,std::array{mark},order,bad));
  assert(book.settle_day(cuts,std::array{mark},order,rule));
  assert(book.statement()->commission==4*3+2*7+3*4 && book.statement()->used_margin==625);
  auto reprice=book.revised(0,std::array{Book::RevisionDay{2,10,rule,106}});
  assert(reprice && reprice->statement()->commission==38);
}

int main() {
  venue_day_boundary();
  intraday_rates();
  correct_history();
  accounting();
  separate_books();
  provisional();
  joint();
  limits();
  portfolio();
  protected_multi_lot();
  mixed_sides();
  short_offsets();
  daily();
}
