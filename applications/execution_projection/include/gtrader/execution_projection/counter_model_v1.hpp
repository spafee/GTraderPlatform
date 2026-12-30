#pragma once

#include <gtrader/execution_projection/memory_route_fact_v1.hpp>
#include <gtrader/strategy_sim/in_memory_quote_evaluator_v1.hpp>
#include <algorithm>
#include <array>
#include <cmath>
#include <optional>
#include <string_view>
#include <variant>

namespace gtrader::execution_projection::counter {
using U=std::uint64_t;
using Side=contracts::Side;
using Scope=MemoryScopeV1;
using Fact=MemoryRouteFactV1;
using Quote=strategy_sim::NormalizedTopOfBookV1;
using Text=std::string_view;
using Amount=std::int64_t; // Signed minor units of the bound currency.

enum class Vendor { Ctp,Tap,Ibkr,Cqg,Fix };
enum class Offset { Unknown,Open,Close,CloseToday,CloseYesterday,Net };
enum class SessionEvent { Heartbeat,Reply,Logout,Invalid };
enum class Stage { Offline,Connecting,Synchronizing,Ready,Restricted,ReadOnly,Frozen };
enum class State { Unknown,Pending,Working,Partial,Filled,Cancelled,Rejected,CancelPending };
enum class Query { Instrument,Funds,Position,Order,Trade };
enum class Direction { Long,Short };
enum class Outcome { Applied,Duplicate,Pending,Frozen };

// Fixed, owning bytes. Keep leading blanks and zeros. Never truncate an ID.
class Id {
  // The full 80 bytes are payload. Use view() with its explicit length.
  std::array<char,80> data{};
  unsigned char size_{};
public:
  Id()=default;
  explicit Id(Text value) {
    if (value.size()<=data.size() && value.find('\0')==Text::npos) {
      std::copy(value.begin(),value.end(),data.begin());
      size_=static_cast<unsigned char>(value.size());
    }
  }
  Text view() const { return {data.data(),size_}; }
  explicit operator bool() const { return size_!=0; }
  bool operator==(const Id&) const=default;
};

// Strings and reference data are owned once at cold binding, never per order.
// One binding represents one account, instrument, source and trading day.
struct Binding {
  Vendor vendor{};
  Scope scope{};
  contracts::MarketReferenceV1 reference;
  Id broker,user,investor,cash_account,exchange,product,contract,currency_group;
  contracts::TradingDayV1 day() const {
    const auto& c=reference.calendar;
    return {c.id,c.revision,static_cast<std::uint32_t>(scope.trading_day)};
  }
  bool valid() const {
    const auto& s=scope;
    const auto& b=reference.book;
    const auto& i=reference.instrument;
    return reference.valid() && s.trading_day<=99991231 && day().valid() &&
      s.tenant_id==b.tenant_id && s.account_id==b.account_id && s.book_id==b.book_id &&
      s.venue_id==i.venue_id && s.instrument_id==i.instrument_id && s.venue_session_id &&
      s.producer_id && s.partition_key && s.epoch && s.feed_id && s.feed_partition &&
      s.feed_epoch && user && investor && cash_account && exchange && product && contract &&
      ((vendor==Vendor::Tap && currency_group) ||
       (broker && (vendor==Vendor::Ctp || vendor==Vendor::Ibkr ||
                   vendor==Vendor::Cqg || vendor==Vendor::Fix)));
  }
};

// No rounding of off-grid prices or silent substitution for absent balances.
inline double decimal(contracts::DecimalV1 d) {
  double scale=1;
  for (unsigned i=0;i<d.scale;++i) scale*=10;
  return double(d.coefficient)/scale;
}
inline std::optional<Amount> integral(double units,double bound) {
  if (!std::isfinite(units) || std::abs(units)>bound ||
      std::abs(units-std::round(units))>0.000001) return {};
  return std::llround(units);
}
inline std::optional<Amount> ticks(const Binding& b,double price) {
  if (!(price>0)) return {};
  auto n=integral(price/decimal(b.reference.instrument.price_tick),1e9);
  return n && *n>0 ? n : std::nullopt;
}
inline std::optional<Amount> money(const Binding& b,double value) {
  double scale=1;
  for (unsigned i=0;i<b.reference.currency.minor_units;++i) scale*=10;
  return integral(value*scale,9007199254740991.);
}

// Protocol upper bound. Market and account restrictions further narrow the set.
struct Capabilities {
  bool close{},close_today{},close_yesterday{};
  bool amend{}; // One native request. A separate, explicit grant is mandatory.
  bool net{}; // Explicit non-designated intent, never a fallback for open or close.
  bool supports(Offset offset) const {
    switch (offset) {
      case Offset::Open: return true;
      case Offset::Close: return close;
      case Offset::CloseToday: return close_today;
      case Offset::CloseYesterday: return close_yesterday;
      case Offset::Net: return net;
      default: return false;
    }
  }
};
inline Capabilities capabilities(Vendor vendor) {
  if (vendor==Vendor::Ctp) return {true,true,true,true};
  if (vendor==Vendor::Tap) return {true,true,false,true,true};
  if (vendor==Vendor::Ibkr || vendor==Vendor::Cqg || vendor==Vendor::Fix)
    return {false,false,false,true};
  return {};
}

enum class Restriction { None,QueryFailure,MarketData,UnmatchedReport,UncertainAction };
struct Permit {
  Scope scope{};
  U segment{},connection{},first_event{};
  bool exclusive{};
  bool atomic_amend{}; // The controller has verified this market/account profile.
};
struct Ticket {
  U segment{},order{},issuer{}; // Process-local activation identity. Never restored from a log.
  bool operator==(const Ticket&) const=default;
};
struct Submit {
  Ticket ticket{};
  Fact command{};
  Id reference;
  Offset offset{};
};
struct Cancel {
  Ticket ticket{};
  Fact command{};
};
struct Report {
  Ticket ticket{};
  Scope scope{};
  Fact fact{};
  Id reference,system,execution;
  char server{};
  Offset offset{};
};
struct Book { double bid{},ask{}; U bid_lots{},ask_lots{}; };
// An adapter that already validated both prices against this binding's
// price tick can hand the integer levels directly to the gateway.
struct TickBook { Amount bid{},ask{}; U bid_lots{},ask_lots{}; };
struct Clock {
  U connection{},sequence{},exchange_ns{},receive_ns{};
};
struct Instrument {
  contracts::DecimalV1 tick{},multiplier{};
  bool tradable{};
  char native_close_mode{};
};
struct Funds {
  Id currency,group;
  std::optional<Amount> balance,available;
  std::optional<Amount> equity,margin,frozen_margin,frozen_cash,frozen_fee,frozen_total,commission;
  std::optional<Amount> purchasing_power,net_value,margin_excess;
};
struct Position {
  Direction direction{};
  U lots{};
  std::optional<U> today,prior_at_open,long_frozen,short_frozen;
  Id detail;
  char native_date{};
};
struct Order {
  Id reference,system;
  char server{};
  Side side{};
  Offset offset{};
  State state{};
  Amount limit_ticks{};
  U lots{},filled{};
  int front{},session{};
  char native_state{},native_submit{};
  U cancel_id{};
  bool operator==(const Order&) const=default;
  Id report_id{}; // Present when status and trade events share an execution ID namespace.
  Id native_system{}; // CQG version order_id. Empty denotes the original chain ID.
};
// Quantities are total order lots, including all executions already booked.
// Revision is the expected currently active counter revision, starting at 1.
struct Amend {
  Ticket ticket{};
  U id{},revision{},lots{};
  Amount limit_ticks{};
  Id reference{}; // New for FIX/CQG. Otherwise use the existing reference.
  bool operator==(const Amend&) const=default;
};
struct AmendCommand {
  Ticket ticket{};
  Order current{};
  U id{},revision{},lots{};
  Amount limit_ticks{};
  Id reference{};
};
inline bool valid_amend_command(const AmendCommand& c) {
  const auto& o=c.current;
  return c.ticket.segment && c.ticket.order && c.ticket.issuer && c.id && c.revision &&
      c.revision<UINT64_MAX && o.reference && o.system && c.reference &&
      (o.state==State::Working || o.state==State::Partial) && !o.cancel_id &&
      (o.side==Side::Buy || o.side==Side::Sell) && o.offset!=Offset::Unknown &&
      o.lots>o.filled && o.limit_ticks>0 && c.lots>o.filled && c.lots<=INT32_MAX &&
      c.limit_ticks>0 && c.limit_ticks<=1000000000 &&
      (c.lots!=o.lots || c.limit_ticks!=o.limit_ticks);
}
enum class AmendState { Unknown,Pending,Accepted,Rejected };
struct AmendReport {
  U id{};
  Id previous,reference,system;
  char server{};
  AmendState state{};
  U lots{},filled{};
  Amount limit_ticks{};
  int error{};
  Id report_id{};
  std::optional<Side> side{};
  std::optional<Offset> offset{};
  std::optional<bool> partial{};
  Id native_system{};
  bool operator==(const AmendReport&) const=default;
};
enum class AmendResult { Refused,Requested,Replay,Pending,Accepted,Rejected,Unknown,Frozen };
struct WorkingTerms {
  Id reference{};
  U revision{1},lots{},filled{},pending{};
  Amount limit_ticks{};
  bool unknown{};
  bool operator==(const WorkingTerms&) const=default;
};
struct Trade {
  Id reference,system,execution;
  char server{};
  Side side{};
  Offset offset{};
  Amount price_ticks{};
  U lots{};
  // Present on FIX trade reports which also carry the order economics.
  struct Terms { U original,cumulative; Amount limit; bool operator==(const Terms&) const=default; };
  bool operator==(const Trade&) const=default;
  std::optional<Terms> terms{};
  Id native_system{};
};
using Row=std::variant<Instrument,Funds,Position,Order,Trade>;
struct Request {
  Query kind{};
  U connection{},id{};
  bool operator==(const Request&) const=default;
};
struct Page {
  Request request{};
  bool last{};
  int error{};
};
}
