#pragma once
#include <gtrader/execution_projection/memory_business_group_v1.hpp>
#include <charconv>
#include <fstream>
#include <map>
#include <stdexcept>

namespace gtrader::continuous_sim {

// A pinned offline policy can restrict this simulator. It cannot grant a
// counter session or override the capital, margin or commission ledger.
class PolicyV2 final {
  using U=std::uint64_t;
  static bool date(U day) noexcept {
    return day>=10000000 && day<=99999999 &&
        contracts::TradingDayV1{2,1,std::uint32_t(day)}.valid();
  }
  U first_=10000101,last_=99991231,max_order_=2,max_account_=UINT64_MAX;
  bool external_{};
public:
  static constexpr U version=11,reference_version=1,margin=100,fee=2;
  U first() const noexcept { return first_; }
  U last() const noexcept { return last_; }
  U max_order() const noexcept { return max_order_; }
  U max_account() const noexcept { return max_account_; }
  bool external() const noexcept { return external_; }

  // Bind one version to the whole simulation including the following day.
  // An explicit file never falls back to defaults on error.
  static PolicyV2 load(const std::filesystem::path& path,U day,U next_day) {
    PolicyV2 p;
    if (!path.empty()) {
      std::ifstream input(path,std::ios::binary);
      std::array<char,1025> bytes{};
      input.read(bytes.data(),bytes.size());
      if (input.bad() || !input.eof() || !input.gcount())
        throw std::runtime_error("unavailable or oversized offline policy");
      std::string_view data(bytes.data(),std::size_t(input.gcount()));
      std::map<std::string_view,U> fields;
      while (!data.empty()) {
        auto line=data.substr(0,data.find('\n'));
        data.remove_prefix(line.size()+(line.size()!=data.size()));
        if (line.ends_with('\r')) line.remove_suffix(1);
        const auto split=line.find('=');
        if (!split || split==line.npos) throw std::runtime_error("invalid policy field");
        U value{};
        const auto end=line.data()+line.size();
        const auto parsed=std::from_chars(line.data()+split+1,end,value);
        if (parsed.ec!=std::errc{} || parsed.ptr!=end ||
            !fields.emplace(line.substr(0,split),value).second)
          throw std::runtime_error("duplicate or invalid policy field");
      }
      auto take=[&](std::string_view key) {
        auto entry=fields.extract(key);
        if (entry.empty()) throw std::runtime_error("missing policy field");
        return entry.mapped();
      };
      p.first_=take("valid_from");
      p.last_=take("valid_through");
      p.max_order_=take("max_order_lots");
      p.max_account_=take("max_account_lots");
      if (take("schema")!=2 || take("version")!=version ||
          take("reference_version")!=reference_version || take("tenant")!=1 ||
          take("allow_buy")!=1 || take("margin_per_lot")!=margin ||
          take("fee_per_lot")!=fee || !fields.empty() || !p.max_order_ ||
          !p.max_account_ || !date(p.first_) || !date(p.last_))
        throw std::runtime_error("unsupported or denied offline policy");
      p.external_=true;
    }
    if (!date(day) || !date(next_day) || day>next_day || day<p.first_ || next_day>p.last_)
      throw std::runtime_error("offline policy outside trading days");
    return p;
  }

  // Validate each complete binding before its first quote, using pinned
  // memory only. Reloading a modified file between segments is forbidden.
  bool permits(const execution_projection::BusinessGroupConfigV1& c) const noexcept {
    if (!c.group.valid() || c.group.tenant!=1 || c.group.revision!=version ||
        c.partitions.empty()) return false;
    const auto day=c.partitions.front().scope.trading_day;
    if (!date(day) || day<first_ || day>last_) return false;
    for (const auto& p:c.partitions) {
      const auto& h=p.scope;
      const auto& r=p.reference;
      const auto& s=p.strategy;
      if (h.trading_day!=day || h.tenant_id!=c.group.tenant || !r.valid() ||
          r.book.tenant_id!=h.tenant_id || r.book.account_id!=h.account_id ||
          r.book.book_id!=h.book_id || h.venue_id!=r.instrument.venue_id ||
          h.instrument_id!=r.instrument.instrument_id ||
          s.account!=h.account_id || s.book!=h.book_id ||
          s.venue!=h.venue_id || s.instrument!=h.instrument_id ||
          s.side!=contracts::Side::Buy || !s.lots || s.lots>max_order_ ||
          s.lots>p.limit || p.limit>max_account_ ||
          r.book.revision!=reference_version || r.currency.revision!=reference_version ||
          r.calendar.revision!=reference_version || r.instrument.revision!=reference_version ||
          r.currency.code!="USD" || r.currency.minor_units!=2) return false;
    }
    return true;
  }
};
} // namespace gtrader::continuous_sim
