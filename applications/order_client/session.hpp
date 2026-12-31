#pragma once

#include <QMap>
#include <QObject>
#include <QString>
#include <memory>
#include <optional>

struct CThostFtdcDepthMarketDataField;

struct Order {
  QString time, symbol, exchange, sysId, ref, status;
  bool buy{};
  double price{};
  int lots{}, filled{}, cancelable{};
};
struct Fill {
  QString time, symbol, id, ref;
  bool buy{};
  double price{};
  int lots{};
};
struct Position {
  QString symbol, direction;
  int lots{}, today{};
  double average{}, profit{}, margin{};
};
struct Funds {
  double balance{}, available{}, margin{}, frozen{}, profit{};
};
struct Snapshot {
  QMap<qulonglong, Order> orders;
  QMap<qulonglong, Fill> trades;
  QMap<QString, Position> positions;
  std::optional<Funds> funds;
};

// Each simulation mode owns a separate API instance and in-memory book.
// All state below is read and written on the GUI thread.
class TradingSession final : public QObject {
  Q_OBJECT
public:
  enum class State { Offline, Login, Query, Ready, Insert, Cancel, Logout, Stale };
  explicit TradingSession(bool partial, QObject* parent);
  ~TradingSession() override;
  State state() const { return state_; }
  bool partial() const;
  bool frozen() const { return frozen_; }
  bool canTrade() const { return state_ == State::Ready && !frozen_; }
  const Snapshot& book() const { return book_; }
  QString day() const { return day_; }
  void login(QString broker, QString user, const QString& password);
  void logout();
  void refresh();
  static bool tradable(const QString& symbol) { return symbol == "TEST99"; }
  void place(const QString& symbol, bool buy, int price, int lots);
  int requestDepth(const QString& symbol);
  void cancel(qulonglong key);
signals:
  void changed();
  void depthReceived(int request, const CThostFtdcDepthMarketDataField& row);
  void message(QString text, bool error);
private:
  class Link;
  std::unique_ptr<Link> link_;
  State state_ = State::Offline;
  bool frozen_{};  // An engine freeze lasts for this API instance.
  Snapshot book_;
  QString day_;
};
