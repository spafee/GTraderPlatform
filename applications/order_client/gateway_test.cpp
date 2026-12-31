#include "window.hpp"
#include <QFile>
#include <QLabel>
#include <QPushButton>
#include <QTableWidget>
#include <QtTest>

// Each invocation is a fresh desktop process against the same gateway book.
class GatewayTest final : public QObject {
  Q_OBJECT
  OrderWindow desk;
  QPushButton* button(const char* name) { return desk.findChild<QPushButton*>(name); }
  QString label(const char* name) { return desk.findChild<QLabel*>(name)->text(); }
  QTableWidget* table(const char* name) { return desk.findChild<QTableWidget*>(name); }
  QString state() {
    auto* item = table("orders")->item(0, 7);
    return item ? item->text() : QString{};
  }
  void signalHarness(const char* file) {
    QFile marker(qEnvironmentVariable("GTRADER_TEST_DIR") + "/" + file);
    QVERIFY(marker.open(QIODevice::WriteOnly | QIODevice::NewOnly));
  }
 private slots:
  void init() {
    QVERIFY(!qEnvironmentVariableIsEmpty("GTRADER_TEST_DIR"));
    desk.show();
    QVERIFY(QTest::qWaitForWindowExposed(&desk));
    button("loginButton")->click();
  }
  void leaveWorking() {
    QTRY_VERIFY(button("buyButton")->isEnabled());
    QCOMPARE(table("orders")->rowCount(), 0);
    button("buyButton")->click();
    QTRY_COMPARE(state(), "部分成交");
    QTRY_COMPARE(label("available"), "997,998.00");
    // Close without orderly logout or cancel.
  }
  void recoverAndDisconnect() {
    QTRY_VERIFY(button("buyButton")->isEnabled());
    QCOMPARE(state(), "部分成交");
    QCOMPARE(table("orders")->rowCount(), 1);
    QCOMPARE(table("trades")->rowCount(), 1);
    QCOMPARE(table("positions")->rowCount(), 1);
    QCOMPARE(label("available"), "997,998.00");
    QTRY_COMPARE(label("marketStatus"), "已订阅");
    QVERIFY(label("BidPrice5") != "—");
    signalHarness("stop-md");
    QTRY_COMPARE_WITH_TIMEOUT(label("marketStatus"), "行情异常", 10000);
    QCOMPARE(label("BidPrice5"), "—");
    QVERIFY(button("refreshButton")->isEnabled());
    button("refreshButton")->click();
    QTRY_VERIFY(button("refreshButton")->isEnabled());
    QCOMPARE(state(), "部分成交");
    table("orders")->selectRow(0);
    QTRY_VERIFY(button("cancelButton")->isEnabled());
    button("cancelButton")->click();
    QTRY_COMPARE(state(), "已撤单");
    QCOMPARE(label("frozen"), "1,001.00");
    QCOMPARE(table("trades")->rowCount(), 1);
    signalHarness("stop-td");
    QTRY_VERIFY_WITH_TIMEOUT(label("status").contains("交易前置断开"), 10000);
    QVERIFY(!button("buyButton")->isEnabled());
    QVERIFY(!button("cancelButton")->isEnabled());
    QVERIFY(!button("refreshButton")->isEnabled());
  }
  void noFallback() {
    QTRY_VERIFY(label("status").contains("交易前置断开"));
    QVERIFY(!button("buyButton")->isEnabled());
    QCOMPARE(table("orders")->rowCount(), 0);
  }
};
QTEST_MAIN(GatewayTest)
#include "gateway_test.moc"
