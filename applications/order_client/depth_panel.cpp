#include "depth_panel.hpp"
#include "fronts.hpp"
#include "session.hpp"
#include <ThostFtdcMdApi.h>
#include <QButtonGroup>
#include <QGridLayout>
#include <QLabel>
#include <QPainter>
#include <QPushButton>
#include <algorithm>
#include <cfloat>
#include <cmath>
#include <limits>

namespace {
using State = MarketSession::State;
constexpr auto muted = "#647890";
constexpr auto ink = "#172945";
constexpr auto bid = "#cf3e41";
constexpr auto ask = "#008365";

QLabel* caption(const QString& text, int px, const char* color, int weight = 400) {
  auto* label = new QLabel(text);
  label->setTextFormat(Qt::PlainText);
  label->setStyleSheet(QString("font-size:%1px;color:%2;font-weight:%3;").arg(px).arg(color).arg(weight));
  return label;
}
QPushButton* action(const char* name, const QString& text) {
  auto* button = new QPushButton(text);
  button->setObjectName(name);
  button->setCursor(Qt::PointingHandCursor);
  button->setAutoDefault(false);
  return button;
}
bool validPrice(double value) {
  return std::isfinite(value) && std::abs(value) != DBL_MAX;
}
bool validLots(int value) {
  return value >= 0 && value != std::numeric_limits<int>::max();
}
QString priceText(double value) {
  // All four SIM contracts have a tick size of 1.
  return validPrice(value) ? QString::number(value, 'f', 2) : QStringLiteral("—");
}
QString stateText(State s) {
  switch (s) {
    case State::Offline: return "未登录";
    case State::Connecting: return "连接中";
    case State::Ready: return "未订阅";
    case State::Subscribing: return "订阅中";
    case State::Unsubscribing: return "退订中";
    case State::Waiting: return "等待首帧";
    case State::Live: return "已订阅";
    case State::Stale: return "行情超时";
    case State::Error: return "行情异常";
  }
  return {};
}
} // namespace

class DepthPanel::SizeBar final : public QLabel {
public:
  explicit SizeBar(bool isBid) : fill_(isBid ? "#fce8e8" : "#ddf5ee") {
    setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    setContentsMargins(0,0,5,0);
    setMinimumWidth(50);
  }
  void showLots(int lots, int largest) {
    fraction_ = validLots(lots) && largest ? double(lots) / largest : 0;
    setText(validLots(lots) ? QString::number(lots) : QStringLiteral("—"));
    update();
  }
private:
  QColor fill_;
  double fraction_{};
  void paintEvent(QPaintEvent* e) override {
    if (fraction_ > 0) {
      QPainter painter(this);
      const int length = qRound(width() * fraction_);
      painter.fillRect(width()-length, 3, length, height()-6, fill_);
    }
    QLabel::paintEvent(e);
  }
};

