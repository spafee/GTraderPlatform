#ifdef NDEBUG
#undef NDEBUG
#endif
#include <gtrader/execution_projection/family_book_v1.hpp>
#include <array>
#include <cassert>
#include <thread>

namespace gtrader::test {
extern thread_local bool count_owner_allocations;
extern thread_local std::size_t owner_allocations,owner_deallocations;
}

using Book=gtrader::execution_projection::ContinuousTradingV1::FamilyBook;
using U=std::uint64_t;

static Book::Instruction open(U row,U account,U instrument,U lots,std::int64_t funds) {
  Book::Instruction x;
  x.row=row;
  x.account=account;
  x.trader=11;
  x.venue=7;
  x.instrument=instrument;
  x.route=31;
  x.counter_version=1;
  x.mandate=100+account;
  x.revision=x.fund_version=x.multiplier=1;
  x.lots=lots;
  x.ticks=x.value=100;
  x.available=funds;
  x.margin=100*lots;
  x.fee=2*lots;
  return x;
}

static void mixed_entry() {
  using namespace gtrader;
  using Step=execution_projection::BusinessStepV1;
  const contracts::TradingDayV1 day{2,1,20241128};
  Book::Strategy first{1,{{1,20,3,7},3,11,7,8,contracts::Side::Buy,100,4,99,8,10},
      {{1,1,"USD",2},{2,1,"America/New_York"},{1,3,11,1},{7,8,1,1,2,{1,2},{1,0},{1,0}}},500,1};
  auto second=first;
  second.id=2;
  second.config.intent_id_base=199;
  second.config.lots=1;
  std::array strategies{first,second};
  Book b;
  assert(b.bind(1,800,day,strategies));
  strategy_sim::NormalizedTopOfBookV1 q{first.config.source,1,7,8,100,101,day,98,101,2,4};
  auto terms=open(1,3,8,4,500);
  auto small=open(1,3,8,1,500);
  Book::Result row;
  auto signal=[&](U id,const auto& order) {
    test::count_owner_allocations=true;
    const auto step=b.quote(1,id,q,q.receive_time_ns+1,q.receive_time_ns+1,order,row);
    test::count_owner_allocations=false;
    assert(!test::owner_allocations && !test::owner_deallocations);
    return step;
  };
  assert(signal(1,terms)==Step::Observed && !row.token);
  assert(b.checkpoint(1)->cut.remaining==800);
  auto direct=open(1,2,9,3,600);
  assert(b.admit(1,800,{&direct,1},{&row,1}) && row.token==1 && row.family==494);
  assert(signal(2,small)==Step::Observed);
  q.sequence=2;
  q.ask_ticks=99;
  auto wrong=terms;
  ++wrong.trader;
  assert(signal(1,wrong)==Step::Refused && !row.token);
  assert(signal(1,terms)==Step::Reserved && row.token==2 && row.family==86);
  assert(signal(1,terms)==Step::Replay && !row.token && b.snapshot()->version==4);
  // Same source, different strategy. The sub-account has only 92 left.
  assert(signal(2,small)==Step::Observed && row.status==1 && row.account==92);
  direct=open(1,2,9,1,600);
  assert(b.admit(1,800,{&direct,1},{&row,1}) && row.status==2 && row.family==86);
  Book::Confirmation r;
  assert(b.report(1,{2,3,11,8,1,0,0,0},r) && r.result.family==86);
  assert(b.report(1,{2,3,11,8,3,1,100,2},r) && r.result.family==86);
  assert(b.report(1,{2,3,11,8,2,1,100,2},r) && r.result.family==392);
  assert(signal(2,small)==Step::Replay && !row.token);
  q.sequence=3;
  small.route=44;
  small.counter_version=2;
  assert(signal(2,small)==Step::Reserved && row.token==3 && row.family==290);
  small.max_gross=2;
  assert(b.admit(1,800,{&small,1},{&row,1}) && row.status==5 && row.before.gross==2);
  const auto cut=b.checkpoint(1);
  assert(cut && cut->cut.admitted==3 && cut->cut.working==4 && cut->cut.remaining==290);
  assert(cut->orders[1].route==44 && cut->observations.size()==5 &&
         cut->observations[2].token==2 && cut->observations[3].status==1 &&
         cut->observations[4].token==3 && cut->strategies.size()==2);
  assert(cut->observations[4].terms.route==44 && cut->observations[2].terms.route==31);
  q.trading_day.yyyymmdd++;
  assert(signal(1,terms)==Step::Refused);
  q.trading_day=day;
  q.ask_lots++;
  assert(signal(1,terms)==Step::Isolated && !b.snapshot());
  assert(!b.admit(1,800,{&direct,1},{&row,1}));

  // One-shot attempts remain consumed after a refusal or cancellation.
  first.conditional=true;
  for (const bool funded:{false,true}) {
    Book once;
    assert(once.bind(1,500,day,{&first,1}));
    if (!funded) assert(once.admit(1,500,{&direct,1},{&row,1}) && row.token==1);
    q.sequence=1;
    q.ask_ticks=101;
    assert(once.quote(1,1,q,102,103,terms,row)==Step::Refused);
    assert(once.quote(1,1,q,102,103,terms,row,true)==Step::Observed && !row.status);
    q.sequence=2;
    q.ask_ticks=99;
    test::count_owner_allocations=true;
    auto fired=once.quote(1,1,q,102,104,terms,row,true);
    test::count_owner_allocations=false;
    assert(!test::owner_allocations && !test::owner_deallocations);
    assert(funded ? fired==Step::Reserved && row.token==1 : fired==Step::Observed && row.status==2);
    assert(once.quote(1,1,q,102,105,terms,row,true)==Step::Replay);
    const auto& x=funded ? terms : direct;
    assert(once.report(1,{1,x.account,11,x.instrument,1,0,0,0},r));
    assert(once.report(1,{1,x.account,11,x.instrument,2,0,0,0},r) && r.result.family==500);
    const auto version=once.snapshot()->version;
    q.sequence=3;
    assert(once.quote(1,1,q,102,106,terms,row,true)==Step::Refused && !row.token);
    auto image=once.checkpoint(1);
    assert(image && image->cut.version==version && image->strategies[0].conditional &&
           image->observations.size()==2 && image->cut.remaining==500 && !image->cut.working);
  }

  // Reverse the funding pressure: a direct hold blocks a new signal.
  Book reverse;
  assert(reverse.bind(1,500,day,strategies));
  assert(reverse.admit(1,500,{&direct,1},{&row,1}) && row.family==398);
  q.sequence=1;
  assert(reverse.quote(1,1,q,102,111,terms,row)==Step::Refused);
  assert(reverse.quote(1,1,q,102,103,terms,row)==Step::Observed &&
         row.status==2 && !row.token && row.family==398);
  assert(reverse.report(1,{1,2,11,9,1,0,0,0},r));
  assert(reverse.report(1,{1,2,11,9,2,0,0,0},r) && r.result.family==500);
  assert(reverse.quote(1,1,q,102,104,terms,row)==Step::Replay && !row.token);
  q.sequence=2;
  assert(reverse.quote(1,1,q,102,105,terms,row)==Step::Reserved && row.family==92);
  q.sequence=4;
  assert(reverse.quote(1,1,q,102,106,terms,row)==Step::Isolated && !reverse.snapshot());
}

