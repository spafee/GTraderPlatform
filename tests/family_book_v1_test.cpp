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

int main() {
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
