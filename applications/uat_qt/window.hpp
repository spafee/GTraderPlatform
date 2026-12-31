#pragma once
#include <QLocalServer>
#include <QProcess>
#include <QTimer>
#include <QWidget>

class QLabel;
class QPushButton;

// One offline account and order, no automatic retry, no network front.
class UatWindow final : public QWidget {
  enum class Phase { Starting,Ready,Inserting,Working,Canceling,Finished,Blocked,Failed };
  Phase phase=Phase::Starting;
  QLocalServer mirror;
  QProcess service;
  QTimer timer;
  QLabel* status;
  QLabel* system;
  QPushButton* insert;
  QPushButton* cancel;
  QByteArray run,vendor,symbol,systemId,rows,pending;
  void receive();
  void updatePhase(Phase next,const QString& text);
  void fail();
  void serve();
public:
  UatWindow(const QString& directory,const QString& batch,const QString& counter,bool missing=false);
  ~UatWindow() override;
};
