#include "window.hpp"

#include <QComboBox>
#include <QDir>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QSpinBox>
#include <QTabBar>
#include <QTabWidget>
#include <QTableWidget>
#include <QtTest>

namespace {
QString cell(QTableWidget* table, int row, int column) {
  const auto* item = table->item(row, column);
  return item ? item->text() : QString{};
}

int findRow(QTableWidget* table, int column, const QString& text) {
  for (int i = 0; i < table->rowCount(); ++i)
    if (cell(table, i, column) == text) return i;
  return -1;
}

void click(QWidget* widget) {
  QTest::mouseClick(widget, Qt::LeftButton);
}
} // namespace

class WindowTest final : public QObject {
  Q_OBJECT

  OrderWindow* window{};
  QPushButton *loginButton{}, *buyButton{}, *sellButton{}, *cancelButton{}, *refreshButton{};
  QTableWidget *orders{}, *trades{}, *positions{};
  QSpinBox *price{}, *volume{};
  QComboBox *mode{}, *instrument{};
  QPushButton *subscriptionButton{}, *coreFeed{}, *simFeed{};
  QString quote(const QString& name) const {
    auto* widget = window->findChild<QLabel*>(name);
    return widget ? widget->text() : QStringLiteral("missing ")+name;
  }
  QTabWidget* records{};
  QLabel *balance{}, *available{}, *frozen{}, *margin{}, *profit{}, *status{};

  void shot(const QString& name) {
    const auto path = qEnvironmentVariable("GTRADER_ORDER_SHOTS");
    if (path.isEmpty()) return;
    QDir dir(path);
    QVERIFY(dir.mkpath("."));
    QCoreApplication::sendPostedEvents(nullptr, QEvent::LayoutRequest);
    QVERIFY(window->grab().save(dir.filePath(name + ".png")));
    if (name == "01-login")
      QVERIFY(window->windowIcon().pixmap(256,256).save(dir.filePath("icon.png")));
  }

  void tab(int index) {
    auto* bar = records->tabBar();
    QTest::mouseClick(bar, Qt::LeftButton, Qt::NoModifier, bar->tabRect(index).center());
    QCOMPARE(records->currentIndex(), index);
  }

  void selectOrder(int row) {
    auto* item = orders->item(row, 1);
    QVERIFY(item && orders->isVisible());
    orders->scrollToItem(item);
    QTest::mouseClick(orders->viewport(), Qt::LeftButton, Qt::NoModifier,
                      orders->visualItemRect(item).center());
    QCOMPARE(orders->currentRow(), row);
  }

