#pragma once

#include <gtrader/execution_projection/continuous_trading_v1.hpp>
#include <array>
#include <charconv>
#include <string_view>

namespace market_source {
using U=std::uint64_t;
using Book=gtrader::execution_projection::RollingAccountsV1;
constexpr std::string_view alphabet="ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-";

inline bool code(std::string_view text) {
  return !text.empty() && text.size()<=24 && text[0]>='A' && text[0]<='Z' &&
      text.find_first_not_of(alphabet)==std::string_view::npos;
}
inline bool numeric(std::string_view text,U& value) {
  const auto result=std::from_chars(text.begin(),text.end(),value);
  return result.ec==std::errc{} && result.ptr==text.end();
}
inline bool date(std::string_view text,U& value) {
  return text.size()==8 && numeric(text,value) && value>=10000000 &&
      gtrader::contracts::TradingDayV1{2,1,std::uint32_t(value)}.valid();
}

// Mirrors management/server/internal/marketwire.Terms. Parse and validate
// on the pipe thread. The owner receives only a prebuilt, immutable segment.
struct Snapshot {
  Book::Tariff tariff;
  std::string account,contract,currency;
  U digits{},coefficient{},scale{},multiplier{},initial{},mark_ticks{},numerator{},denominator{};
  Book::Rounding rounding{};

  bool operator==(const Snapshot&) const=default;
  bool same_instrument(const Snapshot& peer) const {
    return account==peer.account && contract==peer.contract && currency==peer.currency &&
        digits==peer.digits && coefficient==peer.coefficient && scale==peer.scale &&
        multiplier==peer.multiplier && initial==peer.initial && rounding==peer.rounding;
  }
  void set_units(gtrader::contracts::MarketReferenceV1& r) const {
    r.instrument.price_tick={std::int64_t(coefficient),std::uint8_t(scale)};
    r.instrument.contract_multiplier={std::int64_t(multiplier),0};
    r.currency.code=currency;
    r.currency.minor_units=std::uint8_t(digits);
  }
  static std::optional<Snapshot> parse(std::string_view raw,U day,bool marked) {
    std::array<std::string_view,19> f{};
    for (auto& field:f) {
      const auto pos=raw.find(',');
      if ((pos==std::string_view::npos)!=(&field==&f.back())) return {};
      field=raw.substr(0,pos);
      if (field.empty()) return {};
      raw.remove_prefix(pos==std::string_view::npos?raw.size():pos+1);
    }
    const auto amount=[](std::string_view text,U& n) {
      return numeric(text,n) && n<=INT64_MAX && (text.size()==1 || text.front()!='0');
    };
    const auto rate=[&](std::string_view text,std::optional<U>& r) {
      return text=="-" || amount(text,r.emplace());
    };
    Snapshot s;
    auto& t=s.tariff;
    if (!amount(f[0],t.version) || f[1].size()<6 || f[1].size()>18 || !numeric(f[1],t.account) ||
        !code(f[2]) || f[3].size()!=3 || f[3].find_first_not_of(alphabet.substr(0,26))!=std::string_view::npos ||
        !amount(f[4],s.digits) || s.digits>8 || !amount(f[5],s.coefficient) || !s.coefficient ||
        !amount(f[6],s.scale) || s.scale>8 || !amount(f[7],s.multiplier) || !s.multiplier ||
        !amount(f[8],s.initial) || !s.initial || !amount(f[9],t.fill_ticks) ||
        !amount(f[10],s.mark_ticks) || !amount(f[11],t.risk_margin) || !amount(f[12],t.open_fee) ||
        !rate(f[13],t.close_today) || !rate(f[14],t.close_yesterday) ||
        !amount(f[15],s.numerator) || !amount(f[16],s.denominator) || !s.denominator ||
        !date(f[18],t.day) || t.day!=day || !t.valid()) return {};
    if (marked ? (!s.mark_ticks || !s.numerator) :
                 (s.mark_ticks || s.numerator || s.denominator!=1)) return {};
    if (f[17]=="half_up") s.rounding=Book::Rounding::HalfUp;
    else if (f[17]=="half_even") s.rounding=Book::Rounding::HalfEven;
    else if (f[17]=="truncate") s.rounding=Book::Rounding::Truncate;
    else return {};
    s.account=f[1];
    s.contract=f[2];
    s.currency=f[3];
    return s;
  }
};
} // namespace market_source
