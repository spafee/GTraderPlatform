#pragma once

#include <QJsonObject>
#include <QProcess>
#include <QTimer>
#include <QWidget>

class QButtonGroup;
class QComboBox;
class QLabel;
class QPushButton;

class TerminalWindow final : public QWidget {
public:
  TerminalWindow(const QString& tenant, const QString& trader, const QString& directory);
  ~TerminalWindow() override;
  bool idle() const { return waiting_.isEmpty(); }

private:
  void edit();
  void controls();
  void preview();
  void confirm();
  void request(QJsonObject message);
  void receive(const QJsonObject& message);
  void disconnected();

  QProcess service_;
  QTimer expiry_, timeout_;
  const QString tenant_, trader_;
  QString waiting_{"hello"};
  int applied_{-1}, token_{};
  bool connected_{}, loaded_{};
  QButtonGroup* modes_{};
  QComboBox *product_{}, *side_{}, *intent_{};
  QPushButton *apply_{}, *cancel_{}, *reload_{}, *restore_{}, *submit_{}, *refresh_{};
  QLabel *identity_{}, *state_{}, *effect_{}, *receipt_{}, *terms_{}, *notice_{}, *inventory_{};
  QString native_;
};
