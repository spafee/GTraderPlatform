#pragma once
#include <QLocalServer>
#include <QWidget>

// Historical observations only. No command transport or trading session.
class UatReplay final : public QWidget {
 public:
  bool open(const QString& dir, const QString& run, const QString& vendor, const QString& evidence);

 private:
  QLocalServer server;
  QByteArray frame;
};
