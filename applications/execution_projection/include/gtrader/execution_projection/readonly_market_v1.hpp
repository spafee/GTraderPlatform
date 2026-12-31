#pragma once

#include <gtrader/execution_projection/counter_gateway_v1.hpp>
#include <chrono>
#include <limits>

namespace gtrader::execution_projection::counter {

// A read-only stream has no investor, account, permit or trading session.
// The driver assigns a fresh epoch on each subscription and owns all calls.
struct MarketKeyV1 {
  Vendor vendor{};
  strategy_sim::QuoteSourceV1 source{};
  U venue{},instrument{};
  Id exchange,product,contract;
  contracts::DecimalV1 tick{};
  contracts::TradingDayV1 day{};
  bool allow_blank_exchange{}; // only for a uniquely acknowledged CTP binding
  std::optional<int> utc_offset_minutes{}; // never infer it from the host clock
};

struct MarketStampV1 {
  unsigned date{},millis{}; // native wall date (zero if absent), milliseconds since midnight
  char state{};             // preserve TAP NUL, halt and unknown bytes
  Id currency;
};

enum class MarketDropV1 { None,Identity,Time,EmptyBook,Price,Quantity,Spread,OffGrid };

namespace market_detail {
template<std::size_t N>
Text text(const char (&s)[N]) {
  const auto end=std::find(s,s+N,'\0');
  return end==s+N ? Text{} : Text{s,std::size_t(end-s)};
}
template<std::size_t N>
bool blank(const char (&s)[N]) {
  return std::all_of(s,s+N,[](char c){return c==0;});
}
inline unsigned digits(Text s) {
  unsigned n=0;
  for (char c:s) {
    if (c<'0' || c>'9') return 0;
    n=n*10+unsigned(c-'0');
  }
  return n;
}
inline unsigned date(Text s) {
  unsigned n{};
  if (s.size()==8) n=digits(s);
  if (s.size()==10 && s[4]=='-' && s[7]=='-') {
    const auto y=digits(s.substr(0,4)),m=digits(s.substr(5,2)),d=digits(s.substr(8,2));
    n=y*10000+m*100+d;
  }
  return contracts::TradingDayV1{1,1,n}.valid() ? n : 0;
}
inline std::optional<unsigned> time_of_day(Text t,int ms) {
  if (t.size()!=8 || t[2]!=':' || t[5]!=':' || ms<0 || ms>999) return {};
  for (unsigned i=0;i<8;++i)
    if (i!=2 && i!=5 && (t[i]<'0' || t[i]>'9')) return {};
  const auto h=digits(t.substr(0,2)),m=digits(t.substr(3,2)),s=digits(t.substr(6,2));
  if (h>23 || m>59 || s>59) return {};
  return ((h*60+m)*60+s)*1000+unsigned(ms);
}
inline U exchange_time(const MarketStampV1& stamp,int offset) {
  using namespace std::chrono;
  const auto n=stamp.date;
  const auto day=sys_days{year{int(n/10000)}/month{n/100%100}/std::chrono::day{n%100}};
  const auto ms=duration_cast<milliseconds>(day.time_since_epoch()-minutes(offset)).count()+stamp.millis;
  if (ms<=0 || U(ms)>std::numeric_limits<U>::max()/1000000) return 0;
  return U(ms)*1000000;
}
} // namespace market_detail

// One subscription, one owner. Serialize native callbacks and reads in the
// driver. A bad book invalidates the old observation immediately. No callback
// may generate a strategy signal, report or order through this interface.
class ReadOnlyMarketV1 final:public IMarketDataGateway {
  MarketKeyV1 key_;
  bool active_{},closed_{};
  U sequence_{},last_receive_{},last_wall_{};
  std::optional<Quote> quote_;
  MarketStampV1 stamp_{};
  Id currency_;
  MarketDropV1 reason_{};

