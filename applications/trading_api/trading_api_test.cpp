#include <cstdio>
#include "src/internal/offline_trader_v1.hpp"
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <stdexcept>
#include <thread>
#include <vector>

using namespace gtrader::client::v1;

struct Client final : TraderSpi {
  OfflineTrader* api{};
  Error error{};
  Id request{}, notifications{}, alarms{}, ends{}, rows{};
  Order order{};
  Position position{};
  std::vector<Id> trades;

  void response(Error e, Id id) {
    request = id;
    error = e;
  }
  void OnRspUserLogin(const Session* s, Error e, Id id) noexcept override {
    assert((e == Error::Ok) == bool(s));
    if (s) assert(s->account == 10 && s->trading_day == 20261229);
    response(e, id);
  }
  void OnRspUserLogout(Error e, Id id) noexcept override { response(e, id); }
  void OnRspOrderInsert(const InputOrder&, Error e, Id id) noexcept override {
    assert(!api->DispatchOne());
    assert(api->Fill({}) == Delivery::Busy);
    response(e, id);
  }
  void OnRspOrderAction(Id, Error e, Id id) noexcept override { response(e, id); }
  void OnRtnOrder(const Order& o) noexcept override {
    assert(error == Error::Ok);
    order = o;
    ++notifications;
  }
  void OnRtnTrade(const Trade& t) noexcept override { trades.push_back(t.trade_id); }
  void OnRspQryInvestorPosition(const Position* p, Error e, Id id, bool last) noexcept override {
    assert(p && last && e == Error::Ok);
    position = *p;
    response(e, id);
  }
  void OnRspQryOrder(const Order* o, Error e, Id id, bool last) noexcept override {
    if (o) { order = *o; ++rows; }
    ends += last;
    response(e, id);
  }
  void OnRspQryTrade(const Trade* t, Error e, Id id, bool last) noexcept override {
    if (t) trades.push_back(t->trade_id);
    ends += last;
    response(e, id);
  }
  void OnRspQryTradingAccount(const TradingAccount* a, Error e, Id id, bool last) noexcept override {
    assert(!a && last);
    response(e, id);
  }
  void OnRspError(Error e, Id id) noexcept override {
    assert(e == Error::Frozen && !id);
    ++alarms;
  }
  void check(Submit result, Id id, Error expected = Error::Ok) {
    assert(result == Submit::Queued);
    assert(api->DispatchOne());
    if (error != expected) std::fprintf(stderr, "request %llu error %d expected %d\n", static_cast<unsigned long long>(id), int(error), int(expected));
    assert(request == id && error == expected);
  }
};

int main() {
  Client c;
  try {
    CreateOfflineTrader(c, {10, 7, 99, 20260229}, 4);
    assert(false);
  } catch (const std::invalid_argument&) {}
  auto venue = CreateOfflineTrader(c, {10, 7, 99, 20261229}, 4);
  c.api = venue.get();
  TraderApi& api = *venue;
  const InputOrder buy{20, 99, Side::Buy, 100, 4};
  const InputOrder sell{21, 99, Side::Sell, 100, 2};
  assert(api.ReqQryOrder(0) == Submit::InvalidRequestId);
  std::thread other([&] {
    assert(api.ReqUserLogin(10, 1) == Submit::WrongThread);
    assert(!api.DispatchOne() && venue->Fill({}) == Delivery::WrongThread);
  });
  other.join();
  c.check(api.ReqOrderInsert(buy, 1), 1, Error::NotLoggedIn);
  c.check(api.ReqUserLogin(11, 2), 2, Error::WrongAccount);
  c.check(api.ReqUserLogin(10, 3), 3);
  c.check(api.ReqQryOrder(4), 4);
  assert(c.ends == 1 && !c.rows);
  c.check(api.ReqQryTradingAccount(5), 5, Error::Unavailable);
  c.check(api.ReqOrderInsert({20, 98, Side::Buy, 100, 1}, 6), 6, Error::InvalidOrder);
  assert(api.ReqOrderInsert(buy, 7) == Submit::Queued);
  assert(api.ReqOrderInsert(buy, 8) == Submit::Queued);
  OfflineTrader::Admission accepted{};
  assert(!c.notifications && venue->DispatchWithAdmission(accepted) && c.request == 7);
  assert(accepted.order.order_ref==buy.order_ref && accepted.order.limit_ticks==buy.limit_ticks &&
         accepted.order.lots==4 && accepted.slot && accepted.token && accepted.request==7);
  assert(c.notifications == 1 && c.order.status == Status::Working);
  assert(venue->DispatchWithAdmission(accepted) && c.error == Error::DuplicateRef && c.notifications == 1);
  assert(!accepted.slot && !accepted.token && !accepted.request);
  c.check(api.ReqOrderInsert(sell, 9), 9, Error::RiskLimit);
  c.check(api.ReqQryInvestorPosition(10), 10);
  assert(c.position.reserved_lots == 4 && !c.position.net_lots);
  assert(venue->Fill({100, 20, 1, 99}) == Delivery::Applied);
  assert(venue->Fill({100, 20, 1, 99}) == Delivery::Replay);
  assert(c.trades.size() == 1 && c.order.status == Status::PartFilled);
  c.check(api.ReqOrderAction(20, 11), 11);
  assert(venue->Fill({101, 20, 1, 100}) == Delivery::Applied);
  assert(c.order.status == Status::CancelPending && c.order.filled == 2);
  assert(venue->ConfirmCancel(20, 2) == Delivery::Applied);
  assert(c.order.status == Status::Cancelled && c.order.cancelled == 2);
  c.check(api.ReqQryInvestorPosition(12), 12);
  assert(c.position.reserved_lots == 2 && c.position.net_lots == 2);
  c.check(api.ReqUserLogout(13), 13);
  assert(venue->Fill({102, 20, 1, 100}) == Delivery::Applied);
  assert(venue->ConfirmCancel(20, 2) == Delivery::Replay);
  assert(c.trades.size() == 2);
  c.check(api.ReqUserLogin(10, 14), 14);
  c.check(api.ReqQryOrder(15), 15);
  assert(c.order.cancelled == 1 && c.order.filled == 3);
  c.check(api.ReqOrderInsert(sell, 16), 16);
  assert(venue->Fill({103, 21, 2, 101}) == Delivery::Applied);
  assert(c.order.status == Status::Filled);
  c.check(api.ReqQryInvestorPosition(17), 17);
  assert(c.position.net_lots == 1 && c.position.reserved_lots == 1);
  c.ends = c.rows = 0;
  c.trades.clear();
  c.check(api.ReqQryOrder(18), 18);
  assert(c.rows == 2 && c.ends == 1);
  c.check(api.ReqQryTrade(19), 19);
  assert(c.ends == 2 && c.trades == std::vector<Id>({100, 101, 102, 103}));
  assert(venue->Fill({103, 21, 1, 101}) == Delivery::Frozen && c.alarms == 1);
  c.check(api.ReqOrderInsert(buy, 20), 20, Error::Frozen);
  c.check(api.ReqQryInvestorPosition(21), 21);
  assert(c.position.net_lots == 1 && c.position.reserved_lots == 1);
  for (Id i = 1; i <= 128; ++i) assert(api.ReqQryOrder(i) == Submit::Queued);
  assert(api.ReqUserLogout(129) == Submit::QueueFull);
  for (Id i = 1; i <= 128; ++i) assert(api.DispatchOne() && c.request == i);
  assert(!api.DispatchOne());
}
