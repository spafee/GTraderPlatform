#pragma once

#include <gtrader/execution_projection/family_book_v1.hpp>
#include <iostream>
#include <algorithm>
#include <vector>

// Cold protocol adapter. No access to OMS internals, live partitions,
// cash ledgers, route authority or mutable order state.
namespace family_admission {
using Book=gtrader::execution_projection::ContinuousTradingV1::FamilyBook;
using U=std::uint64_t;
using I=std::int64_t;

class OfflineSeries final {
  OfflineSeries()=delete;

  static void parcel(const Book::Parcel& p) {
    std::cout<<"parcel "<<p.account<<' '<<p.instrument<<' '<<p.route<<' '<<p.version
             <<' '<<p.hedge<<' '<<p.sell<<' '<<p.multiplier<<' '<<p.lots<<' '<<p.claim
             <<' '<<p.value<<' '<<p.margin<<' '<<p.overnight<<'\n';
  }

  static void publication(const Book::Publication& receipt) {
    const auto& k=receipt.key;
    std::cout<<"published "<<k.master<<' '<<k.venue<<' '<<k.version<<' '<<k.day.calendar_id
             <<' '<<k.day.calendar_revision<<' '<<k.day.yyyymmdd<<' '<<receipt.revision
             <<' '<<receipt.owner_version<<'\n';
  }

  static bool settlement(Book& book,U master,bool publish) {
    Book::SettlementKey k{};
    k.master=master;
    if (!(std::cin>>k.venue>>k.version>>k.day.calendar_id>>k.day.calendar_revision>>k.day.yyyymmdd))
      return false;
    const auto current=book.snapshot();
    if (!current || current->master!=master) return false;
    if (!publish) {
      if (const auto cut=book.cutoff(k)) {
        std::cout<<"cutoff "<<k.master<<' '<<k.venue<<' '<<k.version<<' '<<k.day.calendar_id
                 <<' '<<k.day.calendar_revision<<' '<<k.day.yyyymmdd<<' '<<cut->parcels.size()<<'\n';
        for (const auto& p:cut->parcels) parcel(p);
      } else std::cout<<"cutoff_refused\n";
      return true;
    }
    U revision{},count{};
    if (!(std::cin>>revision>>count) || count>4*Book::capacity) return false;
    std::vector<Book::Mark> marks(count);
    for (auto& m:marks) {
      auto& p=m.original;
      if (!(std::cin>>p.account>>p.instrument>>p.route>>p.version>>p.hedge>>p.sell>>p.multiplier
            >>p.lots>>p.claim>>p.value>>p.margin>>p.overnight>>m.unit_value>>m.margin_per_lot>>m.pnl))
        return false;
    }
    if (const auto receipt=book.publish(k,revision,marks)) publication(*receipt);
    else std::cout<<"publish_refused\n";
    return true;
  }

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

  struct Terms { bool arbitrage,carry; };
  static bool read_order(Book::Instruction& x,bool series,bool extended,bool limits,Terms terms) {
      if ((series && !(std::cin>>x.batch)) ||
          !(std::cin>>x.row>>x.account>>x.trader>>x.venue>>x.instrument>>x.route
            >>x.counter_version>>x.mandate>>x.revision>>x.fund_version>>x.sell>>x.lots>>x.filled
            >>x.cancel>>x.ticks>>x.available>>x.margin>>x.fee>>x.filled_margin>>x.filled_fee) ||
          (extended && !(std::cin>>x.closing>>x.hedge>>x.multiplier>>x.value)) || (!terms.arbitrage && x.hedge>1) ||
          (limits && !(std::cin>>x.max_order>>x.max_gross>>x.max_day)) ||
          (terms.carry && !(std::cin>>x.overnight))) return false;
      return true;
  }

  static void print_result(const Book::Instruction& x,const Book::Result& r,bool series,bool extended,bool limits) {
      if (series) std::cout<<x.batch<<' ';
      std::cout<<x.row<<' '<<x.mandate<<' '<<x.revision<<' '<<x.counter_version<<' '
               <<x.fund_version<<' '<<r.status<<' '<<r.token<<' '<<r.account<<' '<<r.family
               <<' '<<r.executed<<' '<<r.cancelled<<' '<<r.working<<' '<<r.position;
      if (extended) std::cout<<' '<<r.released<<' '<<r.pnl;
      if (limits) std::cout<<' '<<x.max_order<<' '<<x.max_gross<<' '<<x.max_day
                           <<' '<<r.before.gross<<' '<<r.before.day;
      std::cout<<'\n';
  }

  static bool observe(Book& book,U key,bool conditional,Terms terms) {
    using namespace gtrader;
    U fresh{},id{},evaluated{},digits{},scale{};
    I opening{},tick{};
    std::string currency;
    strategy_sim::NormalizedTopOfBookV1 q{};
    Book::Instruction x;
    if (!(std::cin>>fresh>>id>>opening>>currency>>digits>>tick>>scale>>q.trading_day.yyyymmdd
           >>q.sequence>>q.exchange_time_ns>>q.receive_time_ns>>evaluated
           >>q.bid_ticks>>q.ask_ticks>>q.bid_lots>>q.ask_lots) ||
        !read_order(x,true,true,true,terms) || fresh>1 || !id || id>32 || scale>9 || digits>9) return false;
    q.source={1,x.venue,x.instrument,1};
    q.venue=x.venue;
    q.instrument=x.instrument;
    q.trading_day.calendar_id=q.trading_day.calendar_revision=1;
    if (fresh) {
      const Book::Strategy binding{id,
        {q.source,x.account,x.trader,x.venue,x.instrument,x.sell ? contracts::Side::Sell : contracts::Side::Buy,
         x.ticks,x.lots,id*Book::capacity,Book::capacity,1000000000},
        {{1,1,currency,static_cast<std::uint8_t>(digits)},{1,1,"UTC"},{1,x.account,x.trader,1},
         {x.venue,x.instrument,1,1,1,{tick,static_cast<std::uint8_t>(scale)},{1,0},{static_cast<I>(x.multiplier),0}}},
        x.available,x.fund_version,conditional};
      if (!book.bind(key,opening,q.trading_day,{&binding,1})) return false;
    }
    Book::Result r;
    const auto step=book.quote(key,id,q,evaluated,evaluated,x,r,conditional);
    using Step=execution_projection::BusinessStepV1;
    if (step!=Step::Reserved && step!=Step::Observed) return false;
    if (r.status || r.token) print_result(x,r,true,true,true);
    else std::cout<<"observed\n";
    return true;
  }

