#include "market_session.hpp"

#include <ThostFtdcMdApi.h>
#include <QtTest>
#include <cstring>

namespace {
using State = MarketSession::State;

bool live(const MarketSession& session, const QString& symbol) {
  const auto* row = session.depth();
  return session.state() == State::Live && session.requested() == symbol && row &&
         QString::fromLatin1(row->InstrumentID) == symbol &&
         QString::fromLatin1(row->ExchangeID) == "SIM" &&
         QString::fromLatin1(row->TradingDay) == "20261229";
}
} // namespace

class MarketSessionTest final : public QObject {
  Q_OBJECT

private slots:
  void subscribeDuringLoginAndUnsubscribe() {
    int published = 0;
    MarketSession session(nullptr);
    connect(&session, &MarketSession::changed, &session, [&] {
      if (session.depth()) ++published;
    });
    session.start("20261229");
    session.subscribe("TEST99");
    QVERIFY(!session.depth());
    QTRY_VERIFY(live(session, "TEST99"));
    const int first = session.depth()->Volume;
    session.subscribe("TEST99");
    QVERIFY(live(session, "TEST99"));
    QTRY_VERIFY(session.depth() && session.depth()->Volume > first);
    QVERIFY(published >= 2);

    session.unsubscribe();
    QVERIFY(session.requested().isEmpty());
    QVERIFY(!session.depth());
    const int before = published;
    QTRY_COMPARE(session.state(), State::Ready);
    QTest::qWait(1100); // Observe two complete 500 ms publication periods.
    QCOMPARE(published, before);
    QVERIFY(!session.depth());
    session.subscribe("TEST99");
    QTRY_VERIFY(live(session, "TEST99"));
  }

  void lastSelectionWins() {
    QStringList delivered;
    MarketSession session(nullptr);
    connect(&session, &MarketSession::changed, &session, [&] {
      if (const auto* row = session.depth()) delivered << QString::fromLatin1(row->InstrumentID);
    });
    session.start("20261229");
    QTRY_COMPARE(session.state(), State::Ready);
    // Queue changes without draining Qt's event queue between calls.
    session.subscribe("TEST99");
    session.subscribe("TEST98");
    session.subscribe("TEST99-C-100");
    session.subscribe("TEST-SPD");
    QTRY_VERIFY(live(session, "TEST-SPD"));
    QVERIFY(!delivered.isEmpty());
    for (const auto& id : delivered) QCOMPARE(id, QString("TEST-SPD"));

    delivered.clear();
    session.subscribe("TEST98");
    QVERIFY(!session.depth());
    session.unsubscribe();
    session.subscribe("TEST98");
    QTRY_VERIFY(live(session, "TEST98"));
    QCOMPARE(session.depth()->LastPrice, 90.0);
    QVERIFY(!delivered.isEmpty());
    for (const auto& id : delivered) QCOMPARE(id, QString("TEST98"));

    session.unsubscribe();
    session.subscribe("TEST98"); // A new request while the same symbol's unsubscribe is pending.
    QVERIFY(!session.depth());
    QTRY_VERIFY(live(session, "TEST98"));
  }

  void coreSnapshotExpiryAndIdentity() {
    MarketSession session(nullptr);
    session.start("20261229", true);
    session.subscribe("TEST99");
    QTRY_COMPARE(session.state(), State::Waiting);
    CThostFtdcDepthMarketDataField row{};
    std::strcpy(row.InstrumentID, "TEST99");
    std::strcpy(row.ExchangeID, "SIM");
    std::strcpy(row.TradingDay, "20261229");
    std::strcpy(row.UpdateTime, "09:01:02");
    row.BidPrice1 = 105;
    row.BidVolume1 = 2;
    session.replayDepth(row);
    QTRY_VERIFY(live(session, "TEST99"));
    QCOMPARE(session.depth()->BidVolume1, 2);
    row.BidVolume1 = 5;
    session.replayDepth(row);
    QTRY_VERIFY(session.depth() && session.depth()->BidVolume1 == 5);

    row.BidVolume1 = 6;
    std::strcpy(row.UpdateTime, "09:01:01");
    session.replayDepth(row);
    QTest::qWait(100);
    QVERIFY(session.depth() && session.depth()->BidVolume1 == 5);
    QTRY_COMPARE_WITH_TIMEOUT(session.state(), State::Stale, 5000);
    QVERIFY(!session.depth());
    std::strcpy(row.UpdateTime, "09:01:03");
    std::strcpy(row.InstrumentID, "TEST98");
    session.replayDepth(row);
    QTest::qWait(100);
    QVERIFY(!session.depth());
    std::strcpy(row.InstrumentID, "TEST99");
    session.replayDepth(row);
    QTRY_VERIFY(live(session, "TEST99"));
    QCOMPARE(session.depth()->BidVolume1, 6);
  }

  void rejectionAndRecovery() {
    MarketSession session(nullptr);
    session.start("20261228");
    session.subscribe("TEST99");
    QTRY_COMPARE(session.state(), State::Error);
    QVERIFY(!session.errorText().isEmpty());
    QVERIFY(!session.depth());

    session.stop();
    session.start("20261229");
    session.subscribe("TEST99");
    QTRY_VERIFY(live(session, "TEST99"));
    session.subscribe("UNKNOWN");
    QVERIFY(!session.depth());
    QTRY_COMPARE(session.state(), State::Error);
    QVERIFY(!session.errorText().isEmpty());
    QVERIFY(!session.depth());
    session.subscribe("TEST99-C-100");
    QTRY_VERIFY(live(session, "TEST99-C-100"));
    QVERIFY(session.errorText().isEmpty());
  }

  void logoutAndDestroyWithPendingCallbacks() {
    MarketSession session(nullptr);
    session.start("20261229");
    session.subscribe("TEST99");
    session.stop();
    QCOMPARE(session.state(), State::Offline);
    QVERIFY(session.requested().isEmpty());
    QVERIFY(!session.depth());

    session.start("20261229");
    session.subscribe("TEST98");
    QTRY_VERIFY(live(session, "TEST98"));
    session.subscribe("TEST99");
    session.stop();
    QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
    QCOMPARE(session.state(), State::Offline);
    QVERIFY(!session.depth());

    {
      MarketSession pending(nullptr);
      pending.start("20261229");
      QTRY_COMPARE(pending.state(), State::Ready);
      pending.subscribe("TEST99");
    }
    QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
    QCOMPARE(session.state(), State::Offline);
  }
};

QTEST_GUILESS_MAIN(MarketSessionTest)
#include "market_session_test.moc"
