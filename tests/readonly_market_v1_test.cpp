#include <gtrader/execution_projection/readonly_market_v1.hpp>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <type_traits>

using namespace gtrader::execution_projection::counter;
static_assert(std::is_base_of_v<IMarketDataGateway,ReadOnlyMarketV1>);
static_assert(!std::is_base_of_v<ITradeGateway,ReadOnlyMarketV1>);

namespace {
void check(bool ok,int line) {
  if (!ok) { std::fprintf(stderr,"market check failed at %d\n",line); std::exit(1); }
}
#define CHECK(expr) check((expr),__LINE__)

// SDK-shaped fixtures. Exercises the same decoders as the two live drivers.
struct Ctp {
  char InstrumentID[12]="cu2703",ExchangeID[9]="SHFE",TradingDay[9]="20261231";
  char ActionDay[9]="20261230",UpdateTime[9]="21:03:04";
  int UpdateMillisec=500;
  double BidPrice1=70200,AskPrice1=70210;
  int BidVolume1=12,AskVolume1=14;
};
struct Tap {
  struct {
    struct { char ExchangeNo[11]="NYMEX",CommodityType='F',CommodityNo[11]="CL"; } Commodity;
    char ContractNo1[11]="2702",ContractNo2[11]{},StrikePrice1[11]{},StrikePrice2[11]{};
    char CallOrPutFlag1='N',CallOrPutFlag2='N';
  } Contract;
  char DateTimeStamp[24]="2026-12-30 22:55:36.918",TradingState=0,CurrencyNo[11]{};
  double QBidPrice[2]={70.15,70.14},QAskPrice[2]={70.16,70.17};
  unsigned QBidQty[2]={7,99},QAskQty[2]={9,98};
};

MarketKeyV1 ctp_key() {
  return {Vendor::Ctp,{1,2,3,4},11,123,Id("SHFE"),Id("cu"),Id("cu2703"),{10,0},{17,1,20261231},true,480};
}
MarketKeyV1 tap_key() {
  return {Vendor::Tap,{1,7,8,9},23,987,Id("NYMEX"),Id("CL"),Id("2702"),{1,2},{}};
}
void ctp_depth() {
  auto key=ctp_key();
  ReadOnlyMarketV1 md(key);
  IMarketDataGateway& view=md;
  Ctp c;
  constexpr U received=1798635800000000000ULL;
  CHECK(!md.ctp(c,4,received) && !view.latest());
  CHECK(view.subscribe() && !view.subscribe());
  CHECK(md.ctp(c,4,received));
  auto q=view.latest();
  CHECK(q && q->source==key.source && q->instrument==123 && q->venue==11 && q->sequence==1);
  CHECK(q->trading_day==key.day && q->bid_ticks==7020 && q->ask_ticks==7021);
  CHECK(q->bid_lots==12 && q->ask_lots==14 && q->receive_time_ns==received);
  CHECK(q->exchange_time_ns==1798635784500000000ULL);
  CHECK(!md.ctp(c,3,received) && view.latest()==q);
  c.BidVolume1=-1;
  CHECK(!md.ctp(c,4,received) && !view.latest());
  c=Ctp{};
  c.ExchangeID[0]=0;
  CHECK(!md.ctp(c,4,received)); // dirty empty exchange
  std::fill_n(c.ExchangeID,9,'\0');
  CHECK(md.ctp(c,4,received) && view.latest()->sequence==4);
  ReadOnlyMarketV1 strict([&]{key.allow_blank_exchange=false;return key;}());
  CHECK(strict.subscribe() && !strict.ctp(c,4,received));
  c=Ctp{}; c.UpdateMillisec=1000;
  CHECK(!md.ctp(c,4,received) && !view.latest());
  c=Ctp{}; c.TradingDay[7]='0';
  CHECK(!md.ctp(c,4,received));
  c=Ctp{}; c.InstrumentID[5]='4';
  CHECK(!md.ctp(c,4,received));
  c=Ctp{}; c.AskPrice1+=0.5;
  CHECK(!md.ctp(c,4,received));
  c=Ctp{};
  CHECK(md.ctp(c,4,received));
  md.disconnect();
  CHECK(!view.latest() && !md.ctp(c,4,received) && !view.subscribe());
}
void undated_ctp() {
  Ctp c;
  ReadOnlyMarketV1 dated(ctp_key()),undated(ctp_key());
  CHECK(dated.subscribe() && undated.subscribe());
  const U received=1798635800000000000ULL;
  CHECK(dated.ctp(c,4,received));
  std::fill_n(c.ActionDay,9,'\0');
  CHECK(!dated.ctp(c,4,received+1) && !dated.latest());
  CHECK(undated.ctp(c,4,received) && !undated.latest()->exchange_time_ns);
  c.UpdateTime[1]='0';
  CHECK(!undated.ctp(c,4,received+1) && !undated.latest());
}
void tap_currency() {
  ReadOnlyMarketV1 md(tap_key());
  Tap t;
  CHECK(md.subscribe());
  t.CurrencyNo[0]='\t';
  CHECK(!md.tap(t,9,100));
  std::copy_n("USD",4,t.CurrencyNo);
  CHECK(md.tap(t,9,101) && md.stamp()->currency.view()=="USD");
  t=Tap{};
  CHECK(md.tap(t,9,102) && !md.stamp()->currency);
  std::copy_n("EUR",4,t.CurrencyNo);
  CHECK(!md.tap(t,9,103) && !md.latest() && md.reason()==MarketDropV1::Identity);
}
void tap_depth() {
  const auto key=tap_key();
  ReadOnlyMarketV1 md(key);
  IMarketDataGateway& view=md;
  Tap t;
  CHECK(view.subscribe() && md.tap(t,9,100));
  auto q=view.latest();
  CHECK(q && q->bid_ticks==7015 && q->ask_ticks==7016 && q->bid_lots==7 && q->ask_lots==9);
  CHECK(!q->trading_day.valid() && !q->exchange_time_ns && q->receive_time_ns==100);
  CHECK(md.stamp()->date==20261230 && md.stamp()->millis==82536918);
  CHECK(!md.stamp()->state && !md.stamp()->currency);
  // A whole callback without L1 must clear the previous book. Neither depth
  // two nor the most recent valid snapshot may be promoted to L1.
  t.QBidPrice[0]=t.QAskPrice[0]=0;
  t.QBidQty[0]=t.QAskQty[0]=0;
  CHECK(!md.tap(t,9,101) && !view.latest() && !md.stamp());
  CHECK(md.reason()==MarketDropV1::EmptyBook);
  t=Tap{};t.TradingState='4';
  CHECK(md.tap(t,9,102) && view.latest()->sequence==3 && md.stamp()->state=='4');
  t.QAskPrice[0]=std::numeric_limits<double>::max();
  CHECK(!md.tap(t,9,103) && !view.latest());
  t=Tap{};t.QAskPrice[0]=t.QBidPrice[0];
  CHECK(!md.tap(t,9,104));
  t=Tap{};t.QBidPrice[0]=NAN;
  CHECK(!md.tap(t,9,105));
  t=Tap{};t.QBidQty[0]=0;
  CHECK(!md.tap(t,9,106));
  t=Tap{};t.Contract.Commodity.CommodityType='O';
  CHECK(!md.tap(t,9,107));
  t=Tap{};t.Contract.ContractNo2[0]='2';
  CHECK(!md.tap(t,9,108));
  t=Tap{};t.Contract.Commodity.ExchangeNo[0]='X';
  CHECK(!md.tap(t,9,109));
  t=Tap{};t.DateTimeStamp[5]='2';
  CHECK(!md.tap(t,9,110));
  t=Tap{};t.DateTimeStamp[22]='7';
  CHECK(!md.tap(t,9,111));
  t=Tap{};
  CHECK(!md.tap(t,9,99));
  CHECK(md.tap(t,9,112));
  CHECK(view.unsubscribe() && !view.latest() && !md.tap(t,9,113));
  CHECK(!view.subscribe()); // a new native subscription needs its own epoch
  auto invalid=key;invalid.tick={0,0};
  CHECK(!ReadOnlyMarketV1(invalid).subscribe());
  invalid=key;invalid.source.partition=0;
  CHECK(!ReadOnlyMarketV1(invalid).subscribe());
}
}
int main() { ctp_depth(); undated_ctp(); tap_depth(); tap_currency(); }