  static void observations(const Book::Checkpoint& cut,Terms terms) {
    for (const auto& o:cut.observations) {
      const auto& q=o.quote;
      const auto& x=o.terms;
      const auto it=std::ranges::find(cut.strategies,o.strategy,&Book::Strategy::id);
      if (it==cut.strategies.end()) { std::cout.setstate(std::ios::failbit); return; }
      const auto& b=*it;
      const auto& tick=b.reference.instrument.price_tick;
      std::cout<<(b.conditional ? "condition " : "signal ")<<o.version<<' '<<o.strategy<<' '<<b.reference.currency.code<<' '
               <<U(b.reference.currency.minor_units)<<' '<<tick.coefficient<<' '<<U(tick.scale)<<' '
               <<q.trading_day.yyyymmdd<<' '<<q.sequence<<' '<<q.exchange_time_ns<<' '<<q.receive_time_ns<<' '
               <<o.evaluated<<' '<<q.bid_ticks<<' '<<q.ask_ticks<<' '<<q.bid_lots<<' '<<q.ask_lots<<' '
               <<x.account<<' '<<x.trader<<' '<<x.venue<<' '<<x.instrument<<' '<<x.route<<' '<<x.counter_version
               <<' '<<x.mandate<<' '<<x.revision<<' '<<x.fund_version<<' '<<x.sell<<' '<<x.lots<<' '<<x.ticks
               <<' '<<x.available<<' '<<x.margin<<' '<<x.fee<<' '<<x.hedge<<' '<<x.multiplier<<' '<<x.value
               <<' '<<x.max_order<<' '<<x.max_gross<<' '<<x.max_day;
      if (terms.carry) std::cout<<' '<<x.overnight;
      std::cout<<' '<<o.status<<' '<<o.token<<'\n';
    }
  }

  static bool batch(Book& book,U key,I total,bool series,bool stream,bool extended,bool limits,Terms terms) {
    U count{};
    if (!(std::cin>>count) || !count || count>64) return false;
    std::vector<Book::Instruction> orders(count);
    std::vector<Book::Result> results(count);
    for (auto& x:orders) if (!read_order(x,series,extended,limits,terms)) return false;
    if (!stream && !(std::cin>>std::ws).eof()) return false;
    if (!book.admit(key,total,orders,results)) return false;
    for (U i=0;i<count;++i) {
      const auto& x=orders[i];
      const auto& r=results[i];
      print_result(x,r,series,extended,limits);
    }
    return true;
  }

public:
  static int run(bool stream,unsigned version) {
    if (!version || version>(stream ? 11u : 6u)) return 2;
    const bool series=stream || version>=2;
    const bool extended=version>=(stream ? 2u : 3u);
    const bool limits=version>=(stream ? 3u : 4u);
    const bool versioned=stream && version>=4, checkpoints=stream && version>=5;
    const bool signals=stream && version>=6, conditions=stream && version>=7;
    const Terms terms{version>=(stream ? 8u : 5u),version>=(stream ? 9u : 6u)};
    Book book(stream,extended);
    do {
      U key{};
      I total{};
      if (!(std::cin>>key>>total) || !key) return 2;
      if (stream && version>=11 && (total==-6 || total==-7)) {
        if (!settlement(book,key,total==-7)) return 3;
      } else if (stream && checkpoints && total==-3) {
        const auto final=book.checkpoint(key);
        if (!final) return 3;
        for (const auto& b:final->balances)
          std::cout<<"balance "<<b.account<<' '<<b.version<<' '<<b.opening<<' '<<b.remaining<<'\n';
        for (const auto& s:final->scopes) {
          std::cout<<"scope "<<s.account<<' '<<s.instrument<<' '<<s.working<<' '<<s.confirmed
                   <<' '<<s.gross<<' '<<s.day<<' '<<s.position;
          if (terms.carry) std::cout<<' '<<s.overnight;
          std::cout<<'\n';
        }
        if (version>=10) for (const auto& p:final->parcels) parcel(p);
        if (version>=11) for (const auto& r:final->publications) publication(r);
        for (const auto& o:final->orders) {
          std::cout<<"working "<<o.serial<<' '<<o.account<<' '<<o.trader<<' '<<o.instrument
                   <<' '<<o.route<<' '<<o.version<<' '<<o.filled<<' '<<o.working<<' '<<o.pending
                   <<' '<<o.margin<<' '<<o.fee;
          if (terms.carry) std::cout<<' '<<o.overnight;
          std::cout<<'\n';
        }
        if (signals) observations(*final,terms);
      } else if (stream && signals && (total==-4 || (conditions && total==-5))) {
        if (!observe(book,key,total==-5,terms)) return 3;
      } else if (stream && total==-1) {
        if (!report(book,key,extended)) return 3;
      } else if (stream && total==-2) {
        if (!allocate(book,key)) return 3;
      } else if (!batch(book,key,total,series,stream,extended,limits,terms)) return 2;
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
