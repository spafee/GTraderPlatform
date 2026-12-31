#include "fronts.hpp"
#include "market_session.hpp"
#include <ThostFtdcMdReplay.h>

#include <QTime>
#include <QTimer>
#include <algorithm>
#include <chrono>
#include <cstring>
#include <limits>
#include <utility>

namespace {
using Clock = std::chrono::steady_clock;
constexpr int staleMs = 3000;  // The offline feed publishes every 500 ms.
constexpr int requestMs = 5000;

template<size_t N> QString text(const char (&field)[N]) {
  return QString::fromLatin1(field, std::find(field, field + N, '\0') - field);
}
int error(const CThostFtdcRspInfoField* info) { return info ? info->ErrorID : 0; }
} // namespace

class MarketSession::Link final : public CThostFtdcMdSpi {
public:
  explicit Link(MarketSession& session) : s(session) {
    timeout.setSingleShot(true);
    timeout.setTimerType(Qt::PreciseTimer);
    QObject::connect(&timeout, &QTimer::timeout, &s, [this] {
      if (s.state_ == State::Live || s.state_ == State::Waiting)
        transition(State::Stale);
      else
        fail("行情请求超时");
    });
  }

  MarketSession& s;
  CThostFtdcMdApi* api{};
  bool replay{}, partial{};
  CThostFtdcMdReplay* input{};
  QTimer timeout;
  QString day, wire;
  CThostFtdcDepthMarketDataField snapshot{};
  Clock::time_point expires{};
  int lastTime{-1}, lastBatch{};
  bool retirePending{};
  quint64 epoch{};

  // The SPI thread never reads the GUI state. Only change epoch after the
  // previous worker has detached and joined, invalidating its queued copies.
  template<class F> void post(F f) {
    QMetaObject::invokeMethod(&s, [this, token=epoch, f=std::move(f)] {
      if (token == epoch) f();
    }, Qt::QueuedConnection);
  }
  void close() {
    timeout.stop();
    if (api) {
      api->RegisterSpi(nullptr);
      api->Release();
      api = nullptr;
    }
    input = nullptr;
    ++epoch;
    wire.clear();
    lastBatch = 0;
    retirePending = false;
    s.requested_.clear();
    s.error_.clear();
  }
  void transition(State state, int ms = 0) {
    timeout.stop();
    if (ms) timeout.start(ms);
    s.state_ = state;
    emit s.changed();
  }
  void fail(const QString& reason, int code = 0) {
    close();
    s.error_ = code ? QString("%1（%2）").arg(reason).arg(code) : reason;
    transition(State::Error);
  }
  void open() {
    s.error_.clear();
    api = CThostFtdcMdApi::CreateFtdcMdApi();
    if (!api) { fail("行情初始化失败"); return; }
    if (replay && !fronts::remote()) {
      input = dynamic_cast<CThostFtdcMdReplay*>(api);
      if (!input) { fail("行情接口不支持回放"); return; }
    }
    auto address = !replay ? fronts::address("md") : fronts::remote()
        ? fronts::address(partial ? "md-partial" : "md-offline") : QByteArray("sim://replay");
    api->RegisterSpi(this);
    api->RegisterFront(address.data());
    api->Init();
    transition(State::Connecting, requestMs);
  }
  void OnFrontConnected() override {
    post([this] {
      if (s.state_ != State::Connecting) return;
      CThostFtdcReqUserLoginField login{};
      std::strcpy(login.BrokerID, "9999");
      std::strcpy(login.UserID, "10");
      if (const int rc = api->ReqUserLogin(&login, 1)) fail("行情登录失败", rc);
    });
  }
  void OnFrontDisconnected(int reason) override {
    post([this, reason] { fail("行情连接断开", reason); });
  }
  void OnRspError(CThostFtdcRspInfoField* info, int, bool) override {
    post([this, code=error(info)] { fail("行情前置错误", code); });
  }
  void OnRspUserLogin(CThostFtdcRspUserLoginField* row, CThostFtdcRspInfoField* info,
                      int id, bool last) override {
    if (id != 1 || !last) return;
    const auto login = row ? *row : CThostFtdcRspUserLoginField{};
    post([this, login, code=error(info)] {
      if (s.state_ != State::Connecting) return;
      if (code || text(login.BrokerID) != "9999" || text(login.UserID) != "10") {
        fail("行情登录失败", code);
      } else if (text(login.TradingDay) != day) {
        fail("行情交易日不匹配");
      } else {
        followTarget();
      }
    });
  }

