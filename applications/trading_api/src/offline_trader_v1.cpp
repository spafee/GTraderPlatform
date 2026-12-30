#include "internal/offline_trader_v1.hpp"
#include <gtrader/trading_sim/preallocated_risk_oms_v1.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <stdexcept>
#include <thread>
#include <vector>

namespace gtrader::client::v1 {
namespace {
namespace sim = trading_sim;
constexpr Id orders = 256, fills = 4096;
enum class Kind { Login, Logout, Insert, Cancel, Orders, Trades, Position, Account };
struct Request {
  Kind kind;
  Id id, key{};
  InputOrder input{};
};
struct Entry {
  Order row;
  Id slot, token, confirmed{};
};
struct Guard {
  bool& busy;
  explicit Guard(bool& flag) : busy(flag) { busy = true; }
  ~Guard() { busy = false; }
};

} // namespace

class OfflineTraderImpl final : public OfflineTrader {
  TraderSpi& spi;
  const Session scope;
  const Id maxReserved;
  const std::thread::id owner = std::this_thread::get_id();
  sim::PreallocatedRiskOmsV1 oms{1, 2*orders, orders, orders, orders, 1, fills, 1};
  std::array<Request, 128> queue{};
  std::size_t head{}, pending{};
  bool logged{}, busy{}, frozen{};
  Id event{}, budget = fills;
  std::vector<Entry> book;
  std::vector<Trade> history;

  Submit enqueue(Request r) {
    if (owner != std::this_thread::get_id()) return Submit::WrongThread;
    if (!r.id) return Submit::InvalidRequestId;
    if (pending == queue.size()) return Submit::QueueFull;
    queue[(head + pending++) % queue.size()] = r;
    return Submit::Queued;
  }

  Entry* find(Id ref) {
    for (auto& e : book) if (e.row.input.order_ref == ref) return &e;
    return nullptr;
  }

  Delivery freeze() {
    frozen = true;
    if (logged) spi.OnRspError(Error::Frozen, 0);
    return Delivery::Frozen;
  }

  Error insert(InputOrder in) {
    if (frozen) return Error::Frozen;
    if (!in.order_ref || in.instrument != scope.instrument || !in.lots ||
        in.limit_ticks <= 0 || (in.side != Side::Buy && in.side != Side::Sell))
      return Error::InvalidOrder;
    if (find(in.order_ref)) return Error::DuplicateRef;
    // Worst case is one fill per lot, including late fills after cancellation.
    if (book.size() == orders || in.lots > budget) return Error::Capacity;
    const Id slot = 2*book.size() + (in.side == Side::Buy ? 1 : 2);
    const contracts::ExecutionIntentV1 intent{slot, 1, scope.account, 1, scope.venue,
        scope.instrument, static_cast<contracts::Side>(in.side), in.limit_ticks, in.lots, 0};
    const auto prepared = oms.prepare_causal({slot, slot, intent, slot, 1, slot});
    if (prepared.status() == sim::RiskOmsStatusV1::LimitExceeded) return Error::RiskLimit;
    const auto result = oms.apply(prepared);
    if (result.status != sim::RiskOmsStatusV1::Applied || !result.admission) {
      frozen = true;
      return Error::Frozen;
    }
    book.push_back({{in, Status::Working, 0, 0}, slot, result.admission->token});
    budget -= in.lots;
    return Error::Ok;
  }

  Error cancel(Entry* e) {
    if (frozen) return Error::Frozen;
    if (!e) return Error::UnknownOrder;
    if (e->row.status != Status::Working && e->row.status != Status::PartFilled)
      return Error::NotCancellable;
    if (oms.begin_external_cancel(1, e->slot, e->slot) != sim::CancelRequestStatusV1::Accepted) {
      frozen = true;
      return Error::Frozen;
    }
    e->row.status = Status::CancelPending;
    return Error::Ok;
  }