static void settlement_cut() {
  using namespace gtrader::test;
  Book book;
  auto buy=open(1,2,9,4,1500);
  auto sell=open(2,3,9,2,1000);
  auto other=open(3,4,8,1,500);
  other.venue=8;
  sell.sell=1;
  buy.overnight=sell.overnight=1;
  buy.filled=3; buy.filled_margin=300; buy.filled_fee=6;
  sell.filled=2; sell.filled_margin=200; sell.filled_fee=4;
  other.filled=1; other.filled_margin=100; other.filled_fee=2;
  std::array orders{buy,sell,other};
  std::array<Book::Result,3> rows;
  assert(book.admit(1,3000,orders,rows) && rows[2].family==2286);
  const Book::SettlementKey key{1,7,1,{2,1,20241129}};
  const Book::SettlementKey second{1,8,1,{3,1,20241128}};
  const auto cut=book.cutoff(key);
  const auto parallel=book.cutoff(second);
  assert(cut && parallel && cut->parcels.size()==2 && parallel->parcels.size()==1);
  auto next=key;
  next.day.yyyymmdd=20241202;
  assert(!book.cutoff(next));
  std::array marks{Book::Mark{cut->parcels[0],110,80,30},Book::Mark{cut->parcels[1],110,80,-20}};
  // A partial close splits the first parcel and preserves the unfilled lock.
  auto close=open(1,2,9,2,1500);
  close.sell=close.closing=close.filled=1;
  close.margin=close.fee=0;
  close.value=close.ticks=115;
  Book::Result r;
  assert(book.admit(1,3000,{&close,1},{&r,1}) && r.token==4 && r.pnl==15 && r.family==2401);
  Book::Confirmation reply;
  assert(book.report(1,{4,2,11,9,1,1,0,0},reply));
  // The final lot belongs to the post-cut tail despite the old order ID.
  assert(book.report(1,{1,2,11,9,3,4,400,8},reply));
  assert(book.cutoff(key)->parcels==cut->parcels);
  assert(!book.publish(key,2,marks) && !book.publish(key,1,{marks.data(),1}));
  auto bad=marks;
  bad[1].unit_value=111; bad[1].pnl=-22;
  assert(!book.publish(key,1,bad));
  bad=marks; bad[1].original.route++;
  assert(!book.publish(key,1,bad));
  bad=marks; bad[0].margin_per_lot=INT64_MAX;
  assert(!book.publish(key,1,bad));
  assert(book.snapshot()->remaining==2401 && book.snapshot()->version==4);
  const auto allocations=owner_allocations, releases=owner_deallocations;
  count_owner_allocations=true;
  const auto receipt=book.publish(key,1,marks);
  count_owner_allocations=false;
  assert(allocations==owner_allocations && releases==owner_deallocations);
  assert(receipt && receipt->owner_version==5 && book.publish(key,1,marks)==receipt);
  const auto image=book.checkpoint(1);
  assert(image && image->cut.remaining==2481 && image->orders.size()==1 &&
         image->orders[0].serial==4 && image->orders[0].pending && image->cut.working==1);
  assert(image->parcels.size()==5 && image->parcels[0].claim==4 && image->parcels[0].margin==80 &&
         image->parcels[1].value==110 && image->parcels[2].margin==160 &&
         image->parcels[3].value==100 && image->parcels[4].value==100 &&
         image->publications.size()==1 && image->publications[0]==*receipt);
  // A late fill consumes the repriced lock. Re-publication must neither
  // restore it nor charge it again, even with an intervening venue cut.
  assert(book.report(1,{4,2,11,9,3,2,0,0},reply));
  assert(reply.result.pnl==5 && reply.result.released==80 && reply.result.family==2566);
  assert(book.publish(key,1,marks)==receipt && book.snapshot()->version==6);
  std::array correction{Book::Mark{cut->parcels[0],105,90,15},Book::Mark{cut->parcels[1],105,90,-10}};
  assert(!book.publish(key,1,correction));
  assert(book.publish(key,2,correction) && !book.publish(key,1,marks));
  assert(book.snapshot()->remaining==2541);
  const Book::Mark overseas{parallel->parcels.front(),106,101,6};
  assert(book.publish(second,1,{&overseas,1}) && book.snapshot()->remaining==2546);
  next.version=book.snapshot()->version;
  const auto after=book.cutoff(next);
  assert(after && after->parcels.size()==3 && after->parcels[0].value==105 &&
         after->parcels[1].value==105 && after->parcels[2].value==100);
  assert(!book.publish(key,3,correction) && book.snapshot()->remaining==2546);
}