  // Only one wire request at a time. Unsubscribe is a barrier even for a
  // rapid A -> B -> A switch or a same-symbol unsubscribe/resubscribe.
  void change(const QString& symbol) {
    if (s.state_ == State::Offline) return;
    if (symbol == s.requested_ && s.state_ != State::Stale) return;
    s.requested_ = symbol;
    if (s.state_ == State::Error) { open(); return; }
    if (s.state_ == State::Subscribing) retirePending = true;
    if (s.state_ == State::Connecting || s.state_ == State::Subscribing ||
        s.state_ == State::Unsubscribing) {
      emit s.changed();
      return;
    }
    followTarget();
  }
  void followTarget() {
    const bool add = wire.isEmpty();
    if (add) {
      if (s.requested_.isEmpty()) { transition(State::Ready); return; }
      wire = s.requested_;
    }
    auto bytes = wire.toLatin1();
    if (bytes.contains('\0') || QString::fromLatin1(bytes) != wire ||
        bytes.size() >= int(sizeof(TThostFtdcInstrumentIDType))) {
      fail("合约代码无效");
      return;
    }
    char* ids[]{bytes.data()};
    const int rc = add ? api->SubscribeMarketData(ids, 1) : api->UnSubscribeMarketData(ids, 1);
    if (rc) { fail(add ? "订阅失败" : "退订失败", rc); return; }
    transition(add ? State::Subscribing : State::Unsubscribing, requestMs);
  }
  void ack(bool add, CThostFtdcSpecificInstrumentField* row, CThostFtdcRspInfoField* info,
           int id, bool last) {
    if (!last) return;
    post([this, add, id, symbol=row ? text(row->InstrumentID) : QString{}, code=error(info)] {
      if (s.state_ != (add ? State::Subscribing : State::Unsubscribing)) return;
      if (!symbol.isEmpty() && symbol != wire) return;
      if (id <= lastBatch && !(id == 1 && lastBatch == std::numeric_limits<int>::max())) return;
      lastBatch = id;
      const bool superseded = std::exchange(retirePending, false);
      if (code && !(superseded && code == 9004)) {
        fail(add ? "订阅失败" : "退订失败", code);
      } else if (symbol.isEmpty()) {
        fail("行情应答缺少合约");
      } else if (!add || superseded) {
        if (!add || code) wire.clear();
        followTarget();
      } else {
        lastTime = -1;
        transition(State::Waiting, staleMs);
      }
    });
  }
  void OnRspSubMarketData(CThostFtdcSpecificInstrumentField* row, CThostFtdcRspInfoField* info,
                          int id, bool last) override {
    ack(true, row, info, id, last);
  }
  void OnRspUnSubMarketData(CThostFtdcSpecificInstrumentField* row, CThostFtdcRspInfoField* info,
                            int id, bool last) override {
    ack(false, row, info, id, last);
  }
  bool accepts(const CThostFtdcDepthMarketDataField& tick) const {
    return (s.state_ == State::Waiting || s.state_ == State::Live || s.state_ == State::Stale) &&
           text(tick.InstrumentID) == s.requested_ && text(tick.ExchangeID) == "SIM" &&
           text(tick.TradingDay) == day;
  }
  void OnRtnDepthMarketData(CThostFtdcDepthMarketDataField* row) override {
    if (!row) return;
    post([this, tick=*row, received=Clock::now()] {
      if (!accepts(tick)) return;
      const auto time = QTime::fromString(text(tick.UpdateTime), "HH:mm:ss");
      if (!time.isValid() || tick.UpdateMillisec < 0 || tick.UpdateMillisec > 999) return;
      const int stamp = time.msecsSinceStartOfDay() + tick.UpdateMillisec;
      // The trading core can change its book at the same synthetic timestamp.
      if (stamp < lastTime || (!replay && stamp == lastTime)) return;
      const auto until = received + std::chrono::milliseconds(staleMs);
      const int remaining = int(std::chrono::ceil<std::chrono::milliseconds>(until - Clock::now()).count());
      if (remaining <= 0) return;
      snapshot = tick;
      lastTime = stamp;
      expires = until;
      transition(State::Live, remaining);
    });
  }
};

MarketSession::MarketSession(QObject* parent) : QObject(parent), link_(std::make_unique<Link>(*this)) {}
MarketSession::~MarketSession() { link_->close(); }

void MarketSession::start(const QString& tradingDay, bool replay, bool partial) {
  link_->partial = partial;
  link_->close();
  link_->day = tradingDay;
  link_->replay = replay;
  link_->open();
}
void MarketSession::replayDepth(const CThostFtdcDepthMarketDataField& row) {
  if (!link_->input || !link_->accepts(row)) return;
  if (const int rc = link_->input->ReplayRtnDepthMarketData(&row)) link_->fail("盘口回放失败", rc);
}
void MarketSession::stop() {
  if (state_ == State::Offline) return;
  link_->close();
  link_->day.clear();
  link_->transition(State::Offline);
}
void MarketSession::subscribe(const QString& instrumentID) {
  link_->change(instrumentID);
}
void MarketSession::unsubscribe() { link_->change({}); }
const CThostFtdcDepthMarketDataField* MarketSession::depth() const {
  return state_ == State::Live && Clock::now() < link_->expires ? &link_->snapshot : nullptr;
}
