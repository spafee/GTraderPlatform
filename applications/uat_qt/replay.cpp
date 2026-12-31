#include "replay.hpp"
#include <QDate>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QLabel>
#include <QLocalSocket>
#include <QPushButton>
#include <QRegularExpression>
#include <QVBoxLayout>

namespace {
bool valid(const QList<QByteArray>& fields, const QString& run, const QString& vendor) {
  const auto matches = [](const QByteArray& value, const QString& pattern) {
    return QRegularExpression("\\A" + pattern + "\\z").match(QString::fromLatin1(value)).hasMatch();
  };
  const auto date = QDate::fromString(QString::fromLatin1(fields[3]), "yyyyMMdd");
  const auto ticks = fields[8].toLongLong();
  return matches(fields[1], "[A-Za-z0-9_-]{1,32}") && QString::fromLatin1(fields[1]) == run &&
         (vendor == "CTP" || vendor == "TAP") && QString::fromLatin1(fields[2]) == vendor &&
         date.isValid() && date.toString("yyyyMMdd").toLatin1() == fields[3] &&
         matches(fields[4], "[A-Za-z0-9]{1,24}") && matches(fields[5], "[0-9]{1,12}") &&
         fields[6].size() <= 20 && matches(fields[6], " *[A-Za-z0-9]+") && fields[7] == "BUY" &&
         ticks > 0 && QByteArray::number(ticks) == fields[8] && fields[9] == "1" && fields[11] == "0";
}

// Load the complete pair from every source before exposing even the first row.
bool readPair(const QString& path, const QByteArray& source, const QString& run, const QString& vendor,
              QList<QByteArray>& identity, QByteArray& working, QByteArray& canceled) {
  const QFileInfo info(path);
  QFile file(path);
  if (!info.isFile() || info.isSymLink() || !file.open(QIODevice::ReadOnly)) return false;
  const auto data = file.read(2049);
  const auto lines = data.split('\n');
  if (file.error() != QFile::NoError || !file.atEnd() || data.size() > 2048 || lines.size() != 4 ||
      lines[0] != "source\trun\tvendor\tday\tsymbol\tref\tsys\tside\tprice_ticks\tlots\tstate\tfilled" ||
      !lines[3].isEmpty()) return false;
  for (int i = 1; i <= 2; ++i) {
    auto fields = lines[i].split('\t');
    if (fields.size() != 12 || fields[0] != source || fields[10] != (i == 1 ? "WORKING" : "CANCELED") ||
        !valid(fields, run, vendor)) return false;
    fields[0].clear();
    fields[10].clear();
    if (identity.isEmpty()) identity = fields;
    if (identity != fields) return false;
  }
  working += lines[1] + '\n';
  canceled += lines[2] + '\n';
  return true;
}
}

bool UatReplay::open(const QString& dir, const QString& run, const QString& vendor, const QString& evidence) {
  if (server.isListening() || !QDir::isAbsolutePath(dir)) return false;
  QByteArray working, canceled;
  QList<QByteArray> id;
  for (const QByteArray source : {QByteArray("client"), QByteArray("platform"), QByteArray("counter")}) {
    if (!readPair(QDir(evidence).filePath(QString::fromLatin1(source) + ".tsv"), source, run, vendor,
                  id, working, canceled)) return false;
  }
  if (!QDir().mkdir(dir) || !QFile::setPermissions(dir, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner))
    return false;
  server.setSocketOptions(QLocalServer::UserAccessOption);
  if (!server.listen(dir + "/orders.sock")) return false;
  const auto prefix = "UAT1REPLAY\t" + id[1] + "\t" + id[2] + "\t";
  frame = prefix + "WAITING\n";
  connect(&server, &QLocalServer::newConnection, this, [this] {
    while (auto* peer = server.nextPendingConnection()) {
      connect(peer, &QLocalSocket::disconnected, peer, &QObject::deleteLater);
      peer->write(frame);
      peer->disconnectFromServer();
    }
  });

  setWindowTitle("UAT 1.0 · 只读回放");
  auto* layout = new QVBoxLayout(this);
  layout->setContentsMargins(24, 22, 24, 22);
  layout->setSpacing(14);
  auto* title = new QLabel(vendor + "   /   " + QString::fromLatin1(id[4]) + "   ·   历史回放");
  title->setStyleSheet("font-size:20px;font-weight:600");
  layout->addWidget(title);
  layout->addWidget(new QLabel("未签名记录   ·   不连接柜台   ·   " + run));
  layout->addWidget(new QLabel("交易日 " + QString::fromLatin1(id[3]) + "     买 1 手     限价 " +
                               QString::fromLatin1(id[8]) + " 跳"));
  auto* status = new QLabel("等待回放");
  status->setTextFormat(Qt::PlainText);
  status->setStyleSheet("background:#e2eef7;color:#163751;padding:12px;border-radius:5px");
  layout->addWidget(status);
  auto* next = new QPushButton("回放已报记录");
  next->setObjectName("next");
  layout->addWidget(next);
  const auto numbers = "    引用 " + QString::fromLatin1(id[5]) + "    系统号 [" + QString::fromLatin1(id[6]) + "]";
  connect(next, &QPushButton::clicked, this, [=] {
    if (frame == prefix + "WAITING\n") {
      frame = prefix + "WORKING\n" + working;
      status->setText("历史已报" + numbers);
      next->setText("回放已撤记录");
    } else {
      frame = prefix + "CANCELED\n" + working + canceled;
      status->setText("历史已撤" + numbers);
      next->setText("回放结束");
      next->setEnabled(false);
    }
  });
  return true;
}
