#include "fronts.hpp"
#include "window.hpp"
#include "session.hpp"
#include "depth_panel.hpp"

#include <QComboBox>
#include <QDate>
#include <QDialog>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QLocale>
#include <QPainter>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QTabWidget>
#include <QTableWidget>
#include <QTime>
#include <QVBoxLayout>
#include <array>
#include <cfloat>
#include <cmath>

namespace {
using State = TradingSession::State;
constexpr auto buyColor = "#d44543";
constexpr auto sellColor = "#008465";
constexpr auto ink = "#172945";
constexpr auto secondary = "#63758d";
const auto theme = R"(
QWidget#desk {background:#f0f4f8;}
QWidget {font-size:13px;color:#20334e;}
QFrame[panel="true"] {background:white;border:1px solid #dfe6ef;border-radius:10px;}
QFrame#top {background:#13243e;}
QFrame#connection {background:white;border-bottom:1px solid #dfe6ef;}
QFrame#footer {background:white;border-top:1px solid #dfe6ef;}
QLabel {background:transparent;border:0;}
QLineEdit, QComboBox, QSpinBox {border:1px solid #ced9e5;background:#fbfcfe;border-radius:6px;
  padding:0 9px; font-size:14px; min-height:32px; selection-background-color:#216bd7;}
QLineEdit:focus, QComboBox:focus, QSpinBox:focus {border-color:#2c72dc;background:white;}
QLineEdit:disabled, QComboBox:disabled {background:#f1f5f9;color:#4a607a;}
QComboBox {padding-right:25px;}
QComboBox::drop-down {border:0;width:25px;}
QComboBox::down-arrow {image:none;}
QComboBox QAbstractItemView {background:white;color:#172945;selection-background-color:#e6effd;selection-color:#1259ad;}
QPushButton {background:white;color:#304962;border:1px solid #ced9e5;border-radius:6px;
  padding:0 12px;min-height:31px;font-weight:500;}
QPushButton:hover {border-color:#387adb;background:#f1f7ff;color:#145abb;}
QPushButton:pressed {background:#d9eaff;}
QPushButton:disabled {color:#93a2b4;border-color:#dfe7f0;background:#f6f8fb;}
QPushButton[primary="true"] {background:#2469db;color:white;border:none;font-weight:600;}
QPushButton[primary="true"]:hover {background:#135bc9;}
QPushButton[primary="true"]:pressed {background:#0b4cad;}
QPushButton[primary="true"]:disabled {background:#a3bfe8;}
QPushButton#buyButton,QPushButton#sellButton {color:white;border:0;font-size:16px;font-weight:600;min-height:40px;}
QPushButton#buyButton {background:#d64141;}
QPushButton#buyButton:hover {background:#be3434;}
QPushButton#buyButton:pressed {background:#aa2525;}
QPushButton#buyButton:disabled {background:#f9e4e4;color:#b67474;}
QPushButton#sellButton {background:#008768;}
QPushButton#sellButton:hover {background:#00755a;}
QPushButton#sellButton:pressed {background:#005e49;}
QPushButton#sellButton:disabled {background:#dbf1eb;color:#598d82;}
QPushButton#cancelButton:enabled {background:#fff6ee;color:#a44910;border-color:#edb380;}
QPushButton#cancelButton:hover:enabled {background:#ffe8d3;}
QPushButton[step="true"] {font-size:19px;padding:0;background:#f2f6fb;color:#245898;}
QPushButton[quick="true"] {padding:0;background:#f8fafd;color:#4d647c;font-size:12px;min-height:26px;}
QPushButton[quick="true"]:checked {background:#edf4ff;color:#195fc3;border-color:#80aff0;}
QPushButton#historyButton {border:none;background:transparent;color:#2363c2;padding:0 4px;}
QSpinBox {font-size:18px;font-weight:600;background:white;min-height:38px;}
QTabWidget::pane {border:0;background:white;}
QTabBar::tab {font-weight:500;font-size:14px;padding:0 5px;height:48px;
  margin-right:18px;background:white;color:#647890;border-bottom:3px solid white;}
QTabBar::tab:selected {color:#175ec7;font-weight:600;border-bottom-color:#2469db;}
QTabBar::tab:hover {color:#175ec7;}
QTableWidget {border:none;background:white;alternate-background-color:#f8fafd;outline:0;
  selection-color:#133f7a;selection-background-color:#e2efff;gridline-color:#eaf0f6;}
QTableWidget::item {border:none;padding:0 4px;}
QHeaderView {border:0;background:#f3f6fa;}
QHeaderView::section {border:none;border-bottom:1px solid #e5ebf2;background:#f3f6fa;
  color:#5f728a;font-weight:500;font-size:12px;padding:0 4px;}
QScrollBar:vertical {background:#f6f8fb;width:8px;}
QScrollBar::handle:vertical {background:#becbdc;min-height:24px;border-radius:4px;}
QScrollBar::add-line:vertical,QScrollBar::sub-line:vertical {height:0;}
QListWidget {border:1px solid #dfe6ef;background:white;}
QListWidget::item {padding:6px;}
)";

QIcon brand() {
  QPixmap image(256,256);
  image.fill(Qt::transparent);
  QPainter p(&image);
  p.setRenderHint(QPainter::Antialiasing);
  p.setPen(Qt::NoPen);
  QLinearGradient gradient(0,0,256,256);
  gradient.setColorAt(0,QColor("#479bf7"));
  gradient.setColorAt(1,QColor("#1d54cb"));
  p.setBrush(gradient);
  p.drawRoundedRect(4,4,248,248,60,60);
  for (int n=0; n<3; ++n) {
    const int x = 61 + n*49, y = 135 - n*33;
    p.setBrush(QColor(n == 2 ? "#8ef5e2" : "#ffffff"));
    p.drawRoundedRect(x,y,36,67,5,5);
    p.drawRect(x+14,y-21,8,109);
  }
  return QIcon(image);
}
QLabel* label(const QString& value, int size=13, const QString& color=ink, int weight=400) {
  auto* l = new QLabel(value);
  l->setTextFormat(Qt::PlainText);
  l->setStyleSheet(QString("font-size:%1px;font-weight:%2;color:%3;").arg(size).arg(weight).arg(color));
  return l;
}
QPushButton* button(const char* name, const QString& text) {
  auto* b = new QPushButton(text);
  b->setObjectName(name);
  b->setCursor(Qt::PointingHandCursor);
  b->setAutoDefault(false);
  return b;
}
QFrame* panel(const char* name) {
  auto* box = new QFrame;
  box->setObjectName(name);
  box->setProperty("panel", true);
  return box;
}
QFrame* rule(bool vertical=false) {
  auto* line = new QFrame;
  line->setStyleSheet("background:#e5ebf2;border:0;");
  if (vertical) line->setFixedSize(1,36);
  else line->setFixedHeight(1);
  return line;
}
QString money(double value) {
  if (!std::isfinite(value) || std::abs(value) == DBL_MAX) return "—";
  static const QLocale locale(QLocale::English, QLocale::UnitedStates);
  return locale.toString(value, 'f', 2);
}
QColor pnlColor(double pnl) {
  if (!std::isfinite(pnl) || std::abs(pnl) == DBL_MAX || !pnl) return QColor(ink);
  return QColor(pnl > 0 ? buyColor : sellColor);
}

class ModeSelector final : public QComboBox {
  void paintEvent(QPaintEvent* event) override {
    QComboBox::paintEvent(event);
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(QPen(QColor(secondary),1.6,Qt::SolidLine,Qt::RoundCap,Qt::RoundJoin));
    const QPoint center(width()-16,height()/2);
    const QPoint points[] = {center+QPoint(-4,-2), center+QPoint(0,2), center+QPoint(4,-2)};
    painter.drawPolyline(points,3);
  }
};

// Paint in the viewport so the empty hint cannot intercept order selection.
class Grid final : public QTableWidget {
public:
  Grid(const char* name, const QStringList& titles, QString hint) : hint_(std::move(hint)) {
    setObjectName(name);
    setColumnCount(titles.size());
    setHorizontalHeaderLabels(titles);
    setShowGrid(false);
    verticalHeader()->hide();
    verticalHeader()->setDefaultSectionSize(35);
    horizontalHeader()->setFixedHeight(34);
    horizontalHeader()->setMinimumSectionSize(65);
    horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
    horizontalHeader()->setHighlightSections(false);
    horizontalHeader()->setSectionsClickable(false);
    setSelectionMode(QAbstractItemView::SingleSelection);
    setSelectionBehavior(QAbstractItemView::SelectRows);
    setEditTriggers(QAbstractItemView::NoEditTriggers);
    setAlternatingRowColors(true);
    setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
    setMinimumHeight(102);
  }
  void row(int index, const QStringList& fields, int sideColumn, bool buy, int pnl=-1,
           double profit=0) {
    for (int col=0; col<fields.size(); ++col) {
      auto* field = item(index,col);
      if (!field) {
        field = new QTableWidgetItem;
        field->setTextAlignment(Qt::AlignCenter);
        setItem(index,col,field);
      }
      // Wide prices must remain readable, including on narrow windows.
      if (fields[col].size() > 9 || (col == 0 && fields[col].size() == 8)) {
        auto* header = horizontalHeader();
        const int width = fontMetrics().horizontalAdvance(fields[col]) + 20;
        if (width > columnWidth(col)) {
          header->setSectionResizeMode(col,QHeaderView::Fixed);
          setColumnWidth(col,width);
        }
      }
      field->setText(fields[col]);
      field->setToolTip(fields[col]);
      field->setForeground(col == sideColumn ? QColor(buy ? buyColor : sellColor) :
                           col == pnl ? pnlColor(profit) : QColor(ink));
    }
  }
  void setOnline(bool online) {
    online_ = online;
    viewport()->update();
  }
private:
  QString hint_;
  bool online_{};
  void paintEvent(QPaintEvent* e) override {
    QTableWidget::paintEvent(e);
    if (rowCount()) return;
    QPainter p(viewport());
    p.setPen(QColor("#8495ab"));
    p.drawText(viewport()->rect(), Qt::AlignCenter, online_ ? hint_ : "登录后查看" + hint_.mid(2));
  }
};
} // namespace

struct OrderWindow::Ui {
  OrderWindow& w;
  TradingSession* sessions[2];
  QComboBox *mode = new ModeSelector, *instrument = new ModeSelector;
  DepthPanel* depth = new DepthPanel;
  QLineEdit *broker = new QLineEdit("9999"), *user = new QLineEdit("10"), *password = new QLineEdit;
  QPushButton *login = button("loginButton", "登录"), *buy = button("buyButton", "买开"),
      *sell = button("sellButton", "卖开"), *cancel = button("cancelButton", "撤单"),
      *refresh = button("refreshButton", "刷新查询");
  QSpinBox *price = new QSpinBox, *volume = new QSpinBox;
  std::array<QPushButton*,4> presets{};
  QLabel *connection = label("未登录",13,"#d0dcec"), *day = label("",13,"#b6c6dc"),
      *status = label("",13,secondary), *modeHint = label("",12,secondary),
      *positionCount = label("0",13,secondary);
  std::array<QLabel*,5> amounts{};
  QTabWidget* records = new QTabWidget;
  Grid* orders = new Grid("orders", {"委托时间","合约","方向","委托价","委托量","已成交","可撤量","状态","委托号"}, "暂无当日委托");
  Grid* trades = new Grid("trades", {"成交时间","合约","方向","成交价","成交量","成交号","委托号"}, "暂无当日成交");
  Grid* positions = new Grid("positions", {"合约","方向","持仓","今仓","开仓均价","持仓盈亏","占用保证金"}, "暂无持仓");
  QDialog* history = new QDialog(&w);
  QListWidget* log = new QListWidget;
  TradingSession& session() const { return *sessions[mode->currentIndex()]; }

  explicit Ui(OrderWindow& window) : w(window),
      sessions{new TradingSession(true,&w),new TradingSession(false,&w)} {
    w.setObjectName("desk");
    w.setWindowTitle("GTrader · 下单测试台");
    w.setWindowIcon(brand());
    w.setStyleSheet(theme);
    auto* layout = new QVBoxLayout(&w);
    layout->setContentsMargins(0,0,0,0);
    layout->setSpacing(0);
    layout->addWidget(header());
    layout->addWidget(loginBar());
    auto* body = new QVBoxLayout;
    body->setContentsMargins(18,15,18,14);
    body->setSpacing(14);
    body->addWidget(fundsBar());
    auto* workspace = new QHBoxLayout;
    workspace->setSpacing(14);
    workspace->addWidget(ticket(), 24);
    workspace->addWidget(depth, 23);
    auto* reports = new QVBoxLayout;
    reports->setSpacing(14);
    reports->addWidget(recordsPanel(),3);
    reports->addWidget(positionPanel(),2);
    workspace->addLayout(reports, 58);
    body->addLayout(workspace,1);
    layout->addLayout(body,1);
    layout->addWidget(footer());
    wire();
    render();
    if (fronts::remote()) {
      if (fronts::address("md") == "invalid")
        notify("请为交易、行情网关分别设置有效且不同的端口",true);
      else
        notify(QString("离线联调 · 交易端口 %1 · 行情端口 %2 · 模拟密码留空")
            .arg(qEnvironmentVariable("GTRADER_TRADE_PORT"), qEnvironmentVariable("GTRADER_MD_PORT")), false);
    } else notify("使用默认模拟账户登录，密码留空。仅连接本机交易核心。",false);
  }
  QWidget* header() {
    auto* bar = new QFrame;
    bar->setObjectName("top");
    auto* line = new QHBoxLayout(bar);
    line->setContentsMargins(21,0,22,0);
    line->setSpacing(12);
    bar->setFixedHeight(58);
    auto* icon = new QLabel;
    icon->setPixmap(w.windowIcon().pixmap(32));
    line->addWidget(icon);
    line->addWidget(label("GTrader",21,"white",700));
    line->addWidget(label("下单测试台",15,"#cdd9e9",500));
    auto* badge = label(fronts::remote() ? "双网关联调 · 离线" : "离线模拟");
    badge->setStyleSheet("color:#82e3cf;background:#153e4c;font-weight:600;font-size:12px;border-radius:5px;padding:4px 9px;");
    badge->setFixedHeight(26);
    line->addWidget(badge,0,Qt::AlignVCenter);
    line->addStretch();
    line->addWidget(day);
    line->addSpacing(10);
    // Keep the trading day still across transient insert/cancel states.
    connection->setMinimumWidth(74);
    connection->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    line->addWidget(connection);
    return bar;
  }
  QWidget* loginBar() {
    auto* bar = new QFrame;
    bar->setObjectName("connection");
    auto* line = new QHBoxLayout(bar);
    line->setContentsMargins(22,13,22,13);
    line->setSpacing(9);
    mode->setObjectName("mode");
    mode->addItems({"每单成交一手","仅挂单"});
    mode->setMinimumWidth(158);
    mode->setAccessibleName("撮合模式");
    mode->setToolTip("两种模式各自保存独立的内存账簿");
    line->addWidget(label("撮合模式",13,secondary));
    line->addWidget(mode,3);
    auto field = [&](const char* name, const QString& caption, QLineEdit* edit, int length) {
      edit->setObjectName(name);
      edit->setMaxLength(length);
      edit->setAccessibleName(caption);
      edit->setMinimumWidth(78);
      edit->setMaximumWidth(180);
      line->addSpacing(10);
      line->addWidget(label(caption,13,secondary));
      line->addWidget(edit,2);
    };
    field("brokerId","经纪商",broker,10);
    field("userId","资金账号",user,15);
    field("password","模拟密码",password,40);
    password->setEchoMode(QLineEdit::Password);
    password->setPlaceholderText("默认留空");
    line->addSpacing(9);
    login->setFixedSize(94,34);
    login->setProperty("primary",true);
    line->addWidget(login);
    return bar;
  }
  QWidget* fundsBar() {
    auto* bar = panel("funds");
    auto* line = new QHBoxLayout(bar);
    line->setContentsMargins(4,15,4,15);
    line->setSpacing(0);
    const char* keys[] = {"balance","available","margin","frozen","profit"};
    const char* names[] = {"账户权益  ·  CNY","可用资金","占用保证金","冻结资金","持仓盈亏"};
    for (int i=0;i<5;++i) {
      if (i) line->addWidget(rule(true));
      auto* block = new QVBoxLayout;
      block->setContentsMargins(19,0,6,0);
      block->setSpacing(6);
      block->addWidget(label(names[i],13,secondary));
      amounts[i] = label("—",22,i == 1 ? "#155fc8" : ink,600);
      amounts[i]->setObjectName(keys[i]);
      amounts[i]->setMinimumHeight(27);
      block->addWidget(amounts[i]);
      line->addLayout(block,1);
    }
    amounts[3]->setToolTip("冻结保证金、冻结手续费与冻结现金合计");
    return bar;
  }
  void numberField(QVBoxLayout* col, const QString& caption, QSpinBox* edit, int max, int value) {
    col->addWidget(label(caption,13,secondary));
    auto* group = new QHBoxLayout;
    group->setSpacing(6);
    auto* minus = button("", "−");
    auto* plus = button("", "+");
    for (auto* b : {minus,plus}) { b->setProperty("step",true); b->setFixedSize(37,40); }
    minus->setAccessibleName("减少" + caption);
    plus->setAccessibleName("增加" + caption);
    edit->setRange(1,max);
    edit->setValue(value);
    edit->setButtonSymbols(QAbstractSpinBox::NoButtons);
    edit->setAlignment(Qt::AlignCenter);
    edit->setAccessibleName(caption);
    edit->setMinimumWidth(0);
    edit->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Fixed);
    QObject::connect(minus,&QPushButton::clicked,edit,&QSpinBox::stepDown);
    QObject::connect(plus,&QPushButton::clicked,edit,&QSpinBox::stepUp);
    group->addWidget(minus);
    group->addWidget(edit,1);
    group->addWidget(plus);
    col->addLayout(group);
  }
  QWidget* ticket() {
    auto* box = panel("ticket");
    box->setMinimumWidth(240);
    box->setMaximumWidth(285);
    auto* col = new QVBoxLayout(box);
    col->setContentsMargins(18,17,18,16);
    col->setSpacing(9);
    auto* heading = new QHBoxLayout;
    heading->addWidget(label("快速下单",16,ink,600));
    heading->addStretch();
    heading->addWidget(label("限价开仓",12,secondary));
    col->addLayout(heading);
    col->addWidget(rule());
    auto* symbol = new QHBoxLayout;
    instrument->setObjectName("instrument");
    instrument->setAccessibleName("合约代码");
    instrument->addItems({"TEST99", "TEST98", "TEST99-C-100", "TEST-SPD"});
    instrument->setStyleSheet("QComboBox {font-size:15px;font-weight:600;}");
    symbol->addWidget(label("SIM",13,secondary,500));
    symbol->addWidget(instrument,1);
    col->addLayout(symbol);
    col->addSpacing(3);
    price->setObjectName("price");
    volume->setObjectName("volume");
    numberField(col,"委托价格",price,1000000000,100);
    col->addSpacing(3);
    numberField(col,"委托数量（手）",volume,100,2);
    auto* quick = new QHBoxLayout;
    quick->setSpacing(6);
    int index = 0;
    for (int lots : {1,2,5,10}) {
      auto* b = button("",QString("%1 手").arg(lots));
      b->setProperty("quick",true);
      b->setProperty("lots",lots);
      b->setCheckable(true);
      b->setChecked(lots == 2);
      presets[index++] = b;
      quick->addWidget(b);
      QObject::connect(b,&QPushButton::clicked,volume,[this,lots,b]{ volume->setValue(lots); b->setChecked(true); });
    }
    col->addLayout(quick);
    auto* sides = new QHBoxLayout;
    for (auto* b : {buy,sell}) sides->addWidget(b);
    col->addSpacing(5);
    col->addLayout(sides);
    col->addSpacing(3);
    modeHint->setObjectName("modeHint");
    modeHint->setWordWrap(true);
    col->addWidget(modeHint);
    col->addStretch();
    col->addWidget(rule());
    auto* help = label("撤单确认后，未决余量仍保留冻结。",12,secondary);
    help->setWordWrap(true);
    col->addWidget(help);
    return box;
  }
  QWidget* recordsPanel() {
    auto* box = panel("ledger");
    auto* col = new QVBoxLayout(box);
    col->setContentsMargins(14,0,14,10);
    records->setObjectName("records");
    records->addTab(orders,"当日委托");
    records->addTab(trades,"当日成交");
    auto* actions = new QWidget;
    auto* line = new QHBoxLayout(actions);
    line->setContentsMargins(0,0,0,6);
    line->addWidget(refresh);
    line->addWidget(cancel);
    refresh->setToolTip("查询当日委托、成交、资金和持仓");
    cancel->setToolTip("选中一笔可撤委托，再点击撤单");
    records->setCornerWidget(actions);
    col->addWidget(records);
    return box;
  }
  QWidget* positionPanel() {
    auto* box = panel("holdings");
    auto* col = new QVBoxLayout(box);
    col->setContentsMargins(14,0,14,10);
    col->setSpacing(0);
    auto* line = new QHBoxLayout;
    line->addWidget(label("实时持仓",15,ink,600));
    line->addSpacing(9);
    line->addWidget(positionCount);
    line->addStretch();
    line->addWidget(label("多空分列  ·  单位：手",12,secondary));
    col->addLayout(line);
    col->addWidget(positions,1);
    line->itemAt(0)->widget()->setFixedHeight(46);
    return box;
  }
  QWidget* footer() {
    auto* bar = new QFrame;
    bar->setObjectName("footer");
    auto* line = new QHBoxLayout(bar);
    line->setContentsMargins(22,2,20,2);
    status->setObjectName("status");
    status->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Preferred);
    line->addWidget(status,1);
    auto* details = button("historyButton","操作日志  ›");
    line->addWidget(details);
    history->setWindowTitle("操作日志 · 最近 200 条");
    history->resize(600,340);
    auto* stack = new QVBoxLayout(history);
    stack->addWidget(log);
    QObject::connect(details,&QPushButton::clicked,history,[this]{
      history->show(); history->raise(); history->activateWindow();
    });
    return bar;
  }
  void notify(const QString& text, bool error) {
    const auto entry = QTime::currentTime().toString("HH:mm:ss") + "    " + text;
    status->setText(entry);
    status->setToolTip(entry);
    status->setStyleSheet(QString("font-size:13px;color:%1;").arg(error ? buyColor : secondary));
    auto* item = new QListWidgetItem(entry,log);
    if (error) item->setForeground(QColor(buyColor));
    if (log->count() > 200) delete log->takeItem(0);
    log->scrollToBottom();
  }
  void wire() {
    for (auto* active : sessions) {
      QObject::connect(active,&TradingSession::message,&w,[this,active](const QString& msg, bool error){
        if (active == &session()) notify(msg,error);
      });
      QObject::connect(active,&TradingSession::changed,&w,[this,active]{
        if (active == &session()) render();
      });
    }
    QObject::connect(mode,&QComboBox::currentIndexChanged,&w,[this]{
      render();
      notify("已切换至“" + mode->currentText() + "”，登录后查看该模式的账户。",false);
    });
    QObject::connect(instrument,&QComboBox::currentTextChanged,&w,[this](const QString& symbol){
      depth->select(symbol);
      render();
    });
    QObject::connect(login,&QPushButton::clicked,&w,[this]{
      if (session().state() == State::Offline) {
        session().login(broker->text().trimmed(),user->text().trimmed(),password->text());
        password->clear();
      } else session().logout();
    });
    QObject::connect(password,&QLineEdit::returnPressed,login,&QPushButton::click);
    QObject::connect(volume,&QSpinBox::valueChanged,&w,[this](int value){
      for (auto* b : presets) b->setChecked(value == b->property("lots").toInt());
    });
    for (auto* side : {buy,sell}) {
      QObject::connect(side,&QPushButton::clicked,&w,[this,side]{
        session().place(instrument->currentText(),side == buy,price->value(),volume->value());
      });
    }
    QObject::connect(refresh,&QPushButton::clicked,&w,[this]{ session().refresh(); });
    QObject::connect(cancel,&QPushButton::clicked,&w,[this]{ session().cancel(selectedOrder()); });
    QObject::connect(records,&QTabWidget::currentChanged,&w,[this]{ syncCancel(); });
    QObject::connect(orders,&QTableWidget::itemSelectionChanged,&w,[this]{ syncCancel(); });
  }
  qulonglong selectedOrder() const {
    const auto rows = orders->selectionModel()->selectedRows();
    return rows.isEmpty() ? 0 : rows.front().data(Qt::UserRole).toULongLong();
  }
  void syncCancel() {
    const auto& data = session().book().orders;
    const auto row = data.constFind(selectedOrder());
    cancel->setEnabled(session().canTrade() && records->currentIndex() == 0 &&
                       row != data.cend() && row->cancelable > 0);
  }
  void drawBook(const Snapshot& data) {
    if (data.funds) {
      const auto& f = *data.funds;
      const double values[] = {f.balance,f.available,f.margin,f.frozen,f.profit};
      for (int i=0;i<5;++i) amounts[i]->setText(money(values[i]));
      amounts[4]->setStyleSheet("font-size:22px;font-weight:600;color:" + pnlColor(f.profit).name() + ";");
    } else {
      for (auto* l : amounts) l->setText("—");
      amounts[4]->setStyleSheet("font-size:22px;font-weight:600;color:#172945;");
    }
    const bool known = data.funds.has_value();
    records->setTabText(0, known ? QString("当日委托   %1").arg(data.orders.size()) : "当日委托");
    records->setTabText(1, known ? QString("当日成交   %1").arg(data.trades.size()) : "当日成交");
    positionCount->setText(known ? QString::number(data.positions.size()) : QString{});
    if (!data.orders.isSharedWith(previous.orders)) drawOrders(data);
    if (!data.trades.isSharedWith(previous.trades)) drawTrades(data);
    if (!data.positions.isSharedWith(previous.positions)) drawPositions(data);
    previous = data;
  }
  Snapshot previous;
  void drawOrders(const Snapshot& data) {
    // New orders are prepended. Preserve the order reference, never the row number.
    const QSignalBlocker blocker(orders);
    const auto saved = selectedOrder();
    int row = 0, restore = -1;
    orders->setRowCount(data.orders.size());
    for (auto it=data.orders.cend(); it!=data.orders.cbegin();) {
      const auto& o = *--it;
      orders->row(row,{o.time,o.symbol,o.buy?"买开":"卖开",money(o.price),QString::number(o.lots),
                  QString::number(o.filled),QString::number(o.cancelable),o.status,o.ref},2,o.buy);
      orders->item(row,0)->setData(Qt::UserRole,it.key());
      if (saved && saved == it.key()) restore = row;
      ++row;
    }
    if (restore < 0) orders->clearSelection();
    else if (orders->currentRow() != restore) orders->selectRow(restore);
  }
  void drawTrades(const Snapshot& data) {
    int row = 0;
    trades->setRowCount(data.trades.size());
    for (auto it=data.trades.cend(); it!=data.trades.cbegin();) {
      const auto& t = *--it;
      trades->row(row++,{t.time,t.symbol,t.buy?"买开":"卖开",money(t.price),
                    QString::number(t.lots),t.id,t.ref},2,t.buy);
    }
  }
  void drawPositions(const Snapshot& data) {
    int row = 0;
    positions->setRowCount(data.positions.size());
    for (const auto& p : data.positions) {
      positions->row(row++,{p.symbol,p.direction,QString::number(p.lots),QString::number(p.today),
                     money(p.average),money(p.profit),money(p.margin)},1,p.direction=="多",5,p.profit);
    }
  }
  void render() {
    const auto state = session().state();
    const bool ready = state == State::Ready;
    const bool offline = state == State::Offline;
    const bool loggedIn = !session().day().isEmpty();
    mode->setEnabled(offline);
    for (auto* edit : {broker,user,password}) edit->setEnabled(offline);
    const bool tradable = TradingSession::tradable(instrument->currentText());
    depth->bind(loggedIn && state != State::Logout ? &session() : nullptr);
    modeHint->setText(!tradable ? "仅看行情。当前核心只支持 TEST99 开仓。" :
                      mode->currentIndex() == 0 ? "每单成交 1 手，剩余数量挂单。" : "仅挂单，不自动成交。");
    login->setText(loggedIn ? "退出登录" : "登录");
    login->setEnabled(offline || ready || state == State::Stale);
    buy->setEnabled(tradable && session().canTrade());
    sell->setEnabled(tradable && session().canTrade());
    refresh->setEnabled(ready || state == State::Stale);
    const auto date = QDate::fromString(session().day(),"yyyyMMdd");
    day->setText(date.isValid() ? "交易日   " + date.toString("yyyy-MM-dd") : "");
    switch (state) {
      case State::Offline: connection->setText("未登录"); break;
      case State::Login: connection->setText("登录中"); break;
      case State::Query: connection->setText("查询中"); break;
      case State::Ready: connection->setText(session().frozen() ? "账户冻结 · 仅可查询" : "●  已登录"); break;
      case State::Insert: connection->setText("报单中"); break;
      case State::Cancel: connection->setText("撤单中"); break;
      case State::Logout: connection->setText("退出中"); break;
      case State::Stale: connection->setText("数据待刷新"); break;
    }
    connection->setStyleSheet(QString("font-size:13px;color:%1;").arg(
        session().canTrade() ? "#82e3cf" : ready || state == State::Stale ? "#ffc08b" : "#d0dcec"));
    for (auto* grid : {orders,trades,positions}) grid->setOnline(loggedIn);
    drawBook(session().book());
    syncCancel();
  }
};

OrderWindow::OrderWindow(QWidget* parent) : QWidget(parent), ui(std::make_unique<Ui>(*this)) {
  setAttribute(Qt::WA_StyledBackground);
  setMinimumSize(1020,680);
  resize(1300,778);
}
OrderWindow::~OrderWindow() = default;
