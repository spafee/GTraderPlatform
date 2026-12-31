#include "fronts.hpp"
#include "session.hpp"
#include <ThostFtdcTraderApiEx.h>
#include <QTimer>
#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <limits>
#include <type_traits>

namespace {
template<size_t N> QString text(const char (&value)[N]) {
  return QString::fromLatin1(value, std::find(value, value + N, '\0') - value);
}
template<size_t N> void set(char (&dest)[N], const QString& value) {
  const auto data = value.toLatin1();
  Q_ASSERT(data.size() < int(N));
  std::memcpy(dest, data.constData(), std::min(N, size_t(data.size()+1)));
  dest[N-1] = 0;
}
QString errorText(int code) {
  QString why;
  switch (code) {
    case -1: why = "前置未就绪"; break;
    case -2: why = "请求队列已满"; break;
    case 9001: why = "未登录"; break;
    case 9002: why = "已登录"; break;
    case 9003: why = "请核对模拟经纪商、账号及密码"; break;
    case 9004: why = "指令参数无效"; break;
    case 9005: why = "委托号重复"; break;
    case 9006: why = "超过可用资金或开仓限额"; break;
    case 9007: why = "模拟容量已满"; break;
    case 9008: why = "委托不存在"; break;
    case 9009: why = "委托不可撤"; break;
    case 9010: why = "账户已冻结，仅可查询"; break;
    case 9011: why = "当前模拟模式不支持该操作"; break;
    default: why = "模拟前置返回错误";
  }
  return QString("%1（%2）").arg(why).arg(code);
}
int error(const CThostFtdcRspInfoField* info) { return info ? info->ErrorID : 0; }
template<class T> T owner() {
  T r{};
  set(r.BrokerID, "9999");
  set(r.InvestorID, "10");
  return r;
}
Order orderOf(const CThostFtdcOrderField& r) {
  Order o{text(r.InsertTime), text(r.InstrumentID), text(r.ExchangeID), text(r.OrderSysID),
          text(r.OrderRef), "待确认", r.Direction == THOST_FTDC_D_Buy, r.LimitPrice,
          r.VolumeTotalOriginal, r.VolumeTraded, 0};
  if (r.OrderSubmitStatus == THOST_FTDC_OSS_CancelSubmitted) o.status = "撤单中";
  else if (r.OrderStatus == THOST_FTDC_OST_Canceled) o.status = "已撤单";
  else if (r.OrderStatus == THOST_FTDC_OST_AllTraded) o.status = "全部成交";
  else if (r.OrderStatus == THOST_FTDC_OST_NoTradeQueueing ||
           r.OrderStatus == THOST_FTDC_OST_PartTradedQueueing) {
    o.status = r.VolumeTraded ? "部分成交" : "已报";
    if (!o.sysId.isEmpty() && !o.exchange.isEmpty()) o.cancelable = r.VolumeTotal;
  }
  return o;
}
void update(Snapshot& book, const CThostFtdcOrderField& r) {
  const auto o = orderOf(r);
  book.orders.insert(o.ref.toULongLong(), o);
}
void update(Snapshot& book, const CThostFtdcTradeField& r) {
  book.trades.insert(text(r.TradeID).toULongLong(),
      Fill{text(r.TradeTime), text(r.InstrumentID), text(r.TradeID), text(r.OrderRef),
           r.Direction == THOST_FTDC_D_Buy, r.Price, r.Volume});
}
void update(Snapshot& book, const CThostFtdcInvestorPositionField& r) {
  const auto key = text(r.InstrumentID) + QChar::fromLatin1(r.PosiDirection);
  if (!r.Position) { book.positions.remove(key); return; }
  // The TEST99 multiplier is one. OpenCost is reported for this direction.
  const double average = r.OpenCost == DBL_MAX ? DBL_MAX : r.OpenCost / r.Position;
  book.positions.insert(key, Position{text(r.InstrumentID),
      r.PosiDirection == THOST_FTDC_PD_Long ? "多" : "空", r.Position, r.TodayPosition,
      average, r.PositionProfit, r.UseMargin});
}
void update(Snapshot& book, const CThostFtdcTradingAccountField& r) {
  const auto frozen = r.FrozenMargin == DBL_MAX || r.FrozenCommission == DBL_MAX ||
      r.FrozenCash == DBL_MAX ? DBL_MAX : r.FrozenMargin + r.FrozenCommission + r.FrozenCash;
  book.funds = Funds{r.Balance, r.Available, r.CurrMargin, frozen, r.PositionProfit};
}
} // namespace

