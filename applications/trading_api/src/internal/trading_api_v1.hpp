#pragma once

#include <cstdint>
#include <memory>

namespace gtrader::client::v1 {

using Id = std::uint64_t;
enum class Side { Buy = 1, Sell = 2 };
enum class Status { Working, PartFilled, CancelPending, Filled, Cancelled };
enum class Submit { Queued, WrongThread, InvalidRequestId, QueueFull };
enum class Error {
  Ok, NotLoggedIn, AlreadyLoggedIn, WrongAccount, InvalidOrder, DuplicateRef,
  RiskLimit, Capacity, UnknownOrder, NotCancellable, Frozen, Unavailable
};

struct Session {
  Id account, venue, instrument;
  std::uint32_t trading_day;
};
struct InputOrder {
  Id order_ref, instrument;
  Side side;
  std::int64_t limit_ticks;
  Id lots;
};
struct Order {
  InputOrder input;
  Status status;
  Id filled, cancelled;
};
struct Trade {
  Id trade_id, order_ref, lots;
  std::int64_t price_ticks;
};
struct TradingAccount {
  Id account;
  char currency[4];
  std::int64_t balance_minor, available_minor;
  std::uint8_t decimal_places;
};
struct Position {
  Id instrument;
  std::int64_t net_lots;
  Id reserved_lots;
};

// Callbacks run on the owner thread. Copy borrowed rows before returning.
// A null query row with last=true represents an empty result or an error.
struct TraderSpi {
  virtual ~TraderSpi() = default;
  virtual void OnRspUserLogin(const Session*, Error, Id) noexcept {}
  virtual void OnRspUserLogout(Error, Id) noexcept {}
  virtual void OnRspOrderInsert(const InputOrder&, Error, Id) noexcept {}
  virtual void OnRspOrderAction(Id /* order_ref */, Error, Id) noexcept {}
  virtual void OnRspQryOrder(const Order*, Error, Id, bool /* last */) noexcept {}
  virtual void OnRspQryTrade(const Trade*, Error, Id, bool) noexcept {}
  virtual void OnRspQryInvestorPosition(const Position*, Error, Id, bool) noexcept {}
  virtual void OnRspQryTradingAccount(const TradingAccount*, Error, Id, bool) noexcept {}
  virtual void OnRtnOrder(const Order&) noexcept {}
  virtual void OnRtnTrade(const Trade&) noexcept {}
  virtual void OnRspError(Error, Id /* request_id or zero for unsolicited errors */) noexcept {}
};

// One owner thread. Queued only confirms local receipt. Request IDs must be
// nonzero. DispatchOne processes one request and never nests callbacks.
struct TraderApi {
  virtual ~TraderApi() = default;
  virtual Submit ReqUserLogin(Id account, Id request_id) = 0;
  virtual Submit ReqUserLogout(Id request_id) = 0;
  virtual Submit ReqOrderInsert(InputOrder order, Id request_id) = 0;
  virtual Submit ReqOrderAction(Id order_ref, Id request_id) = 0;
  virtual Submit ReqQryOrder(Id request_id) = 0;
  virtual Submit ReqQryTrade(Id request_id) = 0;
  virtual Submit ReqQryInvestorPosition(Id request_id) = 0;
  virtual Submit ReqQryTradingAccount(Id request_id) = 0;
  virtual bool DispatchOne() = 0;
};

} // namespace gtrader::client::v1
