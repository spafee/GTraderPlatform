#pragma once

#include <cstdint>
#include <string>

namespace gtrader::contracts {

// Logical base-10 value only. No rounding, arithmetic, disk, or wire ABI.
struct DecimalV1 {
  bool operator==(const DecimalV1&) const =default;
  std::int64_t coefficient{};
  std::uint8_t scale{};
  [[nodiscard]] constexpr bool valid() const noexcept { return scale<=9; }
  [[nodiscard]] constexpr bool positive() const noexcept {
    return valid() && coefficient>0;
  }
};

struct CurrencyV1 {
  bool operator==(const CurrencyV1&) const =default;
  std::uint64_t id{},revision{};
  std::string code;
  std::uint8_t minor_units{};
  [[nodiscard]] bool valid() const noexcept {
    if (!id || !revision || code.size()<3 || code.size()>12 ||
        minor_units>9) return false;
    for (const unsigned char c:code)
      if (!((c>='A' && c<='Z') || (c>='0' && c<='9')))
        return false;
    return true;
  }
};

struct CalendarV1 {
  bool operator==(const CalendarV1&) const =default;
  std::uint64_t id{},revision{};
  std::string zone_label;
  // Caller-supplied lexical label; IANA registry membership is not checked.
  [[nodiscard]] bool valid() const noexcept {
    if (!id || !revision || zone_label.empty() ||
        zone_label.size()>64) return false;
    bool segment_start=true;
    for (const unsigned char c:zone_label) {
      if (c=='/') {
        if (segment_start) return false;
        segment_start=true;
        continue;
      }
      const bool letter=(c>='A' && c<='Z') || (c>='a' && c<='z');
      const bool digit=c>='0' && c<='9';
      if (segment_start && !letter) return false;
      if (!(letter || digit || c=='_' || c=='-' || c=='+'))
        return false;
      segment_start=false;
    }
    return !segment_start;
  }
};

struct TradingDayV1 {
  std::uint64_t calendar_id{},calendar_revision{};
  std::uint32_t yyyymmdd{};
  constexpr bool operator==(const TradingDayV1&) const noexcept = default;
  [[nodiscard]] constexpr bool valid() const noexcept {
    if (!calendar_id || !calendar_revision) return false;
    const auto year=yyyymmdd/10000;
    const auto month=(yyyymmdd/100)%100;
    const auto day=yyyymmdd%100;
    if (!year || year>9999 || month<1 || month>12 || day<1)
      return false;
    constexpr std::uint8_t days[12]={31,28,31,30,31,30,31,31,30,31,30,31};
    auto maximum=days[month-1];
    if (month==2 && (year%400==0 || (year%4==0 && year%100!=0)))
      maximum=29;
    return day<=maximum;
  }
};

struct BookV1 {
  bool operator==(const BookV1&) const =default;
  std::uint64_t tenant_id{},account_id{},book_id{},revision{};
  [[nodiscard]] constexpr bool valid() const noexcept {
    return tenant_id && account_id && book_id && revision;
  }
};

struct InstrumentV1 {
  bool operator==(const InstrumentV1&) const =default;
  std::uint64_t venue_id{},instrument_id{},revision{};
  std::uint64_t quote_currency_id{},calendar_id{};
  DecimalV1 price_tick{},lot_size{},contract_multiplier{};
  [[nodiscard]] constexpr bool valid() const noexcept {
    return venue_id && instrument_id && revision && quote_currency_id &&
           calendar_id && price_tick.positive() && lot_size.positive() &&
           contract_multiplier.positive();
  }
};

// One pinned, coherent in-process reference value for an offline strategy.
struct MarketReferenceV1 {
  bool operator==(const MarketReferenceV1&) const =default;
  CurrencyV1 currency;
  CalendarV1 calendar;
  BookV1 book;
  InstrumentV1 instrument;
  [[nodiscard]] bool valid() const noexcept {
    return currency.valid() && calendar.valid() && book.valid() &&
           instrument.valid() &&
           instrument.quote_currency_id==currency.id &&
           instrument.calendar_id==calendar.id;
  }
};

} // namespace gtrader::contracts