  bool begin(Vendor vendor,U epoch) {
    if (!active_ || epoch!=key_.source.epoch || vendor!=key_.vendor) return false;
    if (sequence_==std::numeric_limits<U>::max()) { disconnect();return false; }
    ++sequence_;
    quote_.reset();
    return true;
  }
  bool reject(MarketDropV1 why) { reason_=why;return false; }
  bool publish(MarketStampV1 stamp,U received,double bid,double ask,U buys,U sells) {
    const auto wall=U(stamp.date)*86400000+stamp.millis;
    if (!received || received<last_receive_ || wall<last_wall_)
      return reject(MarketDropV1::Time);
    U exchange{};
    if (stamp.date && key_.utc_offset_minutes) {
      exchange=market_detail::exchange_time(stamp,*key_.utc_offset_minutes);
      if (!exchange || exchange>received) return reject(MarketDropV1::Time);
    }
    last_receive_=received;
    last_wall_=wall;
    if (!bid && !ask && !buys && !sells) return reject(MarketDropV1::EmptyBook);
    if (!std::isfinite(bid) || !std::isfinite(ask) || bid<=0 || ask<=0)
      return reject(MarketDropV1::Price);
    if (!buys || !sells || buys>=1000000000 || sells>=1000000000)
      return reject(MarketDropV1::Quantity);
    const auto tick=decimal(key_.tick);
    auto b=integral(bid/tick,1e9),a=integral(ask/tick,1e9);
    if (!b || !a || *b<1 || *a<1) return reject(MarketDropV1::OffGrid);
    if (*b>=*a) return reject(MarketDropV1::Spread);
    // An absent source clock or day stays unavailable. In particular the
    // TAP timestamp's calendar date is never copied into trading_day.
    quote_=Quote{key_.source,sequence_,key_.venue,key_.instrument,exchange,received,
                 key_.day,*b,*a,buys,sells};
    if (stamp.currency) currency_=stamp.currency;
    stamp_=stamp;
    reason_=MarketDropV1::None;
    return true;
  }
public:
  explicit ReadOnlyMarketV1(MarketKeyV1 key={}):key_(key) {}
  bool subscribe() override {
    const auto& s=key_.source;
    if (active_ || closed_ || !s.tenant || !s.feed || !s.partition || !s.epoch ||
        !key_.venue || !key_.instrument || !key_.exchange || !key_.product || !key_.contract ||
        !key_.tick.positive() || (key_.vendor!=Vendor::Ctp && key_.vendor!=Vendor::Tap) ||
        (key_.vendor==Vendor::Tap && key_.allow_blank_exchange) ||
        (key_.utc_offset_minutes && (*key_.utc_offset_minutes < -840 || *key_.utc_offset_minutes>840)) ||
        (!key_.day.valid() && (key_.vendor==Vendor::Ctp || key_.day!=contracts::TradingDayV1{})))
      return false;
    active_=true;
    return true;
  }
  void disconnect() { active_=false;closed_=true;quote_.reset(); }
  bool unsubscribe() override {
    if (!active_) return false;
    disconnect();
    return true;
  }
  const Quote* latest() const override { return quote_ ? &*quote_ : nullptr; }
  const MarketStampV1* stamp() const { return quote_ ? &stamp_ : nullptr; }
  MarketDropV1 reason() const { return reason_; }

  template<class Depth>
  bool ctp(const Depth& r,U epoch,U received) {
    using namespace market_detail;
    if (!begin(Vendor::Ctp,epoch)) return false;
    if (text(r.InstrumentID)!=key_.contract.view() ||
        (text(r.ExchangeID)!=key_.exchange.view() && !(key_.allow_blank_exchange && blank(r.ExchangeID))) ||
        date(text(r.TradingDay))!=key_.day.yyyymmdd) return reject(MarketDropV1::Identity);
    const auto ms=time_of_day(text(r.UpdateTime),r.UpdateMillisec);
    const auto action=date(text(r.ActionDay));
    if (!ms || (!action && !blank(r.ActionDay))) return reject(MarketDropV1::Time);
    if (r.BidVolume1<0 || r.AskVolume1<0) return reject(MarketDropV1::Quantity);
    return publish({action,*ms,0,{}},received,r.BidPrice1,r.AskPrice1,U(r.BidVolume1),U(r.AskVolume1));
  }

  template<class Depth>
  bool tap(const Depth& r,U epoch,U received) {
    using namespace market_detail;
    if (!begin(Vendor::Tap,epoch)) return false;
    const auto& c=r.Contract;
    const auto currency=text(r.CurrencyNo);
    if (text(c.Commodity.ExchangeNo)!=key_.exchange.view() || c.Commodity.CommodityType!='F' ||
        text(c.Commodity.CommodityNo)!=key_.product.view() || text(c.ContractNo1)!=key_.contract.view() ||
        !blank(c.ContractNo2) || !blank(c.StrikePrice1) || !blank(c.StrikePrice2) ||
        c.CallOrPutFlag1!='N' || c.CallOrPutFlag2!='N' ||
        (currency.empty() && !blank(r.CurrencyNo)) ||
        (!currency.empty() && (currency.size()!=3 || currency.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ")!=Text::npos ||
                               (currency_ && currency!=currency_.view())))) return reject(MarketDropV1::Identity);
    const auto t=text(r.DateTimeStamp);
    if (t.size()!=23 || t[10]!=' ' || t[19]!='.' || t.substr(20).find_first_not_of("0123456789")!=Text::npos)
      return reject(MarketDropV1::Time);
    const auto d=date(t.substr(0,10));
    const auto ms=time_of_day(t.substr(11,8),int(digits(t.substr(20))));
    if (!d || !ms) return reject(MarketDropV1::Time);
    return publish({d,*ms,r.TradingState,Id(currency)},received,
                   r.QBidPrice[0],r.QAskPrice[0],r.QBidQty[0],r.QAskQty[0]);
  }
};
}
