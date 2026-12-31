#include <ThostFtdcTraderApiEx.h>
#include <ThostFtdcTraderReplay.h>
#include <optional>
#include <uat_session.hpp>
#include <type_traits>
#include "internal/offline_trader_v1.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cfloat>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "../../client_gateway/client.hpp"

namespace {
using namespace gtrader::client::v1;
using Text = std::string_view;
constexpr char day[] = "20261229";
constexpr char instrument[] = "TEST99";
constexpr char exchange[] = "SIM";
constexpr char broker[] = "9999";
constexpr char account[] = "10";
constexpr char currency[] = "CNY";
constexpr char confirmationTime[] = "09:00:00"; // Synthetic session clock.

template<std::size_t N> Text readField(const char (&s)[N]) {
  return {s, static_cast<std::size_t>(std::find(s, s+N, '\0') - s)};
}
template<std::size_t N> void put(char (&dest)[N], Text source) {
  const auto n = std::min(N-1, source.size());
  std::copy_n(source.begin(), n, dest);
  dest[n] = 0;
}
Id number(Text s) {
  Id value{};
  if (s.empty() || s.size() > 12) return 0;
  const auto result = std::from_chars(s.data(), s.data()+s.size(), value);
  return result.ptr == s.data()+s.size() && result.ec == std::errc{} ? value : 0;
}
bool matches(Text key, Text value) { return key.empty() || key == value; }
CThostFtdcRspInfoField info(Error error) {
  CThostFtdcRspInfoField out{};
  if (error != Error::Ok) {
    out.ErrorID = 9000 + int(error);
    constexpr Text names[]{"OK", "Not logged in", "Already logged in", "Scope mismatch",
        "Unsupported or invalid order", "Duplicate order ref", "Risk limit", "Capacity",
        "Unknown order", "Not cancellable", "Frozen", "Unavailable in offline simulation"};
    put(out.ErrorMsg, names[int(error)]);
  }
  return out;
}

class Api final : public CThostFtdcTraderApi, public CThostFtdcTraderReplay, private TraderSpi {
#include "ctp_methods.inc"
  std::mutex mutex;
  std::condition_variable changed;
  std::deque<std::function<void()>> jobs;
  std::thread worker;
  desk_wire::Client remote;
  void networkLoop() {
    const auto stoppingNow = [this] { return stop.load(); };
    remote.stream.run(remote.endpoint, stoppingNow, [this](desk_wire::Message& m) {
      std::lock_guard<std::recursive_mutex> lock(callbacks);
      return spi && remote.deliver(m, spi, logged);
    });
    remote.online = false;
    logged = false;
    std::lock_guard<std::recursive_mutex> lock(callbacks);
    if (spi && !stop) spi->OnFrontDisconnected(0x1001);
  }
  uat::Front* const front;
  char uatDay[9]{};
  bool replayOnly{};
  std::atomic<bool> stop{};
  std::string addressText;
  bool started{}, finished{}, connected{}, partial{}, releaseOnExit{};
  int joining{};
  std::recursive_mutex callbacks;
  CThostFtdcTraderSpi* spi{};
  std::atomic<bool> logged{};
  std::unique_ptr<OfflineTrader> engine;
  Error result{};
  Id maxRef{}, nextTrade{};
  std::vector<CThostFtdcOrderField> orders;
  std::vector<CThostFtdcTradeField> trades;
  std::array<int, 2> positions{};
  bool privateStream{}, publicStream{}, unsupportedResume{};
  CThostFtdcSettlementInfoConfirmField confirmation{};
  std::array<std::int64_t, 2> costs{};
  std::array<int, 2> reserved{};
  std::int64_t mark{};
  std::int64_t depositCents{}, withdrawCents{};
  bool fillPending{};
  static constexpr int maxOrderLots = 100;
  static constexpr int marginPerLot = 1000;
  static constexpr int feePerLot = 1;
  static constexpr int initialBalance = 1000000;
#ifdef GTRADER_CTP_SEQUENCE
  int privateSequence{};
  std::uint64_t spiRegistration{};
#endif