class TradingSession::Link final : public CThostFtdcTraderSpiEx {
public:
  Link(TradingSession& session, bool partial) : s(session), partial_(partial) {
    timer.setSingleShot(true);
    QObject::connect(&timer, &QTimer::timeout, &s, [this] {
      if (s.state_ == State::Login || s.state_ == State::Logout) {
        // Keep the API and await the real session result. Never replay a command.
        emit s.message("会话响应超时，请等待回报或关闭客户端", true);
      } else {
        transition(State::Stale, "回报超时，结果未确认，请重新查询", true);
      }
    });
  }
  void shutdown() {
    timer.stop();
    if (api) {
      api->RegisterSpi(nullptr);
      api->Release();
      api = nullptr;
    }
  }
  TradingSession& s;
  CThostFtdcTraderApi* api{};
  const bool partial_;
  QTimer timer;
  CThostFtdcReqUserLoginField credentials{};
  int sequence{}, pending{}, depthRequest{};
  qulonglong nextRef{}, pendingRef{};
  Snapshot staging;
  std::array<int, 4> pages{};

  int requestId() {
    if (sequence == std::numeric_limits<int>::max()) sequence = 0;
    return ++sequence;
  }
  void transition(State state, const QString& message, bool failed = false) {
    timer.stop();
    s.state_ = state;
    if (state == State::Offline) { s.book_ = {}; s.day_.clear(); }
    if (state != State::Offline && state != State::Ready && state != State::Stale)
      timer.start(8000);
    emit s.changed();
    emit s.message(message, failed);
  }
  void start() {
    transition(State::Login, "正在登录模拟账户…");
    if (api) { sendLogin(); return; }
    api = CThostFtdcTraderApi::CreateFtdcTraderApi();
    if (!api) { credentials = {}; transition(State::Offline, "模拟前置初始化失败", true); return; }
    auto url = fronts::address(partial_ ? "partial" : "offline");
    api->RegisterSpi(this);
    api->RegisterFront(url.data());
    api->SubscribePrivateTopic(THOST_TERT_QUICK);
    api->Init();
  }
  void sendLogin() {
    pending = requestId();
    const int rc = api->ReqUserLogin(&credentials, pending);
    credentials = {};
    if (rc) transition(State::Offline, "登录失败 · " + errorText(rc), true);
  }
  // All callback parameters are borrowed. Queue copies on the session QObject,
  // which owns this link and synchronously unregisters it before destruction.
  template<class F> void post(F f) {
    QMetaObject::invokeMethod(&s, std::move(f), Qt::QueuedConnection);
  }
  void OnFrontConnected() override {
    post([this] { if (s.state_ == State::Login) sendLogin(); });
  }
  void OnFrontDisconnected(int reason) override {
    post([this, reason] {
      credentials = {};
      shutdown();
      transition(State::Offline, QString("交易前置断开（%1），请重新登录核对委托，勿重复报单").arg(reason), true);
    });
  }
  void OnRspUserLogin(CThostFtdcRspUserLoginField* row, CThostFtdcRspInfoField* info,
                      int id, bool last) override {
    const auto login = row ? *row : CThostFtdcRspUserLoginField{};
    post([this, login, id, last, code=error(info)] {
      if (s.state_ != State::Login || !last || id != pending) return;
      if (code || text(login.BrokerID) != "9999" || text(login.UserID) != "10") {
        transition(State::Offline, "登录失败 · " + errorText(code ? code : 9003), true);
        return;
      }
      s.day_ = text(login.TradingDay);
      nextRef = std::max(nextRef, text(login.MaxOrderRef).trimmed().toULongLong());
      query();
    });
  }
  void OnRspUserLogout(CThostFtdcUserLogoutField*, CThostFtdcRspInfoField* info,
                       int id, bool last) override {
    post([this, id, last, code=error(info)] {
      if (s.state_ != State::Logout || !last || id != pending) return;
      if (code) transition(State::Stale, "退出失败 · " + errorText(code), true);
      else transition(State::Offline, "已退出登录，同一模式下重新登录可继续查询");
    });
  }
  void query() {
    staging = {};
    transition(State::Query, "正在查询委托、成交、资金和持仓…");
    auto orders = owner<CThostFtdcQryOrderField>();
    auto trades = owner<CThostFtdcQryTradeField>();
    auto positions = owner<CThostFtdcQryInvestorPositionField>();
    auto funds = owner<CThostFtdcQryTradingAccountField>();
    set(funds.CurrencyID, "CNY");
    for (auto& page : pages) page = requestId();
    const int results[] = {api->ReqQryOrder(&orders, pages[0]), api->ReqQryTrade(&trades, pages[1]),
                           api->ReqQryInvestorPosition(&positions, pages[2]),
                           api->ReqQryTradingAccount(&funds, pages[3])};
    for (int rc : results) if (rc) {
      transition(State::Stale, "查询未完成 · " + errorText(rc), true);
      break;
    }
  }
  template<class Row> void page(int part, Row* row, CThostFtdcRspInfoField* info, int id, bool last) {
    post([this, part, value=row ? std::optional<Row>(*row) : std::nullopt, code=error(info), id, last] {
      if (s.state_ != State::Query || pages[part] != id) return;
      if (code) { transition(State::Stale, "查询失败 · " + errorText(code), true); return; }
      if (value) update(staging, *value);
      if (!last) return;
      pages[part] = 0;
      if (std::any_of(pages.begin(), pages.end(), [](int n){return n != 0;})) return;
      if (!staging.funds) { transition(State::Stale, "资金数据缺失，请重新查询", true); return; }
      s.book_ = std::move(staging);
      transition(State::Ready, QString("查询完成 · %1 笔委托，%2 笔成交")
                 .arg(s.book_.orders.size()).arg(s.book_.trades.size()));
    });
  }
  void OnRspQryOrder(CThostFtdcOrderField* r, CThostFtdcRspInfoField* e, int id, bool last) override {
    page(0, r, e, id, last);
  }
  void OnRspQryTrade(CThostFtdcTradeField* r, CThostFtdcRspInfoField* e, int id, bool last) override {
    page(1, r, e, id, last);
  }
  void OnRspQryInvestorPosition(CThostFtdcInvestorPositionField* r, CThostFtdcRspInfoField* e,
                                int id, bool last) override { page(2, r, e, id, last); }
  void OnRspQryTradingAccount(CThostFtdcTradingAccountField* r, CThostFtdcRspInfoField* e,
                              int id, bool last) override { page(3, r, e, id, last); }
  // A read-only snapshot has its own request ID and never participates in
  // the four-page account refresh or changes the order command state.
  void OnRspQryDepthMarketData(CThostFtdcDepthMarketDataField* row, CThostFtdcRspInfoField* info,
                               int id, bool last) override {
    if (!last || !row || error(info)) return;
    post([this, id, tick=*row] {
      if (id != depthRequest || s.day_.isEmpty() || text(tick.TradingDay) != s.day_ ||
          text(tick.ExchangeID) != "SIM") return;
      emit s.depthReceived(id, tick);
    });
  }
  void reject(State operation, int id, int code) {
    if (s.state_ != operation || pending != id || !code) return;
    if (code == 9010) s.frozen_ = true;
    const auto reason = operation == State::Insert ? QString("报单拒绝") : QString("撤单失败");
    transition(State::Ready, reason + " · " + errorText(code), true);
  }
  void OnRspOrderInsert(CThostFtdcInputOrderField*, CThostFtdcRspInfoField* e, int id, bool) override {
    post([this, id, code=error(e)] { reject(State::Insert, id, code); });
  }
  void OnRspOrderAction(CThostFtdcInputOrderActionField*, CThostFtdcRspInfoField* e, int id, bool) override {
    post([this, id, code=error(e)] { reject(State::Cancel, id, code); });
  }
  void OnRspError(CThostFtdcRspInfoField* info, int id, bool) override {
    post([this, id, code=error(info)] {
      if (id && id == depthRequest && code != 9010) return;
      // The engine can report a retained freeze before the login response.
      if (code == 9010) s.frozen_ = true;
      if (s.day_.isEmpty() || s.state_ == State::Logout) return;
      transition(State::Stale, "前置错误，请重新查询 · " + errorText(code), true);
    });
  }
  template<class Row> void push(int part, Row* r) {
    if (!r) return;
    post([this, part, row=*r] {
      if (s.day_.isEmpty() || text(row.TradingDay) != s.day_) return;
      // Each API instance dispatches on one FIFO worker. A newer push after a
      // completed page must also survive publication of the other three pages.
      if (s.state_ == State::Query && !pages[part]) update(staging, row);
      update(s.book_, row);
      if constexpr (std::is_same_v<Row, CThostFtdcOrderField>) {
        const auto o = orderOf(row);
        const auto msg = QString("委托 %1 · %2 %3 手 · %4").arg(o.ref, o.buy ? "买开" : "卖开")
                          .arg(o.lots).arg(o.status);
        // The partial simulator sends an initial working event before its fill.
        // A one-lot order must not be offered for cancellation in that interval.
        const bool inserted = s.state_ == State::Insert && (!partial_ || o.filled > 0);
        if (pendingRef == o.ref.toULongLong() && (inserted ||
            (s.state_ == State::Cancel && row.OrderStatus == THOST_FTDC_OST_Canceled))) {
          transition(State::Ready, msg);
          return;
        }
        emit s.message(msg, false);
      }
      if constexpr (std::is_same_v<Row, CThostFtdcTradeField>)
        emit s.message(QString("成交 %1 · %2 手，成交价 %3").arg(text(row.TradeID)).arg(row.Volume).arg(row.Price), false);
      emit s.changed();
    });
  }
  void OnRtnOrder(CThostFtdcOrderField* r) override { push(0, r); }
  void OnRtnTrade(CThostFtdcTradeField* r) override { push(1, r); }
  void OnRtnInvestorPosition(CThostFtdcInvestorPositionField* r) override { push(2, r); }
  void OnRtnTradingAccount(CThostFtdcTradingAccountField* r) override { push(3, r); }
};

