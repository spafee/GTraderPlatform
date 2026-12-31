#include "replay.hpp"
#include <QApplication>
#include <QFile>
#include <QLocalSocket>
#include <QPushButton>
#include <QTemporaryDir>
#include <QTest>

namespace {
bool play(const QString& dir, const QString& batch, const QString& vendor,
          const QString& evidence, const QString& barrier = {}) {
  UatReplay window;
  if (!window.open(dir, batch, vendor, evidence)) return false;
  window.show();
  auto* next = window.findChild<QPushButton*>("next");
  if (!next || window.findChildren<QPushButton*>().size() != 1) return false;
  const auto step = [&](const QString& name, const QByteArray& stage, int rows) {
    QLocalSocket socket;
    socket.connectToServer(dir + "/orders.sock");
    if (!QTest::qWaitFor([&] { return socket.canReadLine(); }, 3000)) return false;
    const auto frame = socket.readAll();
    if (!frame.startsWith("UAT1REPLAY\t" + batch.toLatin1() + "\t" + vendor.toLatin1() + "\t" + stage + "\n") ||
        frame.count('\n') != rows + 1 || frame.count("\tWORKING\t0\n") != (rows ? 3 : 0) ||
        frame.count("\tCANCELED\t0\n") != (rows == 6 ? 3 : 0)) return false;
    if (barrier.isEmpty()) return frame.count("\t        1234\t") == rows;
    if (!window.grab().save(barrier + "/" + name + ".png")) return false;
    return QTest::qWaitFor([&] { return QFile::exists(barrier + "/" + name + ".go"); }, 90000);
  };
  if (!step("ready", "WAITING", 0)) return false;
  QTest::mouseClick(next, Qt::LeftButton);
  if (!step("working", "WORKING", 3)) return false;
  QTest::mouseClick(next, Qt::LeftButton);
  return !next->isEnabled() && step("canceled", "CANCELED", 6);
}
}

int main(int argc, char** argv) {
  QApplication app(argc, argv);
  const auto a = app.arguments();
  if (a.size() == 6) return play(a[1], a[2], a[3], a[4], a[5]) ? 0 : 1;
  QTemporaryDir tmp("/tmp/uat-replay-XXXXXX");
  if (!tmp.isValid() || a.size() != 1) return 2;
  const auto dir = tmp.path();
  const auto write = [&](const QByteArray& source, QByteArray id, bool partial = false) {
    QFile file(dir + "/" + QString::fromLatin1(source) + ".tsv");
    const auto row = source + "\tbatch\tCTP\t20261229\trb2701\t1\t" + id + "\tBUY\t100\t1\t";
    QByteArray data = "source\trun\tvendor\tday\tsymbol\tref\tsys\tside\tprice_ticks\tlots\tstate\tfilled\n";
    data += row + "WORKING\t0\n";
    if (!partial) data += row + "CANCELED\t0\n";
    return file.open(QIODevice::WriteOnly) && file.write(data) == data.size();
  };
  const QByteArray id = "        1234";
  if (!write("client", id) || !write("platform", id) || !write("counter", id) ||
      !play(dir + "/ok", "batch", "CTP", dir)) return 3;
  const auto rejected = [&] {
    UatReplay window;
    return !window.open(dir + "/bad", "batch", "CTP", dir) && !QFile::exists(dir + "/bad/orders.sock");
  };
  return write("counter", id.trimmed()) && rejected() && write("counter", id, true) && rejected() ? 0 : 4;
}
