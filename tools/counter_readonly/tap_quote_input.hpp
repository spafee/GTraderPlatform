#pragma once
#include <algorithm>
#include <array>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <TapQuoteAPI.h>

namespace tap_quote_input {
inline void report(const char* stage,int code=0,unsigned rows=0) {
  ::dprintf(3,"tap_quote=%s code=%d rows=%u\n",stage,code,rows);
}

template<std::size_t N>
bool field(char (&out)[N]) {
  if (!std::cin.getline(out,N) || !out[0]) return false;
  return std::strlen(out)+!std::cin.eof()==static_cast<std::size_t>(std::cin.gcount()) &&
         !std::strchr(out,'\r');
}

// A non-null callback can still carry a zeroed or incomplete commodity.
// Check only the identity. Prices and contract economics are out of scope.
template<std::size_t N>
bool valid_code(const char (&code)[N]) {
  bool nonblank=false;
  for (unsigned char c:code) {
    if (!c) return nonblank;
    if (c<' ' || c==127) return false;
    if (c!=' ') nonblank=true;
  }
  return false; // Missing terminator in the SDK field.
}

inline bool valid_commodity(const TapAPICommodity& key) {
  static constexpr std::array types{
    TAPI_COMMODITY_TYPE_SPOT,TAPI_COMMODITY_TYPE_FUTURES,TAPI_COMMODITY_TYPE_OPTION,
    TAPI_COMMODITY_TYPE_SPREAD_MONTH,TAPI_COMMODITY_TYPE_SPREAD_COMMODITY,
    TAPI_COMMODITY_TYPE_BUL,TAPI_COMMODITY_TYPE_BER,TAPI_COMMODITY_TYPE_STD,
    TAPI_COMMODITY_TYPE_STG,TAPI_COMMODITY_TYPE_PRT,TAPI_COMMODITY_TYPE_BLT,
    TAPI_COMMODITY_TYPE_BRT,TAPI_COMMODITY_TYPE_DIRECTFOREX,TAPI_COMMODITY_TYPE_INDIRECTFOREX,
    TAPI_COMMODITY_TYPE_CROSSFOREX,TAPI_COMMODITY_TYPE_INDEX,TAPI_COMMODITY_TYPE_STOCK,
    TAPI_COMMODITY_TYPE_SPOT_TRADINGDEFER,TAPI_COMMODITY_TYPE_FUTURE_LOCK,
    TAPI_COMMODITY_TYPE_EFP,TAPI_COMMODITY_TYPE_TAS
  };
  return valid_code(key.ExchangeNo) && valid_code(key.CommodityNo) &&
         std::find(types.begin(),types.end(),key.CommodityType)!=types.end();
}

struct Input {
  TAPISTR_40 host{};
  TAPIUINT16 port{};
  TapAPIApplicationInfo app{};
  TapAPIQuoteLoginAuth login{};

  bool read() {
    char number[6]{};
    if (!field(host) || !field(number) || !field(app.AuthCode) || std::strlen(app.AuthCode)!=512 ||
        !field(login.UserNo) || !field(login.Password)) return false;
    const auto end=number+std::strlen(number);
    const auto parsed=std::from_chars(number,end,port);
    if (parsed.ec!=std::errc{} || parsed.ptr!=end || !port) return false;
    std::strcpy(app.KeyOperationLogPath,"./");
    app.IsLogEncryption=APIYNFLAG_YES;
    login.ISModifyPassword=APIYNFLAG_NO;
    login.ISDDA=APIYNFLAG_NO;
    return true;
  }
};
}