DepthPanel::DepthPanel() {
  setObjectName("depthPanel");
  setProperty("panel", true);
  setMinimumWidth(232);
  setMaximumWidth(300);
  setStyleSheet(R"(
    QPushButton {padding:0 8px;min-height:25px;font-size:12px;}
    QPushButton#subscriptionButton:enabled {color:#195fc3;border-color:#a8c7f4;}
    QPushButton[feed="true"] {border:0;background:#f1f5fa;color:#556b85;min-height:28px;}
    QPushButton[feed="true"]:checked {background:#e1edff;color:#175ec7;font-weight:600;}
  )");
  auto* col = new QVBoxLayout(this);
  col->setContentsMargins(14,12,14,10);
  col->setSpacing(6);
  auto* top = new QHBoxLayout;
  top->addWidget(caption("五档行情",16,ink,600));
  top->addStretch();
  status_ = caption("",12,muted);
  status_->setObjectName("marketStatus");
  top->addWidget(status_);
  toggle_ = action("subscriptionButton","订阅");
  top->addWidget(toggle_);
  col->addLayout(top);

  auto* sources = new QHBoxLayout;
  auto* group = new QButtonGroup(this);
  auto* generated = action("simFeed","模拟行情");
  core_ = action("coreFeed","核心盘口");
  generated->setToolTip("行情接口每 500 毫秒生成一帧五档报价，与交易账簿独立");
  core_->setToolTip("读取本模式交易核心的挂单和成交，经行情接口推送。无报价的档位显示为 —");
  for (auto* b : {generated,core_}) {
    b->setProperty("feed",true);
    b->setCheckable(true);
    group->addButton(b);
    sources->addWidget(b,1);
  }
  generated->setChecked(true);
  col->addLayout(sources);

  auto* info = new QHBoxLayout;
  instrument_ = caption(symbol_,14,ink,600);
  instrument_->setObjectName("depthInstrument");
  time_ = caption("—",12,muted);
  time_->setObjectName("UpdateTime");
  time_->setToolTip("模拟行情源时间。核心盘口使用交易接口返回的固定模拟时间。");
  info->addWidget(instrument_);
  info->addStretch();
  info->addWidget(time_);
  col->addLayout(info);
  auto* grid = new QGridLayout;
  grid->setVerticalSpacing(0);
  grid->setHorizontalSpacing(6);
  grid->setColumnStretch(1,5);
  grid->setColumnStretch(2,4);
  grid->addWidget(caption("档位",12,muted),0,0);
  grid->addWidget(caption("价格",12,muted),0,1,Qt::AlignRight);
  grid->addWidget(caption("数量（手）",12,muted),0,2,Qt::AlignRight);
  grid->setRowMinimumHeight(0,22);
  for (int i=0; i<10; ++i) {
    const bool isBid = i >= 5;
    const int level = isBid ? i-4 : 5-i;
    const int y = i + (isBid ? 2 : 1);
    const auto side = isBid ? QStringLiteral("Bid") : QStringLiteral("Ask");
    const auto color = isBid ? bid : ask;
    const QString title = (isBid ? QStringLiteral("买") : QStringLiteral("卖")) +
                          QStringLiteral("一二三四五").at(level-1);
    auto* price = prices_[i] = caption("—",14,color,600);
    auto* lots = sizes_[i] = new SizeBar(isBid);
    price->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    price->setObjectName(side + "Price" + QString::number(level));
    lots->setObjectName(side + "Volume" + QString::number(level));
    price->setAccessibleName(title+"价格");
    lots->setAccessibleName(title+"手数");
    grid->addWidget(caption(title,13,color),y,0);
    grid->addWidget(price,y,1);
    grid->addWidget(lots,y,2);
    grid->setRowStretch(y,1);
  }
  auto* middle = new QFrame;
  middle->setStyleSheet("QFrame#lastTick {background:#f3f7fc;border-radius:5px;}");
  middle->setObjectName("lastTick");
  auto* line = new QHBoxLayout(middle);
  line->setContentsMargins(5,4,5,4);
  line->setSpacing(4);
  last_ = caption("—",17,ink,600);
  last_->setObjectName("LastPrice");
  volume_ = caption("—",13,ink,500);
  volume_->setObjectName("Volume");
  line->addWidget(caption("最新",12,muted));
  line->addWidget(last_);
  line->addStretch();
  line->addWidget(caption("总量",12,muted));
  line->addWidget(volume_);
  grid->addWidget(middle,6,0,1,3);
  col->addLayout(grid,1);

  connect(toggle_, &QPushButton::clicked, this, [this] {
    if (market_.requested().isEmpty()) market_.subscribe(symbol_);
    else market_.unsubscribe();
  });
  connect(core_, &QPushButton::toggled, this, [this] {
    if (trader_) open(!market_.requested().isEmpty());
  });
  polling_.setInterval(500);
  connect(&polling_, &QTimer::timeout, this, &DepthPanel::pollBook);
  connect(&market_, &MarketSession::changed, this, &DepthPanel::updateFeed);
  updateFeed();
}

void DepthPanel::select(const QString& symbol) {
  if (symbol_ == symbol) return;
  symbol_ = symbol;
  instrument_->setText(symbol);
  if (!market_.requested().isEmpty()) market_.subscribe(symbol);
}

void DepthPanel::bind(TradingSession* session) {
  if (trader_ == session) return;
  if (trader_) disconnect(trader_,nullptr,this,nullptr);
  trader_ = session;
  if (trader_) {
    connect(trader_, &TradingSession::depthReceived, this,
            [this](int id, const CThostFtdcDepthMarketDataField& tick) {
      if (!request_ || id != request_ || sent_.elapsed() >= 3000) return;
      request_ = 0;
      market_.replayDepth(tick);
    });
  }
  open(true);
}

void DepthPanel::open(bool subscribe) {
  market_.stop();
  if (!trader_) return;
  market_.start(trader_->day(),core_->isChecked(),trader_->partial());
  if (subscribe) market_.subscribe(symbol_);
}

void DepthPanel::pollBook() {
  if (request_ && sent_.elapsed() < 3000) return;
  request_ = trader_->requestDepth(symbol_);
  sent_.start();
}

void DepthPanel::updateFeed() {
  const auto state = market_.state();
  const bool active = state == State::Waiting || state == State::Live || state == State::Stale;
  if (active && trader_ && core_->isChecked() && !fronts::remote()) {
    if (!polling_.isActive()) {
      polling_.start();
      pollBook();
    }
  } else {
    polling_.stop();
    request_ = 0;
  }
  toggle_->setEnabled(trader_ && state != State::Offline);
  toggle_->setText(market_.requested().isEmpty() ? "订阅" : "退订");
  status_->setToolTip(market_.errorText());
  if (status_->text() != stateText(state)) {
    status_->setText(stateText(state));
    const auto color = state == State::Live ? ask :
        state == State::Error || state == State::Stale ? "#b95014" : muted;
    status_->setStyleSheet(QString("font-size:12px;color:%1;").arg(color));
  }
  drawDepth(market_.depth());
}

void DepthPanel::drawDepth(const CThostFtdcDepthMarketDataField* row) {
  struct Level { double price; int size; };
  std::array<Level,10> levels{};
  if (row) {
    levels = {{{row->AskPrice5,row->AskVolume5}, {row->AskPrice4,row->AskVolume4},
               {row->AskPrice3,row->AskVolume3}, {row->AskPrice2,row->AskVolume2},
               {row->AskPrice1,row->AskVolume1}, {row->BidPrice1,row->BidVolume1},
               {row->BidPrice2,row->BidVolume2}, {row->BidPrice3,row->BidVolume3},
               {row->BidPrice4,row->BidVolume4}, {row->BidPrice5,row->BidVolume5}}};
  }
  int largest = 0;
  for (auto& level : levels) {
    if (!row || !validPrice(level.price) || !validLots(level.size)) level = {DBL_MAX,-1};
    else largest = std::max(largest,level.size);
  }
  for (int i=0; i<10; ++i) {
    prices_[i]->setText(priceText(levels[i].price));
    sizes_[i]->showLots(levels[i].size,largest);
  }
  last_->setText(row ? priceText(row->LastPrice) : QStringLiteral("—"));
  volume_->setText(row && validLots(row->Volume) ? QString::number(row->Volume) : QStringLiteral("—"));
  time_->setText(row ? QString("%1.%2").arg(QString::fromLatin1(row->UpdateTime,8))
                                      .arg(row->UpdateMillisec,3,10,QChar('0')) : QStringLiteral("—"));
}