static void rejected_settlement() {
  Book book;
  auto a=open(1,2,9,1,1500),b=open(2,3,10,1,1500);
  a.filled=b.filled=1;
  a.filled_margin=b.filled_margin=100;
  a.filled_fee=b.filled_fee=2;
  std::array rows{a,b};
  std::array<Book::Result,2> results;
  assert(book.admit(1,3000,rows,results));
  const Book::SettlementKey k{1,7,1,{2,1,20241129}};
  const auto cut=book.cutoff(k);
  assert(cut && cut->parcels.size()==2);
  std::array marks{Book::Mark{cut->parcels[0],110,90,10},
                   Book::Mark{cut->parcels[1],INT64_MAX,100,INT64_MAX-100}};
  // Overflow in the second account must not install the first account.
  assert(!book.publish(k,1,marks));
  const auto before=book.checkpoint(1);
  assert(before && before->parcels==cut->parcels && before->publications.empty() &&
         before->balances[0].remaining==1398 && before->balances[1].remaining==1398 &&
         before->cut.remaining==2796 && before->cut.version==1);
  marks[1]={cut->parcels[1],80,110,-20};
  std::thread foreign([&]{assert(!book.publish(k,1,marks) && !book.cutoff(k));});
  foreign.join();
  assert(book.publish(k,1,marks) && book.snapshot()->remaining==2786);
}