  template<class T> int submit(T* input, int id) {
    if (!input) return -1;

    if (remote.endpoint.port) return remote.request(input, id);
    // No application callback or caller-owned buffer crosses the queue.
    if (front) {
      if constexpr (std::is_constructible_v<uat::Request,T>) {
        return enqueue([this, value=*input, id]() mutable {
          CThostFtdcOrderField row{};
          auto error = info(Error::NotLoggedIn);
          if (logged) {
            error = {};
            error.ErrorID = front->dispatch(value,row);
          }
          if constexpr (std::is_same_v<T,CThostFtdcQryOrderField>) {
            spi->OnRspQryOrder(error.ErrorID ? nullptr : &row,&error,id,true);
          } else if (!error.ErrorID) {
            if (beginPrivateEvent(spi)) spi->OnRtnOrder(&row);
          } else if constexpr (std::is_same_v<T,CThostFtdcInputOrderField>) {
            spi->OnRspOrderInsert(&value,&error,id,true);
          } else {
            spi->OnRspOrderAction(&value,&error,id,true);
          }
        }, false, true);
      }
      return -4;
    }
    T value = *input;
    if constexpr (requires { value.Password; }) std::memset(value.Password, 0, sizeof value.Password);
    if constexpr (requires { value.AuthCode; }) std::memset(value.AuthCode, 0, sizeof value.AuthCode);
    return enqueue([this, value, id]() mutable { handle(value, id); });
  }
  template<class T> static std::optional<T> snapshot(const T* value) {
    return value ? std::optional<T>(*value) : std::nullopt;
  }
#include "ctp_replay.inc"
  int enqueue(std::function<void()> job, bool replayEvent = false, bool uatEvent = false) {
    std::lock_guard lock(mutex);
    if (!started || stop || !connected || finished) return -1;
    if (replayOnly != replayEvent || bool(front) != uatEvent) return -4;
    if (jobs.size() >= 128) return -2;
    jobs.emplace_back(std::move(job));
    changed.notify_all();
    return 0;
  }
  // Unsupported requests carry no user payload into the worker.
  using Rejection = void (*)(CThostFtdcTraderSpi&, CThostFtdcRspInfoField*, int);
  int rejectRequest(const void* request, int id, Rejection respond) {
    if (!request) return -1;
    return enqueue([this, id, respond] {
      auto error = info(Error::Unavailable);
      respond(*spi, &error, id);
    });
  }
  void localLoop() {
    if (!front && !replayOnly) engine = CreateOfflineTrader(static_cast<TraderSpi&>(*this), {10, 7, 99, 20261229}, maxOrderLots);
    orders.reserve(256);
    trades.reserve(4096);
    {
      std::lock_guard lock(callbacks);
      if (spi) {
        if (connected) spi->OnFrontConnected();
        else spi->OnFrontDisconnected(0x1001);
      }
    }
    while (connected) {
      std::unique_lock lock(mutex);
      changed.wait(lock, [&] { return stop || !jobs.empty(); });
      if (stop) break;
      auto job = std::move(jobs.front());
      jobs.pop_front();
      lock.unlock();
      std::lock_guard guard(callbacks);
      if (spi) job();
    }
    if (front && connected) front->quiesced();
  }
  void run() {
    if (remote.endpoint.port) networkLoop();
    else localLoop();
    std::unique_lock lock(mutex);
    finished = true;
    changed.notify_all();
    if (releaseOnExit) {
      changed.wait(lock, [&] { return joining == 0; });
      worker.detach();
      lock.unlock();
      delete this;
    }
  }
  Error dispatch(Submit s) {
    result = Error::Unavailable;
    if (s == Submit::Queued) engine->DispatchOne();
    return result;
  }
  void OnRspUserLogin(const Session*, Error e, Id) noexcept override { result = e; }
  void OnRspUserLogout(Error e, Id) noexcept override { result = e; }
  void OnRspOrderInsert(const InputOrder&, Error e, Id) noexcept override { result = e; }
  void OnRspOrderAction(Id, Error e, Id) noexcept override { result = e; }
  void OnRspError(Error e, Id) noexcept override {
    auto error = info(e);
    if (spi) spi->OnRspError(&error, 0, true);
  }
  CThostFtdcOrderField* find(Id ref) {
    for (auto& row : orders) if (number(readField(row.OrderRef)) == ref) return &row;
    return nullptr;
  }
  void OnRtnOrder(const Order& order) noexcept override {
    auto& row = *find(order.input.order_ref);
    row.VolumeTraded = int(order.filled);
    row.VolumeTotal = int(order.input.lots - order.filled - order.cancelled);
    row.OrderSubmitStatus = order.status == Status::CancelPending ?
        THOST_FTDC_OSS_CancelSubmitted : THOST_FTDC_OSS_Accepted;
    row.OrderStatus = order.status == Status::Cancelled ? THOST_FTDC_OST_Canceled :
        order.status == Status::Filled ? THOST_FTDC_OST_AllTraded :
        order.filled ? THOST_FTDC_OST_PartTradedQueueing : THOST_FTDC_OST_NoTradeQueueing;
    if (order.status == Status::Cancelled) put(row.CancelTime, confirmationTime);
    if (order.status == Status::Working)
      reserved[row.Direction == THOST_FTDC_D_Sell] += row.VolumeTotalOriginal;
    auto copy = row;
    auto* receiver = spi;
    if (beginPrivateEvent(receiver)) receiver->OnRtnOrder(&copy);
    if (spi == receiver && order.status == Status::Working)
      publishBalances(row.Direction == THOST_FTDC_D_Sell ? 1 : 0);
    if (fillPending) {
      fillPending = false;
      if (spi == receiver) publishBalances();
    }
  }
  // A sequence callback can detach or replace its SPI before the payload.
  bool beginPrivateEvent(CThostFtdcTraderSpi* receiver) {
    if (!privateStream || !receiver || spi != receiver) return false;
#ifdef GTRADER_CTP_SEQUENCE
    const auto registration = spiRegistration;
    receiver->OnRtnPrivateSeqNo(++privateSequence);
    // Detaching and re-registering the same address still ends this delivery.
    if (registration != spiRegistration) return false;
#endif
    return spi == receiver;
  }
  void OnRtnTrade(const Trade& t) noexcept override {
    const auto& o = *find(t.order_ref);
    CThostFtdcTradeField row{};
    put(row.TradingDay, day);
    put(row.TradeDate, day);
    put(row.TradeTime, confirmationTime);
    put(row.BrokerID, broker);
    put(row.InvestorID, account);
    put(row.UserID, account);
    put(row.InstrumentID, instrument);
    put(row.InvestUnitID, "UNIT1");
    put(row.ExchangeID, exchange);
    put(row.OrderRef, readField(o.OrderRef));
    put(row.OrderSysID, readField(o.OrderSysID));
    put(row.TradeID, std::to_string(t.trade_id));
    row.Direction = o.Direction;
    put(row.ExchangeInstID, readField(o.ExchangeInstID));
    put(row.BusinessUnit, readField(o.BusinessUnit));
    put(row.ClientID, readField(o.ClientID));
    row.OffsetFlag = o.CombOffsetFlag[0];
    row.HedgeFlag = o.CombHedgeFlag[0];
    row.TradeType = THOST_FTDC_TRDT_Common;
    row.TradeSource = THOST_FTDC_TSRC_NORMAL;
    row.Volume = int(t.lots);
    row.Price = double(t.price_ticks);
    const int side = row.Direction == THOST_FTDC_D_Sell;
    positions[side] += row.Volume;
    costs[side] += t.price_ticks * row.Volume;
    reserved[side] -= row.Volume;
    mark = t.price_ticks;
    fillPending = true;
    trades.push_back(row);
    auto* receiver = spi;
    if (beginPrivateEvent(receiver)) receiver->OnRtnTrade(&row);
  }