  void respond(Request r, Admission* receipt) {
    const auto id = r.id;
    const auto auth = logged ? Error::Ok : Error::NotLoggedIn;
    switch (r.kind) {
    case Kind::Login: {
      const auto error = logged ? Error::AlreadyLoggedIn :
          r.key == scope.account ? Error::Ok : Error::WrongAccount;
      if (error == Error::Ok) logged = true;
      spi.OnRspUserLogin(error == Error::Ok ? &scope : nullptr, error, id);
      if (error == Error::Ok && frozen) spi.OnRspError(Error::Frozen, 0);
      break;
    }
    case Kind::Logout:
      logged = false;
      spi.OnRspUserLogout(auth, id);
      break;
    case Kind::Insert: {
      const auto error = logged ? insert(r.input) : auth;
      if (receipt && error == Error::Ok)
        *receipt = {r.input, id, book.back().slot, book.back().token};
      spi.OnRspOrderInsert(r.input, error, id);
      if (error == Error::Ok) spi.OnRtnOrder(book.back().row);
      break;
    }
    case Kind::Cancel: {
      auto* e = logged ? find(r.key) : nullptr;
      const auto error = logged ? cancel(e) : auth;
      spi.OnRspOrderAction(r.key, error, id);
      if (error == Error::Ok) spi.OnRtnOrder(e->row);
      break;
    }
    case Kind::Orders:
      if (!logged || book.empty()) spi.OnRspQryOrder(nullptr, auth, id, true);
      else for (const auto& e : book) spi.OnRspQryOrder(&e.row, auth, id, &e == &book.back());
      break;
    case Kind::Trades:
      if (!logged || history.empty()) spi.OnRspQryTrade(nullptr, auth, id, true);
      else for (const auto& t : history) spi.OnRspQryTrade(&t, auth, id, &t == &history.back());
      break;
    case Kind::Position: {
      const auto net = oms.position_lots(1, scope.account, scope.instrument);
      const auto held = oms.reserved_lots({1, scope.account, scope.instrument});
      if (!logged || !net || !held)
        spi.OnRspQryInvestorPosition(nullptr, logged ? Error::Unavailable : auth, id, true);
      else {
        const Position row{scope.instrument, *net, *held};
        spi.OnRspQryInvestorPosition(&row, auth, id, true);
      }
      break;
    }
    case Kind::Account:
      spi.OnRspQryTradingAccount(nullptr, logged ? Error::Unavailable : auth, id, true);
      break;
    }
  }

public:
  OfflineTraderImpl(TraderSpi& sink, Session s, Id limit) : spi(sink), scope(s), maxReserved(limit) {
    const auto day = s.trading_day;
    const std::chrono::year_month_day date{std::chrono::year(int(day/10000)),
        std::chrono::month(day/100%100), std::chrono::day(day%100)};
    if (!s.account || !s.venue || !s.instrument || day < 10000101 || day > 99991231 ||
        !date.ok() || !oms.preload_limit({1, s.account, s.instrument}, limit))
      throw std::invalid_argument("offline trading scope or limit");
    book.reserve(orders);
    history.reserve(fills);
    for (Id i = 1; i <= 2*orders; ++i)
      if (!oms.preload_order({1, i, 1, s.account, s.venue, s.instrument, fills,
                             i%2 ? contracts::Side::Buy : contracts::Side::Sell}))
        throw std::logic_error("offline OMS preload");
    if (!oms.seal()) throw std::logic_error("offline OMS seal");
    // Fresh private state, as in InMemoryExecutionV1. Permanently disable
    // legacy route claims before the first admission or callback.
    oms.route_claim_state_.store(sim::PreallocatedRiskOmsV1::kRouteFrozen);
    oms.causal_transition_frozen_ = true;
  }

  Id RemainingOpenLots() const override {
    if (owner != std::this_thread::get_id() || !logged || frozen || book.size() == orders) return 0;
    const auto reserved = oms.reserved_lots({1, scope.account, scope.instrument});
    if (!reserved || *reserved > maxReserved) return 0;
    return std::min(budget, maxReserved - *reserved);
  }
  Submit ReqUserLogin(Id account, Id id) override { return enqueue({Kind::Login, id, account}); }
  Submit ReqUserLogout(Id id) override { return enqueue({Kind::Logout, id}); }
  Submit ReqOrderInsert(InputOrder in, Id id) override { return enqueue({Kind::Insert, id, 0, in}); }
  Submit ReqOrderAction(Id ref, Id id) override { return enqueue({Kind::Cancel, id, ref}); }
  Submit ReqQryOrder(Id id) override { return enqueue({Kind::Orders, id}); }
  Submit ReqQryTrade(Id id) override { return enqueue({Kind::Trades, id}); }
  Submit ReqQryInvestorPosition(Id id) override { return enqueue({Kind::Position, id}); }
  Submit ReqQryTradingAccount(Id id) override { return enqueue({Kind::Account, id}); }