TradingSession::TradingSession(bool partial, QObject* parent)
    : QObject(parent), link_(std::make_unique<Link>(*this, partial)) {}
bool TradingSession::partial() const { return link_->partial_; }
TradingSession::~TradingSession() { link_->shutdown(); }

void TradingSession::login(QString broker, QString user, const QString& password) {
  if (state_ != State::Offline) return;
  if (broker != "9999" || user != "10" || !password.isEmpty()) {
    emit message("登录失败 · 离线模拟使用经纪商 9999、账号 10，密码留空", true);
    return;
  }
  set(link_->credentials.BrokerID, broker);
  set(link_->credentials.UserID, user);
  link_->start();
}
void TradingSession::logout() {
  if (state_ != State::Ready && state_ != State::Stale) return;
  CThostFtdcUserLogoutField r{};
  set(r.BrokerID, "9999");
  set(r.UserID, "10");
  auto& l = *link_;
  l.transition(State::Logout, "正在退出…");
  l.pending = l.requestId();
  const int rc = l.api->ReqUserLogout(&r, l.pending);
  if (rc) l.transition(State::Stale, "退出失败 · " + errorText(rc), true);
}
void TradingSession::refresh() {
  if (state_ == State::Ready || state_ == State::Stale) link_->query();
}
int TradingSession::requestDepth(const QString& symbol) {
  if (day_.isEmpty() || state_ == State::Logout || symbol.isEmpty() ||
      symbol.size() >= int(sizeof(TThostFtdcInstrumentIDType))) return 0;
  CThostFtdcQryDepthMarketDataField query{};
  set(query.ExchangeID, "SIM");
  set(query.InstrumentID, symbol);
  auto& l = *link_;
  l.depthRequest = l.requestId();
  return l.api->ReqQryDepthMarketData(&query, l.depthRequest) == 0 ? l.depthRequest : 0;
}
void TradingSession::place(const QString& symbol, bool buy, int price, int lots) {
  if (!tradable(symbol) || !canTrade() || price < 1 || price > 1000000000 || lots < 1 || lots > 100) return;
  auto& l = *link_;
  auto r = owner<CThostFtdcInputOrderField>();
  set(r.InstrumentID, symbol);
  set(r.ExchangeID, "SIM");
  set(r.UserID, "10");
  l.pending = l.requestId();
  l.pendingRef = ++l.nextRef;
  set(r.OrderRef, QString::number(l.pendingRef));
  r.RequestID = l.pending;
  r.Direction = buy ? THOST_FTDC_D_Buy : THOST_FTDC_D_Sell;
  r.CombOffsetFlag[0] = THOST_FTDC_OF_Open;
  r.CombHedgeFlag[0] = THOST_FTDC_HF_Speculation;
  r.OrderPriceType = THOST_FTDC_OPT_LimitPrice;
  r.LimitPrice = price;
  r.VolumeTotalOriginal = lots;
  r.TimeCondition = THOST_FTDC_TC_GFD;
  r.VolumeCondition = THOST_FTDC_VC_AV;
  r.MinVolume = 1;
  r.ContingentCondition = THOST_FTDC_CC_Immediately;
  r.ForceCloseReason = THOST_FTDC_FCC_NotForceClose;
  l.transition(State::Insert, "正在提交委托…");
  l.reject(State::Insert, l.pending, l.api->ReqOrderInsert(&r, l.pending));
}
void TradingSession::cancel(qulonglong key) {
  if (!canTrade()) return;
  const auto it = book_.orders.constFind(key);
  if (it == book_.orders.cend() || it->cancelable <= 0) return;
  auto& l = *link_;
  auto r = owner<CThostFtdcInputOrderActionField>();
  set(r.InstrumentID, it->symbol);
  set(r.ExchangeID, it->exchange);
  set(r.OrderSysID, it->sysId);
  set(r.OrderRef, it->ref);
  r.ActionFlag = THOST_FTDC_AF_Delete;
  l.pending = l.requestId();
  l.pendingRef = key;
  r.RequestID = l.pending;
  l.transition(State::Cancel, "正在申请撤单…");
  l.reject(State::Cancel, l.pending, l.api->ReqOrderAction(&r, l.pending));
}