  template<class T> Error scope(const T& r) const {
    if (!logged) return Error::NotLoggedIn;
    if (readField(r.BrokerID) != broker || readField(r.InvestorID) != account)
      return Error::WrongAccount;
    if constexpr (requires { r.AccountID; })
      if (!matches(readField(r.AccountID), account)) return Error::WrongAccount;
    if constexpr (requires { r.CurrencyID; })
      if (!matches(readField(r.CurrencyID), currency)) return Error::Unavailable;
    if constexpr (requires { r.InvestUnitID; })
      if (!matches(readField(r.InvestUnitID), "UNIT1")) return Error::Unavailable;
    return Error::Ok;
  }
  void handle(CThostFtdcReqAuthenticateField& r, int id) {
    auto err = info(readField(r.BrokerID) == broker && readField(r.UserID) == account ?
                    Error::Ok : Error::WrongAccount);
    CThostFtdcRspAuthenticateField out{};
    put(out.BrokerID, broker);
    put(out.UserID, account);
    put(out.AppID, readField(r.AppID));
    put(out.UserProductInfo, readField(r.UserProductInfo));
    out.AppType = THOST_FTDC_APP_TYPE_Investor;
    spi->OnRspAuthenticate(err.ErrorID ? nullptr : &out, &err, id, true);
  }
  void login(int id, Error auth) {
    auto err = info(auth != Error::Ok ? auth : unsupportedResume ? Error::Unavailable :
        dispatch(engine->ReqUserLogin(10, 1)));
    CThostFtdcRspUserLoginField out{};
    put(out.TradingDay, day);
    put(out.BrokerID, broker);
    put(out.UserID, account);
    put(out.SystemName, "GTrader Offline");
    put(out.LoginTime, confirmationTime);
    put(out.MaxOrderRef, std::to_string(maxRef));
    out.FrontID = out.SessionID = 1;
    const bool success = !err.ErrorID;
    if (success) { logged = true; textIssued = captchaIssued = false; }
    auto* receiver = spi;
    receiver->OnRspUserLogin(success ? &out : nullptr, &err, id, true);
    if (!success || spi != receiver) return;
    publishContract();
    if (spi == receiver) emitNotices();
    if (spi == receiver) publishBalances();
  }
  void handle(CThostFtdcUserLogoutField& r, int id) {
    auto err = info(readField(r.BrokerID) == broker && readField(r.UserID) == account ?
                    dispatch(engine->ReqUserLogout(1)) : Error::WrongAccount);
    if (!err.ErrorID) logged = false;
    spi->OnRspUserLogout(&r, &err, id, true);
  }
  void handle(CThostFtdcSettlementInfoConfirmField& r, int id) {
    auto err = info(scope(r));
    if (!err.ErrorID) {
      put(r.ConfirmDate, day);
      put(r.ConfirmTime, confirmationTime);
      put(r.AccountID, account);
      put(r.CurrencyID, currency);
      confirmation = r;
    }
    spi->OnRspSettlementInfoConfirm(&r, &err, id, true);
  }
  template<class T> Error validateOrder(const T& r) const {
    const auto ref = number(readField(r.OrderRef));
    Error e = scope(r);
    if (e == Error::Ok && (!ref || readField(r.InstrumentID) != instrument ||
        !matches(readField(r.ExchangeID), exchange) || !matches(readField(r.UserID), account) ||
        !matches(readField(r.ClientID), account) ||
        r.OrderPriceType != THOST_FTDC_OPT_LimitPrice ||
        (r.Direction != THOST_FTDC_D_Buy && r.Direction != THOST_FTDC_D_Sell) ||
        r.CombOffsetFlag[0] != THOST_FTDC_OF_Open || r.CombOffsetFlag[1] ||
        r.CombHedgeFlag[0] != THOST_FTDC_HF_Speculation || r.CombHedgeFlag[1] ||
        r.TimeCondition != THOST_FTDC_TC_GFD || r.VolumeCondition != THOST_FTDC_VC_AV ||
        r.ContingentCondition != THOST_FTDC_CC_Immediately ||
        r.ForceCloseReason != THOST_FTDC_FCC_NotForceClose || r.IsAutoSuspend ||
        r.UserForceClose || r.IsSwapOrder || r.MinVolume > 1 || r.MinVolume < 0 ||
        r.VolumeTotalOriginal <= 0 || !std::isfinite(r.LimitPrice) ||
        r.LimitPrice < 1 || r.LimitPrice > 1e9 || std::trunc(r.LimitPrice) != r.LimitPrice))
      e = Error::InvalidOrder;
    return e;
  }
  void handle(CThostFtdcInputOrderField& r, int id) {
    auto e = validateOrder(r);
    const auto ref = number(readField(r.OrderRef));
    if (e == Error::Ok && find(ref)) e = Error::DuplicateRef;
    if (e == Error::Ok && r.VolumeTotalOriginal > affordableLots()) e = Error::RiskLimit;
    if (e == Error::Ok && orders.size() == 256) e = Error::Capacity;
    if (e == Error::Ok) {
      auto& row = orders.emplace_back();
      put(row.BrokerID, broker);
      put(row.InvestorID, account);
      put(row.UserID, account);
      put(row.TradingDay, day);
      put(row.InsertDate, day);
      put(row.InsertTime, confirmationTime);
      put(row.OrderRef, readField(r.OrderRef));
      put(row.OrderSysID, std::to_string(ref));
      put(row.ExchangeID, exchange);
      put(row.InstrumentID, instrument);
      put(row.InvestUnitID, "UNIT1");
      put(row.AccountID, account);
      put(row.CurrencyID, currency);
      put(row.ExchangeInstID, instrument);
      put(row.ClientID, account);
      put(row.BusinessUnit, readField(r.BusinessUnit));
      put(row.OrderMemo, readField(r.OrderMemo));
      row.SessionReqSeq = r.SessionReqSeq;
      row.OrderType = THOST_FTDC_ORDT_Normal;
      row.OrderSource = THOST_FTDC_OSRC_Participant;
      put(row.CombOffsetFlag, readField(r.CombOffsetFlag));
      put(row.CombHedgeFlag, readField(r.CombHedgeFlag));
      row.FrontID = row.SessionID = 1;
      // RequestID belongs to the order. The API request ID correlates OnRsp*.
      row.RequestID = r.RequestID;
      row.Direction = r.Direction;
      row.OrderPriceType = r.OrderPriceType;
      row.TimeCondition = r.TimeCondition;
      row.VolumeCondition = r.VolumeCondition;
      row.MinVolume = r.MinVolume;
      row.ContingentCondition = r.ContingentCondition;
      row.ForceCloseReason = r.ForceCloseReason;
      row.LimitPrice = r.LimitPrice;
      row.VolumeTotalOriginal = r.VolumeTotalOriginal;
      const auto side = r.Direction == THOST_FTDC_D_Buy ? Side::Buy : Side::Sell;
      e = dispatch(engine->ReqOrderInsert({ref, 99, side, std::int64_t(r.LimitPrice),
                                         Id(r.VolumeTotalOriginal)}, 1));
      if (e != Error::Ok) orders.pop_back();
      else {
        maxRef = std::max(maxRef, ref);
        if (partial) engine->Fill({++nextTrade, ref, 1, std::int64_t(r.LimitPrice)});
      }
    }
    if (e != Error::Ok) {
      auto err = info(e);
      spi->OnRspOrderInsert(&r, &err, id, true);
    }
  }
  template<class T> Error validateAction(const T& r) {
    Error e = scope(r);
    const auto sys = readField(r.OrderSysID);
    const auto ref = readField(r.OrderRef);
    auto* row = find(number(sys.empty() ? ref : sys));
    if (e == Error::Ok && (!row || r.ActionFlag != THOST_FTDC_AF_Delete ||
        !matches(readField(r.InstrumentID), instrument) || !matches(readField(r.UserID), account) ||
        !matches(readField(r.ExchangeID), exchange) || !matches(ref, readField(row->OrderRef)) ||
        !matches(sys, readField(row->OrderSysID)) || (!sys.empty() && readField(r.ExchangeID) != exchange) ||
        ((sys.empty() || r.FrontID || r.SessionID) && (r.FrontID != 1 || r.SessionID != 1))))
      e = Error::InvalidOrder;
    return e;
  }
  void handle(CThostFtdcInputOrderActionField& r, int id) {
    auto e = validateAction(r);
    if (e == Error::Ok) {
      const auto key = number(r.OrderSysID[0] ? readField(r.OrderSysID) : readField(r.OrderRef));
      auto* row = find(key);
      e = dispatch(engine->ReqOrderAction(key, 1));
      if (e == Error::Ok) engine->ConfirmCancel(key, row->VolumeTotal);
    }
    if (e != Error::Ok) {
      auto err = info(e);
      spi->OnRspOrderAction(&r, &err, id, true);
    }
  }