  bool DispatchOne() override { return dispatch(nullptr); }
  bool DispatchWithAdmission(Admission& out) override {
    out = {};
    return dispatch(&out);
  }
  bool dispatch(Admission* receipt) {
    if (owner != std::this_thread::get_id() || busy || !pending) return false;
    Guard guard(busy);
    const auto r = queue[head];
    head = (head + 1) % queue.size();
    --pending;
    respond(r, receipt);
    return true;
  }

  Delivery Fill(Trade t) override {
    if (owner != std::this_thread::get_id()) return Delivery::WrongThread;
    if (busy) return Delivery::Busy;
    if (frozen) return Delivery::Frozen;
    Guard guard(busy);
    for (const auto& old : history)
      if (old.trade_id == t.trade_id)
        return old.order_ref == t.order_ref && old.lots == t.lots &&
               old.price_ticks == t.price_ticks ? Delivery::Replay : freeze();
    auto* e = find(t.order_ref);
    if (!e || !t.trade_id || !t.lots || t.price_ticks <= 0) return freeze();
    auto& row = e->row;
    const auto& in = row.input;
    if (t.lots > in.lots - row.filled ||
        (in.side == Side::Buy ? t.price_ticks > in.limit_ticks : t.price_ticks < in.limit_ticks))
      return freeze();
    sim::BoundTradeV1 fact{};
    auto& report = fact.report;
    ++event;
    report.envelope = {event, 1, scope.venue, 1, event, e->slot, 0, 1};
    report.execution_id = t.trade_id;
    report.order_id = e->slot;
    report.order_revision = 1;
    report.account_id = scope.account;
    report.venue_session_id = scope.trading_day;
    report.venue_id = scope.venue;
    report.instrument_id = scope.instrument;
    report.side = static_cast<contracts::Side>(in.side);
    report.quantity_lots = t.lots;
    report.price_ticks = t.price_ticks;
    fact.route_plan_id = e->slot;
    fact.expected_venue_session_id = scope.trading_day;
    fact.risk_token = e->token;
    fact.reservation_id = e->slot;
    if (oms.apply_trade(oms.prepare_trade(fact)) != sim::TradeApplyStatusV1::Applied)
      return freeze();
    history.push_back(t);
    row.filled += t.lots;
    if (e->confirmed) row.cancelled -= t.lots;
    if (row.filled == in.lots) row.status = Status::Filled;
    else if (row.status == Status::Working) row.status = Status::PartFilled;
    if (logged) {
      spi.OnRtnTrade(t);
      spi.OnRtnOrder(row);
    }
    return Delivery::Applied;
  }

  Delivery ConfirmCancel(Id ref, Id lots) override {
    if (owner != std::this_thread::get_id()) return Delivery::WrongThread;
    if (busy) return Delivery::Busy;
    if (frozen) return Delivery::Frozen;
    Guard guard(busy);
    auto* e = find(ref);
    if (!e || !lots) return freeze();
    if (e->confirmed) return e->confirmed == lots ? Delivery::Replay : freeze();
    auto& row = e->row;
    if (row.status != Status::CancelPending || row.input.lots - row.filled != lots)
      return freeze();
    contracts::ExternalCancelConfirmedV1 ack{};
    ++event;
    ack.envelope = {event, 1, scope.venue, 1, event, e->slot, 0, 1};
    ack.venue_id = scope.venue;
    ack.venue_session_id = scope.trading_day;
    ack.cancel_ack_id = ack.cancel_request_id = e->slot;
    ack.account_id = scope.account;
    ack.order_id = ack.reservation_id = e->slot;
    ack.order_revision = 1;
    ack.instrument_id = scope.instrument;
    ack.side = static_cast<contracts::Side>(row.input.side);
    ack.cancelled_lots = lots;
    if (oms.apply_external_cancel(ack) != sim::CancelApplyStatusV1::Applied)
      return freeze();
    row.cancelled = e->confirmed = lots;
    row.status = Status::Cancelled;
    if (logged) spi.OnRtnOrder(row);
    return Delivery::Applied;
  }
};

std::unique_ptr<OfflineTrader> CreateOfflineTrader(TraderSpi& spi, Session s, Id limit) {
  return std::make_unique<OfflineTraderImpl>(spi, s, limit);
}
} // namespace gtrader::client::v1