  QStringList snapshot() const {
    QStringList state{balance->text(), available->text(), frozen->text(), margin->text(), profit->text()};
    for (auto* table : {orders, trades, positions}) {
      state << QString::number(table->rowCount());
      for (int row = 0; row < table->rowCount(); ++row)
        for (int col = 0; col < table->columnCount(); ++col) state << cell(table, row, col);
    }
    return state;
  }

private slots:
  void init() {
    window = new OrderWindow;
    window->show();
    QVERIFY(QTest::qWaitForWindowExposed(window));
#define BIND(name) do { \
    name = window->findChild<decltype(name)>(#name); \
    QVERIFY2(name, #name); \
  } while (false)
    BIND(loginButton);
    BIND(buyButton);
    BIND(sellButton);
    BIND(cancelButton);
    BIND(refreshButton);
    BIND(orders);
    BIND(trades);
    BIND(positions);
    BIND(mode);
    BIND(instrument);
    BIND(subscriptionButton);
    BIND(coreFeed);
    BIND(simFeed);
    BIND(records);
    BIND(price);
    BIND(volume);
    BIND(balance);
    BIND(available);
    BIND(frozen);
    BIND(margin);
    BIND(profit);
    BIND(status);
#undef BIND
  }

  void cleanup() {
    delete window;
    window = nullptr;
  }

  void subscribeSwitchAndStop() {
    QCOMPARE(instrument->currentText(), "TEST99");
    QVERIFY(!subscriptionButton->isEnabled());
    QCOMPARE(quote("LastPrice"), "—");
    click(loginButton);
    QTRY_VERIFY(buyButton->isEnabled());
    QTRY_COMPARE(quote("marketStatus"), "已订阅");
    const auto account = snapshot();
    const int initial = quote("Volume").toInt();
    const auto firstTime = quote("UpdateTime");
    QTRY_VERIFY(quote("Volume").toInt() > initial);
    QVERIFY(firstTime != quote("UpdateTime"));
    const int tick = quote("Volume").toInt()-1;
    const auto last = quote("LastPrice").toDouble();
    QVERIFY(last >= 99 && last <= 102);
    for (int i=1; i<=5; ++i) {
      const QString n = QString::number(i);
      QCOMPARE(quote("AskPrice"+n).toDouble(), last+i);
      QCOMPARE(quote("BidPrice"+n).toDouble(), last-i);
      QCOMPARE(quote("AskVolume"+n).toInt(), i+1+tick%5);
      QCOMPARE(quote("BidVolume"+n).toInt(), i+tick%7);
    }
    shot("07-depth");
    price->setValue(123);
    volume->setValue(8);
    instrument->setCurrentText("TEST98");
    QCOMPARE(quote("LastPrice"), "—");
    QVERIFY(!buyButton->isEnabled() && !sellButton->isEnabled());
    QTRY_COMPARE(quote("LastPrice"), "90.00");
    QCOMPARE(quote("depthInstrument"), "TEST98");
    QCOMPARE(quote("AskPrice5"), "95.00");
    QCOMPARE(quote("BidPrice5"), "85.00");
    shot("08-quote-only");
    click(subscriptionButton);
    QTRY_COMPARE(quote("marketStatus"), "未订阅");
    QCOMPARE(subscriptionButton->text(), "订阅");
    instrument->setCurrentText("TEST99-C-100");
    QTest::qWait(600);
    for (const auto& prefix : {"BidPrice","BidVolume","AskPrice","AskVolume"})
      for (int i=1; i<=5; ++i) QCOMPARE(quote(prefix+QString::number(i)), "—");
    for (const auto& name : {"UpdateTime","LastPrice","Volume"}) QCOMPARE(quote(name), "—");
    shot("09-unsubscribed");

    click(subscriptionButton);
    QTRY_COMPARE(quote("marketStatus"), "已订阅");
    QVERIFY(quote("LastPrice").toDouble() >= 7 && quote("LastPrice").toDouble() <= 10);
    instrument->setCurrentText("TEST-SPD");
    instrument->setCurrentText("TEST99");
    instrument->setCurrentText("TEST-SPD");
    QTRY_COMPARE(quote("marketStatus"), "已订阅");
    QCOMPARE(quote("depthInstrument"), "TEST-SPD");
    QVERIFY(quote("LastPrice").toDouble() >= 9 && quote("LastPrice").toDouble() <= 12);
    QVERIFY(!sellButton->isEnabled() && !buyButton->isEnabled());
    QCOMPARE(snapshot(), account);
    instrument->setCurrentText("TEST99");
    QTRY_VERIFY(quote("LastPrice").toDouble() >= 99);
    QVERIFY(buyButton->isEnabled() && sellButton->isEnabled());
    QCOMPARE(price->value(), 123);
    QCOMPARE(volume->value(), 8);
    QCOMPARE(snapshot(), account);
    click(loginButton);
    QTRY_COMPARE(quote("marketStatus"), "未登录");
    QCOMPARE(quote("BidPrice1"), "—");
    QVERIFY(!subscriptionButton->isEnabled());
  }

  void coreBookUsesSelectedSession() {
    click(coreFeed);
    click(loginButton);
    QTRY_VERIFY(buyButton->isEnabled());
    QTRY_COMPARE(quote("marketStatus"), "已订阅");
    QCOMPARE(quote("LastPrice"), "—");
    QCOMPARE(quote("Volume"), "0");
    QCOMPARE(quote("AskVolume1"), "—");
    price->setValue(117);
    volume->setValue(3);
    click(buyButton);
    QTRY_COMPARE(quote("LastPrice"), "117.00");
    QCOMPARE(quote("Volume"), "1");
    QCOMPARE(quote("BidPrice1"), "117.00");
    QCOMPARE(quote("BidVolume1"), "2");
    QCOMPARE(quote("BidPrice2"), "—");
    QCOMPARE(quote("AskPrice1"), "—");
    price->setValue(121);
    volume->setValue(4);
    click(sellButton);
    QTRY_COMPARE(quote("AskPrice1"), "121.00");
    QCOMPARE(quote("AskVolume1"), "3");
    QCOMPARE(quote("BidVolume1"), "2");
    QCOMPARE(quote("Volume"), "2");
    selectOrder(1);
    shot("10-core");
    const auto before = snapshot();
    click(simFeed);
    QTRY_VERIFY(quote("BidPrice5").toDouble() > 0);
    click(coreFeed);
    QTRY_COMPARE(quote("BidVolume1"), "2");
    QCOMPARE(snapshot(), before);
    const QString selected = cell(orders, orders->currentRow(), 8);
    refreshButton->click();
    instrument->setCurrentText("TEST98");
    instrument->setCurrentText("TEST99");
    QTRY_VERIFY(cancelButton->isEnabled());
    QTRY_COMPARE(quote("BidVolume1"), "2");
    QCOMPARE(quote("AskVolume1"), "3");
    QCOMPARE(cell(orders, orders->currentRow(), 8), selected);
    QCOMPARE(snapshot(), before);
    instrument->setCurrentText("TEST98");
    QTRY_COMPARE(quote("marketStatus"), "已订阅");
    QCOMPARE(quote("BidVolume1"), "—");
    QVERIFY(!buyButton->isEnabled() && cancelButton->isEnabled());
    click(cancelButton);
    QTRY_COMPARE(cell(orders,1,7), "已撤单");
    instrument->setCurrentText("TEST99");
    QTRY_COMPARE(quote("AskVolume1"), "3");
    QCOMPARE(quote("BidPrice1"), "—");
    QCOMPARE(quote("BidVolume1"), "—");
    selectOrder(0);
    click(cancelButton);
    QTRY_COMPARE(quote("AskVolume1"), "—");
    QCOMPARE(quote("Volume"), "2");
    QCOMPARE(quote("LastPrice"), "121.00");
    click(loginButton);
    QTRY_VERIFY(mode->isEnabled());
    mode->setCurrentIndex(1);
    click(loginButton);
    QTRY_COMPARE(quote("marketStatus"), "已订阅");
    QCOMPARE(quote("Volume"), "0");
    QCOMPARE(quote("LastPrice"), "—");
    QVERIFY(buyButton->isEnabled());
    click(buyButton);
    QTRY_COMPARE(quote("BidVolume1"), "4");
    QCOMPARE(quote("LastPrice"), "—");
    QCOMPARE(quote("Volume"), "0");
    click(subscriptionButton);
    QTRY_COMPARE(quote("marketStatus"), "未订阅");
    QTest::qWait(650);
    QCOMPARE(quote("BidPrice1"), "—");
  }

  void fiveCoreLevelsAndPriceAggregation() {
    mode->setCurrentIndex(1);
    click(coreFeed);
    click(loginButton);
    QTRY_VERIFY(buyButton->isEnabled());
    // Five distinct levels per side, plus a second order at the best bid.
    for (int level=5; level>=1; --level) {
      price->setValue(100-level);
      volume->setValue(level);
      click(buyButton);
      QTRY_VERIFY(sellButton->isEnabled());
      price->setValue(100+level);
      volume->setValue(2*level);
      click(sellButton);
      QTRY_VERIFY(buyButton->isEnabled());
    }
    price->setValue(99);
    volume->setValue(4);
    click(buyButton);
    QTRY_COMPARE(quote("BidVolume1"), "5");
    QCOMPARE(orders->rowCount(), 11);
    QCOMPARE(trades->rowCount(), 0);
    for (int i=1; i<=5; ++i) {
      const QString n = QString::number(i);
      QCOMPARE(quote("AskPrice"+n).toDouble(), 100+i);
      QCOMPARE(quote("BidPrice"+n).toDouble(), 100-i);
      QCOMPARE(quote("AskVolume"+n).toInt(), 2*i);
      QCOMPARE(quote("BidVolume"+n).toInt(), i == 1 ? 5 : i);
    }
    selectOrder(0);
    shot("11-core-five-levels");
    click(cancelButton);
    QTRY_COMPARE(quote("BidVolume1"), "1");
    QCOMPARE(quote("BidPrice1"), "99.00");
    QCOMPARE(quote("AskVolume5"), "10");
  }

  void loginErrorsAndModeIsolation() {
    auto* user = window->findChild<QLineEdit*>("userId");
    auto* password = window->findChild<QLineEdit*>("password");
    QVERIFY(user && password);
    user->setText("11");
    click(loginButton);
    QTRY_VERIFY(status->text().contains("登录失败"));
    QVERIFY(!buyButton->isEnabled() && !sellButton->isEnabled() && !refreshButton->isEnabled());
    user->setText("10");
    password->setText("invalid-demo");
    click(loginButton);
    QVERIFY(!buyButton->isEnabled() && !sellButton->isEnabled());
    QVERIFY(!status->text().contains("invalid-demo"));
    password->clear();

    click(loginButton);
    QTRY_VERIFY(buyButton->isEnabled());
    volume->setValue(1);
    click(buyButton);
    QTRY_COMPARE(cell(orders, 0, 7), "全部成交");
    QTRY_COMPARE(available->text(), "998,999.00");
    QTRY_COMPARE(positions->rowCount(), 1);
    QCOMPARE(frozen->text(), "0.00");
    QCOMPARE(cell(orders, 0, 5), "1");
    QCOMPARE(cell(orders, 0, 6), "0");
    QCOMPARE(trades->rowCount(), 1);
    selectOrder(0);
    QVERIFY(!cancelButton->isEnabled());
    const auto filled = snapshot();

    click(loginButton);
    QTRY_VERIFY(mode->isEnabled() && loginButton->isEnabled());
    mode->setCurrentIndex(1);
    click(loginButton);
    QTRY_VERIFY(sellButton->isEnabled());
    QCOMPARE(orders->rowCount(), 0);
    QCOMPARE(trades->rowCount(), 0);
    QCOMPARE(positions->rowCount(), 0);
    QCOMPARE(available->text(), "1,000,000.00");
    volume->setValue(1);
    click(sellButton);
    QTRY_COMPARE(cell(orders, 0, 7), "已报");
    QTRY_COMPARE(frozen->text(), "1,001.00");
    QCOMPARE(positions->rowCount(), 0);
    QCOMPARE(trades->rowCount(), 0);
    const auto working = snapshot();

    // Both APIs own an order numbered 1. Switching twice must not mix the two books.
    for (const int other : {0, 1}) {
      click(loginButton);
      QTRY_VERIFY(mode->isEnabled() && loginButton->isEnabled());
      mode->setCurrentIndex(other);
      click(loginButton);
      QTRY_VERIFY(buyButton->isEnabled());
      QTRY_COMPARE(snapshot(), other == 0 ? filled : working);
    }
  }

  void partialFillsAndRecovery() {
    const auto* broker = window->findChild<QLineEdit*>("brokerId");
    const auto* user = window->findChild<QLineEdit*>("userId");
    const auto* password = window->findChild<QLineEdit*>("password");
    QVERIFY(broker && user && password);
    QCOMPARE(broker->text(), "9999");
    QCOMPARE(user->text(), "10");
    QVERIFY(password->text().isEmpty());
    QCOMPARE(password->echoMode(), QLineEdit::Password);
    QCOMPARE(price->value(), 100);
    QCOMPARE(volume->value(), 2);
    QCOMPARE(mode->currentIndex(), 0);
    QVERIFY(!buyButton->isEnabled() && !sellButton->isEnabled() && !cancelButton->isEnabled());
    shot("01-login");

    click(loginButton);
    QTRY_VERIFY(buyButton->isEnabled() && sellButton->isEnabled());
    QTRY_COMPARE(available->text(), "1,000,000.00");
    QCOMPARE(orders->rowCount(), 0);
    QCOMPARE(trades->rowCount(), 0);
    QCOMPARE(positions->rowCount(), 0);
    click(buyButton);
    QTRY_COMPARE(cell(orders, 0, 7), "部分成交");
    QTRY_COMPARE(available->text(), "997,998.00");
    QTRY_COMPARE(positions->rowCount(), 1);
    QCOMPARE(cell(orders, 0, 1), "TEST99");
    QCOMPARE(cell(orders, 0, 2), "买开");
    QCOMPARE(cell(orders, 0, 4), "2");
    QCOMPARE(cell(orders, 0, 5), "1");
    QCOMPARE(cell(orders, 0, 6), "1");
    const auto buyRef = cell(orders, 0, 8);
    QVERIFY(!buyRef.isEmpty());
    QCOMPARE(cell(trades, 0, 6), buyRef);
    QCOMPARE(balance->text(), "999,999.00");
    QCOMPARE(frozen->text(), "1,001.00");
    QCOMPARE(margin->text(), "1,000.00");

    price->setValue(105);
    volume->setValue(3);
    click(sellButton);
    QTRY_COMPARE(orders->rowCount(), 2);
    QTRY_COMPARE(cell(orders, 0, 7), "部分成交");
    QTRY_COMPARE(positions->rowCount(), 2);
    QTRY_COMPARE(available->text(), "995,000.00");
    QCOMPARE(cell(orders, 0, 2), "卖开");
    QCOMPARE(cell(orders, 0, 6), "2");
    const auto sellRef = cell(orders, 0, 8);
    QVERIFY(!sellRef.isEmpty() && sellRef != buyRef);
    QCOMPARE(cell(orders, 1, 8), buyRef);
    QCOMPARE(frozen->text(), "3,003.00");
    QCOMPARE(balance->text(), "1,000,003.00");
    QCOMPARE(margin->text(), "2,000.00");
    QCOMPARE(profit->text(), "5.00");
    for (const auto& side : {QStringLiteral("多"), QStringLiteral("空")}) {
      const int row = findRow(positions, 1, side);
      QVERIFY(row >= 0);
      QCOMPARE(cell(positions, row, 0), "TEST99");
      QCOMPARE(cell(positions, row, 2), "1");
      QCOMPARE(cell(positions, row, 3), "1");
      QCOMPARE(cell(positions, row, 6), "1,000.00");
    }
    shot("02-orders");

    selectOrder(1);
    QVERIFY(cancelButton->isEnabled());
    tab(1);
    QVERIFY(!cancelButton->isEnabled());
    QCOMPARE(trades->rowCount(), 2);
    QCOMPARE(cell(trades, 0, 2), "卖开");
    QCOMPARE(cell(trades, 0, 4), "1");
    QCOMPARE(cell(trades, 0, 6), sellRef);
    QCOMPARE(cell(trades, 1, 6), buyRef);
    QVERIFY(cell(trades, 0, 5) != cell(trades, 1, 5));
    shot("03-trades");
    tab(0);
    selectOrder(1);
    QVERIFY(cancelButton->isEnabled());
    click(cancelButton);
    QTRY_COMPARE(cell(orders, 1, 7), "已撤单");
    // Cancel confirms order state. The late-fill window still reserves the unfilled lots.
    QCOMPARE(frozen->text(), "3,003.00");
    QCOMPARE(available->text(), "995,000.00");
    QCOMPARE(cell(orders, 1, 8), buyRef);
    QCOMPARE(cell(orders, 1, 5), "1");
    QCOMPARE(cell(orders, 1, 6), "0");
    QCOMPARE(cell(orders, 0, 7), "部分成交");
    selectOrder(1);
    QVERIFY(!cancelButton->isEnabled());
    shot("04-cancel");

    const auto expected = snapshot();
    // Inspect the request inside the click signal. Qt may process queued events
    // before mouseClick returns on some platform plugins.
    connect(refreshButton, &QPushButton::clicked, this, [this] {
      QVERIFY(!refreshButton->isEnabled());
    });
    for (int i = 0; i < 2; ++i) {
      QVERIFY(refreshButton->isEnabled());
      click(refreshButton);
      QTRY_VERIFY(refreshButton->isEnabled());
      QVERIFY(status->text().contains("查询完成"));
      QCOMPARE(snapshot(), expected);
    }
    click(loginButton);
    QTRY_VERIFY(loginButton->isEnabled() && mode->isEnabled() && !buyButton->isEnabled());
    QVERIFY(!sellButton->isEnabled() && !cancelButton->isEnabled());
    click(loginButton);
    QTRY_VERIFY(buyButton->isEnabled());
    QTRY_COMPARE(snapshot(), expected);
    selectOrder(0);
    QVERIFY(cancelButton->isEnabled());
    click(cancelButton);
    QTRY_COMPARE(cell(orders, 0, 7), "已撤单");
    QCOMPARE(frozen->text(), "3,003.00");
    QCOMPARE(available->text(), "995,000.00");
    QCOMPARE(trades->rowCount(), 2);
  }

  void selectionFollowsOrderReference() {
    window->resize(1024, 700);
    mode->setCurrentIndex(1);
    click(loginButton);
    QTRY_VERIFY(buyButton->isEnabled());
    click(buyButton);
    QTRY_COMPARE(orders->rowCount(), 1);
    selectOrder(0);
    const QString ref = cell(orders, 0, 8);
    click(sellButton);
    QTRY_COMPARE(orders->rowCount(), 2);
    QCOMPARE(orders->currentRow(), 1);
    QCOMPARE(cell(orders, 1, 8), ref);
    click(refreshButton);
    QTRY_VERIFY(cancelButton->isEnabled());
    shot("06-selection");
    click(cancelButton);
    QTRY_COMPARE(cell(orders, 1, 7), "已撤单");
    QCOMPARE(cell(orders, 1, 8), ref);
    QCOMPARE(cell(orders, 0, 7), "已报");
    QCOMPARE(cell(orders, 0, 6), "2");
    QVERIFY(!cancelButton->isEnabled());
    price->setValue(1000000000);
    click(buyButton);
    QTRY_COMPARE(cell(orders, 0, 3), "1,000,000,000.00");
    QVERIFY(orders->columnWidth(3) >= orders->fontMetrics().horizontalAdvance(cell(orders, 0, 3)));
    QVERIFY(!cancelButton->isEnabled());
  }

  void closeWithPendingCallbacks() {
    // Destroy the window before queued connection, order and query replies run.
    loginButton->click();
    delete window;
    window = nullptr;
    QCoreApplication::processEvents();
    for (const char* button : {"buyButton", "refreshButton"}) {
      OrderWindow other;
      other.findChild<QPushButton*>("loginButton")->click();
      auto* action = other.findChild<QPushButton*>(button);
      QTRY_VERIFY(action->isEnabled());
      action->click();
      QVERIFY(!action->isEnabled());
    }
    QCoreApplication::processEvents();
  }

  void workingOnlyAndRejection() {
    mode->setCurrentIndex(1);
    click(loginButton);
    QTRY_VERIFY(buyButton->isEnabled());
    volume->setValue(100);
    QCOMPARE(volume->value(), 100);
    click(buyButton);
    QTRY_COMPARE(cell(orders, 0, 7), "已报");
    QTRY_COMPARE(frozen->text(), "100,100.00");
    QCOMPARE(available->text(), "899,900.00");
    QCOMPARE(balance->text(), "1,000,000.00");
    QCOMPARE(cell(orders, 0, 5), "0");
    QCOMPARE(cell(orders, 0, 6), "100");

    volume->setValue(1);
    click(buyButton);
    QTRY_VERIFY2(status->text().contains("9006"), qPrintable(status->text()));
    QCOMPARE(orders->rowCount(), 1);
    QCOMPARE(trades->rowCount(), 0);
    QCOMPARE(positions->rowCount(), 0);
    QCOMPARE(frozen->text(), "100,100.00");
    shot("05-rejected");
    selectOrder(0);
    QVERIFY(cancelButton->isEnabled());
    click(cancelButton);
    QTRY_COMPARE(cell(orders, 0, 7), "已撤单");
    QCOMPARE(available->text(), "899,900.00");
    QCOMPARE(frozen->text(), "100,100.00");
    QCOMPARE(margin->text(), "0.00");
    QCOMPARE(trades->rowCount(), 0);
    QCOMPARE(positions->rowCount(), 0);
  }
};

QTEST_MAIN(WindowTest)
#include "window_test.moc"
