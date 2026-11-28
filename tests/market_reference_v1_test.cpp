#include <gtrader/contracts/market_reference_v1.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>

int main() {
  using namespace gtrader::contracts;
  const MarketReferenceV1 reference{
      {1,1,"USD",2},
      {2,1,"America/New_York"},
      {3,4,5,1},
      {6,7,1,1,2,{1,2},{1,0},{100,0}}};
  assert(reference.valid());
  assert((TradingDayV1{2,1,20240229}.valid()));
  assert((TradingDayV1{2,1,20000229}.valid()));
  assert((!TradingDayV1{2,1,19000229}.valid()));
  assert((!TradingDayV1{2,1,20241301}.valid()));
  assert((!TradingDayV1{2,1,20240431}.valid()));
  assert((!TradingDayV1{2,0,20241128}.valid()));
  assert((DecimalV1{0,9}.valid()));
  assert((!DecimalV1{1,10}.valid()));
  auto bad=reference;
  bad.currency.code="usd";
  assert(!bad.valid());
  bad=reference; bad.currency.revision=0;
  assert(!bad.valid());
  bad=reference; bad.calendar.zone_label="";
  assert(!bad.valid());
  bad=reference; bad.calendar.zone_label="America/ New_York";
  assert(!bad.valid());
  bad=reference; bad.calendar.zone_label=std::string("America/\0York",13);
  assert(!bad.valid());
  bad=reference; bad.calendar.zone_label="/UTC";
  assert(!bad.valid());
  bad=reference; bad.calendar.zone_label="UTC/";
  assert(!bad.valid());
  bad=reference; bad.instrument.price_tick={0,2};
  assert(!bad.valid());
  bad=reference; bad.instrument.quote_currency_id=9;
  assert(!bad.valid());
  bad=reference; bad.instrument.calendar_id=9;
  assert(!bad.valid());
  bad=reference; bad.book.account_id=0;
  assert(!bad.valid());
  bad=reference; bad.book.revision=0;
  assert(!bad.valid());
}