  template<class Rows, class Match, class Callback>
  void query(const Rows& rows, Match match, Callback callback, Error error, int id) {
    auto err = info(error);
    const typename Rows::value_type* last = nullptr;
    if (!err.ErrorID) for (const auto& row : rows) if (match(row)) last = &row;
    auto* receiver = spi;
    if (!last) (receiver->*callback)(nullptr, &err, id, true);
    else for (const auto& row : rows) {
      if (spi != receiver) return;
      if (!match(row)) continue;
      auto copy = row;
      auto response = err;
      (receiver->*callback)(&copy, &response, id, &row == last);
    }
  }
  void handle(CThostFtdcQryOrderField& r, int id) {
    auto e = scope(r);
    const auto from = readField(r.InsertTimeStart), to = readField(r.InsertTimeEnd);
    if (e == Error::Ok && (!specialTime(from) || !specialTime(to) || (!to.empty() && from > to)))
      e = Error::InvalidOrder;
    query(orders, [&](const auto& row) {
      return matches(readField(r.ExchangeID), exchange) && matches(readField(r.InstrumentID), instrument)
          && matches(readField(r.OrderSysID), readField(row.OrderSysID))
          && from <= readField(row.InsertTime) && (to.empty() || readField(row.InsertTime) <= to);
    }, &CThostFtdcTraderSpi::OnRspQryOrder, e, id);
  }
  void handle(CThostFtdcQryTradeField& r, int id) {
    auto e = scope(r);
    const auto from = readField(r.TradeTimeStart), to = readField(r.TradeTimeEnd);
    if (e == Error::Ok && (!specialTime(from) || !specialTime(to) || (!to.empty() && from > to)))
      e = Error::InvalidOrder;
    query(trades, [&](const auto& row) {
      return matches(readField(r.ExchangeID), exchange) && matches(readField(r.InstrumentID), instrument)
          && matches(readField(r.TradeID), readField(row.TradeID))
          && from <= readField(row.TradeTime) && (to.empty() || readField(row.TradeTime) <= to);
    }, &CThostFtdcTraderSpi::OnRspQryTrade, e, id);
  }
#include "ctp_portfolio.inc"
#include "ctp_reference.inc"

public:
  explicit Api(uat::Front* route = nullptr) : front(route) {}
  void RegisterSpi(CThostFtdcTraderSpi* receiver) override {
    std::lock_guard lock(callbacks);
#ifdef GTRADER_CTP_SEQUENCE
    if (spi != receiver) ++spiRegistration;
#endif
    spi = receiver;
  }
  void RegisterFront(char* address) override {
    std::lock_guard lock(mutex);
    if (started) return;
    const Text url = address ? address : "";
    if (front) {
      connected = url == "sim://uat";
      return;
    }
    if (remote.endpoint.parse(url, false)) addressText = url;
    partial = url == "sim://partial";
    replayOnly = url == "sim://replay";
    connected = partial || replayOnly || url == "sim://offline";
  }
  void GetFrontInfo(CThostFtdcFrontInfoField* out) override {
    if (!out) return;
    std::lock_guard lock(mutex);
    *out = {};
    if (remote.endpoint.port) put(out->FrontAddr, addressText);
    else if (connected) put(out->FrontAddr, front ? "sim://uat" : replayOnly ? "sim://replay" : partial ? "sim://partial" : "sim://offline");
  }
  void RegisterNameServer(char*) override { RegisterFront(nullptr); }
  void RegisterFensUserInfo(CThostFtdcFensUserInfoField*) override {}
  void SubscribePublicTopic(THOST_TE_RESUME_TYPE mode) override {
    std::lock_guard lock(mutex);
    if (!started) publicStream = mode == THOST_TERT_QUICK || mode == THOST_TERT_RESTART;
  }
#ifdef GTRADER_CTP_SEQUENCE
  void SubscribePrivateTopic(THOST_TE_RESUME_TYPE mode, int) override {
#else
  void SubscribePrivateTopic(THOST_TE_RESUME_TYPE mode) override {
#endif
    std::lock_guard lock(mutex);
    if (!started) {
      privateStream = mode == THOST_TERT_QUICK || mode == THOST_TERT_RESTART;
      unsupportedResume = !privateStream && mode != THOST_TERT_NONE;
    }
  }
  const char* GetTradingDay() override { return logged ? (front ? uatDay : day) : ""; }
  void Init() override {
    std::lock_guard lock(mutex);
    if (started) return;
    if (front && !privateStream) connected = false;
    started = true;
    worker = std::thread([this] { run(); });
  }
  int Join() override {
    std::unique_lock lock(mutex);
    if (!started || stop || worker.get_id() == std::this_thread::get_id()) return -1;
    ++joining;
    changed.wait(lock, [&] { return finished; });
    --joining;
    changed.notify_all();
    return 0;
  }
  void Release() override {
    {
      std::unique_lock lock(mutex);
      stop = true;
      changed.notify_all();
      if (worker.get_id() == std::this_thread::get_id()) {
        spi = nullptr;
        releaseOnExit = true;
        return;
      }
      changed.wait(lock, [&] { return joining == 0; });
    }
    if (worker.joinable()) worker.join();
    delete this;
  }
#define REQUEST(name, type) int Req##name(CThostFtdc##type##Field* r, int id) override { return submit(r, id); }
  REQUEST(Authenticate, ReqAuthenticate)
  REQUEST(UserLogout, UserLogout)
  REQUEST(SettlementInfoConfirm, SettlementInfoConfirm)
  REQUEST(OrderInsert, InputOrder)
  REQUEST(OrderAction, InputOrderAction)
  REQUEST(QryOrder, QryOrder)
  REQUEST(QryTrade, QryTrade)
  REQUEST(QryTradingAccount, QryTradingAccount)
  REQUEST(QryInvestorPosition, QryInvestorPosition)
  REQUEST(QryInstrument, QryInstrument)
  REQUEST(QryInvestorPositionDetail, QryInvestorPositionDetail)
  REQUEST(QryInvestorPositionCombineDetail, QryInvestorPositionCombineDetail)
  REQUEST(QryInvestor, QryInvestor)
  REQUEST(QryTradingCode, QryTradingCode)
  REQUEST(QrySettlementInfoConfirm, QrySettlementInfoConfirm)
  REQUEST(QryInstrumentMarginRate, QryInstrumentMarginRate)
  REQUEST(QryInstrumentCommissionRate, QryInstrumentCommissionRate)
  REQUEST(QryMaxOrderVolume, QryMaxOrderVolume)
  REQUEST(QryClassifiedInstrument, QryClassifiedInstrument)
  REQUEST(QryProduct, QryProduct)
  REQUEST(QryExchange, QryExchange)
#ifdef GTRADER_CTP_USER_SESSION
  REQUEST(QryUserSession, QryUserSession)
#endif
#include "ctp_parked.inc"
#include "ctp_notices.inc"
#include "ctp_auth.inc"
#include "ctp_catalog.inc"
#include "ctp_rates.inc"
#include "ctp_bank.inc"
#include "ctp_derivatives.inc"
#include "ctp_margin_models.inc"
#undef REQUEST
};
} // namespace

#ifdef GTRADER_CTP_PRODUCTION_FLAG
CThostFtdcTraderApi* CThostFtdcTraderApi::CreateFtdcTraderApi(const char*, bool) {
#else
CThostFtdcTraderApi* CThostFtdcTraderApi::CreateFtdcTraderApi(const char*) {
#endif
  return new Api;
}
const char* CThostFtdcTraderApi::GetApiVersion() { return "GTrader Offline Trader v1"; }

CThostFtdcTraderApi* uat::createTrader(Front& front) { return new Api(&front); }
