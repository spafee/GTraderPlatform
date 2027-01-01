#pragma once

#include <gtrader/execution_projection/family_book_v1.hpp>
#include <iostream>
#include <vector>

// Cold protocol adapter. No access to OMS internals, live partitions,
// cash ledgers, route authority or mutable order state.
namespace family_admission {
using Book=gtrader::execution_projection::ContinuousTradingV1::FamilyBook;
using U=std::uint64_t;
using I=std::int64_t;

class OfflineSeries final {
  OfflineSeries()=delete;

  static bool report(Book& book,U key,bool extended) {
    Book::Report q;
    Book::Confirmation out;
    if (!(std::cin>>q.serial>>q.account>>q.trader>>q.instrument>>q.phase>>q.filled>>q.margin>>q.fee) ||
        !book.report(key,q,out)) return false;
    const auto& r=out.result;
    std::cout<<"cancel "<<q.serial<<' '<<q.phase<<' '<<q.account<<' '<<q.trader<<' '<<q.instrument
             <<' '<<out.route<<' '<<out.version<<' '<<r.executed<<' '<<r.cancelled
             <<' '<<r.working<<' '<<r.position<<' '<<r.account<<' '<<r.family;
    if (extended) std::cout<<' '<<r.released<<' '<<r.pnl;
    std::cout<<'\n';
    return true;
  }

  static bool allocate(Book& book,U key) {
    U count{};
    if (!(std::cin>>count) || !count || count>Book::capacity) return false;
    std::vector<Book::Update> updates(count);
    for (auto& u:updates)
      if (!(std::cin>>u.account>>u.prior>>u.before>>u.version>>u.base)) return false;
    if (!book.allocate(key,updates)) return false;
    const auto snap=book.snapshot();
    if (!snap) return false;
    for (const auto& u:updates)
      std::cout<<"fund "<<u.account<<' '<<u.version<<' '<<u.base<<' '<<u.remaining<<' '<<snap->remaining<<'\n';
    return true;
  }

  static bool batch(Book& book,U key,I total,bool series,bool stream,bool extended,bool limits) {
    U count{};
    if (!(std::cin>>count) || !count || count>64) return false;
    std::vector<Book::Instruction> orders(count);
    std::vector<Book::Result> results(count);
    for (auto& x:orders) {
      if ((series && !(std::cin>>x.batch)) ||
          !(std::cin>>x.row>>x.account>>x.trader>>x.venue>>x.instrument>>x.route
            >>x.counter_version>>x.mandate>>x.revision>>x.fund_version>>x.sell>>x.lots>>x.filled
            >>x.cancel>>x.ticks>>x.available>>x.margin>>x.fee>>x.filled_margin>>x.filled_fee) ||
          (extended && !(std::cin>>x.closing>>x.hedge>>x.multiplier>>x.value)) ||
          (limits && !(std::cin>>x.max_order>>x.max_gross>>x.max_day))) return false;
    }
    if (!stream && !(std::cin>>std::ws).eof()) return false;
    if (!book.admit(key,total,orders,results)) return false;
    for (U i=0;i<count;++i) {
      const auto& x=orders[i];
      const auto& r=results[i];
      if (series) std::cout<<x.batch<<' ';
      std::cout<<x.row<<' '<<x.mandate<<' '<<x.revision<<' '<<x.counter_version<<' '
               <<x.fund_version<<' '<<r.status<<' '<<r.token<<' '<<r.account<<' '<<r.family
               <<' '<<r.executed<<' '<<r.cancelled<<' '<<r.working<<' '<<r.position;
      if (extended) std::cout<<' '<<r.released<<' '<<r.pnl;
      if (limits) std::cout<<' '<<x.max_order<<' '<<x.max_gross<<' '<<x.max_day
                           <<' '<<r.before.gross<<' '<<r.before.day;
      std::cout<<'\n';
    }
    return true;
  }

public:
  static int run(bool series,bool stream=false,bool extended=false,bool limits=false,bool versioned=false,bool checkpoints=false) {
    Book book(stream,extended);
    do {
      U key{};
      I total{};
      if (!(std::cin>>key>>total) || !key) return 2;
      if (stream && checkpoints && total==-3) {
        const auto final=book.checkpoint(key);
        if (!final) return 3;
        for (const auto& b:final->balances)
          std::cout<<"balance "<<b.account<<' '<<b.version<<' '<<b.opening<<' '<<b.remaining<<'\n';
        for (const auto& s:final->scopes)
          std::cout<<"scope "<<s.account<<' '<<s.instrument<<' '<<s.working<<' '<<s.confirmed
                   <<' '<<s.gross<<' '<<s.day<<' '<<s.position<<'\n';
        for (const auto& o:final->orders)
          std::cout<<"working "<<o.serial<<' '<<o.account<<' '<<o.trader<<' '<<o.instrument
                   <<' '<<o.route<<' '<<o.version<<' '<<o.filled<<' '<<o.working<<' '<<o.pending
                   <<' '<<o.margin<<' '<<o.fee<<'\n';
      } else if (stream && total==-1) {
        if (!report(book,key,extended)) return 3;
      } else if (stream && total==-2) {
        if (!allocate(book,key)) return 3;
      } else if (!batch(book,key,total,series,stream,extended,limits)) return 2;
      if (stream) {
        const auto snap=book.snapshot();
        if (!snap) return 3;
        std::cout<<"end "<<snap->master<<' '<<snap->seen;
        if (versioned)
          std::cout<<' '<<snap->version<<' '<<snap->admitted<<' '<<snap->remaining
                   <<' '<<snap->working<<' '<<snap->gross<<' '<<snap->day;
        std::cout<<'\n';
      }
      if (!std::cout.flush()) return 3;
      if (!stream) return 0;
    } while (!(std::cin>>std::ws).eof());
    return 0;
  }
};
} // namespace family_admission