int main() {
  rejected_settlement();
  settlement_cut();
  mixed_entry();
  using namespace gtrader::test;
  Book book;
  assert(!book.snapshot());
  // The same owner and account balances span requests, traders and contracts.
  std::array first{open(1,2,9,5,1000),open(2,3,8,4,500)};
  std::array<Book::Result,2> rows;
  assert(book.admit(1,1500,first,rows));
  assert(rows[0].token==1 && rows[0].account==490 && rows[0].working==5);
  assert(rows[1].token==2 && rows[1].account==92 && rows[1].family==582);
  auto next=open(1,2,8,5,1000);
  next.trader=12;
  next.route=32;
  next.counter_version=2;
  std::array<Book::Result,1> one;
  auto send=[&] { return book.admit(1,1500,{&next,1},one); };
  std::thread foreign([&] { assert(!book.snapshot() && !send()); });
  foreign.join();
  assert(send() && one[0].status==1 && !one[0].token && one[0].family==582);
  std::array changes{Book::Update{2,1,2,1000,1050},Book::Update{3,1,2,500,450}};
  assert(book.allocate(1,changes) && changes[0].remaining==540 && changes[1].remaining==42);
  next.fund_version=2;
  next.available=1050;
  assert(send() && one[0].token==3 && one[0].family==72 && one[0].account==30);
  // The original route and funds remain pinned across the new routing cut.
  Book::Confirmation reply;
  count_owner_allocations=true;
  assert(book.report(1,{1,2,11,9,1,0,0,0},reply));
  count_owner_allocations=false;
  const auto pending=book.checkpoint(1);
  assert(pending && pending->orders.size()==3 && pending->orders[0].pending &&
         pending->orders[0].route==31 && pending->orders[0].margin==500 &&
         pending->orders[0].fee==10 && pending->orders[0].serial==1);
  count_owner_allocations=true;
  assert(reply.route==31 && reply.version==1 && reply.result.family==72);
  assert(book.report(1,{1,2,11,9,3,1,100,2},reply));
  assert(reply.result.working==4 && reply.result.position==1 && reply.result.family==72);
  assert(book.report(1,{1,2,11,9,2,2,200,4},reply));
  assert(reply.result.cancelled==3 && reply.result.position==2 && reply.result.family==378);
  count_owner_allocations=false;
  assert(!owner_allocations && !owner_deallocations);
  const auto cut=book.snapshot();
  assert(cut && cut->seen==4 && cut->remaining==378 && cut->admitted==3 &&
         cut->version==7 && cut->working==9 && cut->gross==11 && cut->day==11);
  const auto image=book.checkpoint(1);
  assert(!book.checkpoint(2) && image && image->cut.version==7);
  assert(image->orders.size()==2 && image->orders[0].serial==2 && image->orders[1].serial==3);
  assert(image->balances.size()==2 && image->scopes.size()==3);
  assert(image->balances[0].account==2 && image->balances[0].remaining==336 &&
         image->balances[0].opening==1050 && image->balances[0].version==2);
  assert(image->balances[1].account==3 && image->balances[1].remaining==42);
  const auto& x=image->scopes[1];
  assert(x.account==2 && x.instrument==9 && x.working==0 && x.confirmed==3 &&
         x.gross==2 && x.day==2 && x.position==2);
  assert(book.snapshot()->version==7);
  // A changed venue for an existing instrument isolates only this book.
  next.venue=8;
  const auto prior=one[0].token;
  assert(!send() && one[0].token==prior && !book.snapshot());
  next.venue=7;
  assert(!send());
  Book second;
  assert(second.admit(1,1500,first,rows));
  assert(!second.report(1,{1,2,12,9,1,0,0,0},reply));
  assert(!second.snapshot() && !second.admit(1,1500,first,rows));
  Book third;
  assert(third.admit(1,1500,first,rows));
  changes[1].base=400;
  changes[0].remaining=0;
  assert(!third.allocate(1,changes) && !third.snapshot() && changes[0].remaining==0);
}
