#pragma once
#include <ThostFtdcMdApi.h>

#include <algorithm>
#include <array>
#include <cfloat>
#include <cstdint>
#include <cstdio>
#include <string_view>

namespace sim_md {
using Text = std::string_view;
constexpr char day[] = "20261229";
constexpr char exchange[] = "SIM";
struct Instrument {
  Text name;
  int base;
};
constexpr std::array<Instrument,4> contracts{{
  {"TEST99",100}, {"TEST98",90}, {"TEST99-C-100",8}, {"TEST-SPD",10}
}};
constexpr int topic = 1;
template<std::size_t N> Text read(const char (&src)[N]) {
  return {src, static_cast<std::size_t>(std::find(src, src+N, '\0')-src)};
}
template<std::size_t N> void put(char (&dst)[N], Text src) {
  const auto n = std::min(N-1, src.size());
  std::copy_n(src.begin(), n, dst);
  dst[n] = 0;
}
inline std::size_t indexOf(Text symbol) {
  for (std::size_t i=0; i<contracts.size(); ++i)
    if (symbol == contracts[i].name) return i;
  return contracts.size();
}

inline void clockTime(char (&target)[9], int tick) {
  const int seconds = 9*3600 + tick/2;
  std::snprintf(target, sizeof target, "%02u:%02u:%02u",
                unsigned(seconds/3600)%24, unsigned(seconds/60)%60, unsigned(seconds)%60);
}

// A bounded synthetic trading day starting at 09:00:00. Each frame represents
// one simulated lot. Subscription changes never reset the day's running totals.
class Market {
  struct Bar {
    double high{}, low{}, turnover{};
  };
  std::array<Bar,contracts.size()> bars{};
  int tick = -1;
  static int price(std::size_t i, int n) {
    constexpr int offsets[] = {0,1,2,1,0,-1,0,1};
    // Keep the second leg stationary so TEST-SPD equals TEST99 minus TEST98.
    return contracts[i].base + (i == 1 ? 0 : offsets[n%8]);
  }
public:
  bool advance() {
    if (tick >= 15*3600*2-1) return false;
    ++tick;
    for (std::size_t i=0; i<bars.size(); ++i) {
      const double last = price(i,tick);
      auto& b = bars[i];
      b.high = tick ? std::max(b.high,last) : last;
      b.low = tick ? std::min(b.low,last) : last;
      b.turnover += last;
    }
    return true;
  }
  CThostFtdcDepthMarketDataField depth(std::size_t i) const {
    CThostFtdcDepthMarketDataField row{};
    put(row.TradingDay,day);
    put(row.ActionDay,day);
    put(row.ExchangeID,exchange);
    put(row.ExchangeInstID,contracts[i].name);
    put(row.InstrumentID,contracts[i].name);
    clockTime(row.UpdateTime,tick);
    row.UpdateMillisec = 500*(tick%2);
    row.LastPrice = price(i,tick);
    row.OpenPrice = price(i,0);
    row.HighestPrice = bars[i].high;
    row.LowestPrice = bars[i].low;
    row.Volume = tick+1;
    row.Turnover = bars[i].turnover;
    row.AveragePrice = row.Turnover / row.Volume;
    row.PreOpenInterest = 1000;
    row.OpenInterest = row.PreOpenInterest + row.Volume;
    row.PreSettlementPrice = row.PreClosePrice = row.SettlementPrice = row.ClosePrice = DBL_MAX;
    row.UpperLimitPrice = row.LowerLimitPrice = row.PreDelta = row.CurrDelta = DBL_MAX;
    row.BandingUpperPrice = row.BandingLowerPrice = DBL_MAX;
#define MD_LEVEL(n) \
    row.BidPrice##n = row.LastPrice - n; row.AskPrice##n = row.LastPrice + n; \
    row.BidVolume##n = n + tick%7; row.AskVolume##n = n + 1 + tick%5
    MD_LEVEL(1);
    MD_LEVEL(2);
    MD_LEVEL(3);
    MD_LEVEL(4);
    MD_LEVEL(5);
#undef MD_LEVEL
    return row;
  }
  CThostFtdcForQuoteRspField inquiry(std::size_t i) const {
    CThostFtdcForQuoteRspField row{};
    put(row.TradingDay,day);
    put(row.ActionDay,day);
    put(row.ExchangeID,exchange);
    put(row.InstrumentID,contracts[i].name);
    clockTime(row.ForQuoteTime,tick);
    std::snprintf(row.ForQuoteSysID, sizeof row.ForQuoteSysID, "MD%u", unsigned(tick*10+i+1));
    return row;
  }
};
} // namespace sim_md
